// SPDX-License-Identifier: GPL-3.0-only

#include "LocalPackImportTask.h"

#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTimer>
#include <QtConcurrentRun>

#include "Application.h"
#include "FileSystem.h"
#include "InstanceList.h"
#include "meta/Index.h"
#include "minecraft/VanillaInstanceCreationTask.h"
#include "minecraft/PackUpdate.h"
#include "net/ApiHeaderProxy.h"
#include "settings/INISettingsObject.h"
#include "ui/pages/instance/ServersPage.h"

LocalPackImportTask::LocalPackImportTask(QString archivePath, QString sourceRoot)
    : m_archivePath(std::move(archivePath)), m_sourceRoot(std::move(sourceRoot)) {}

LocalPackImportTask::LocalPackImportTask(PackSubscription::Preview subscription)
    : m_archivePath(subscription.snapshot), m_subscription(std::move(subscription)) {}

LocalPackImportTask::LocalPackImportTask(UpdateSubscription, QString instanceRoot, QString gameRoot)
    : m_sourceRoot(std::move(instanceRoot)), m_updateGameRoot(std::move(gameRoot)) {}

void LocalPackImportTask::executeTask()
{
    setAbortable(false);
    if (!m_updateGameRoot.isEmpty() && m_archivePath.isEmpty()) {
        setStatus(tr("Checking for a signed pack update"));
        auto* watcher = new QFutureWatcher<PackSubscription::Preview>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
            m_subscription = watcher->result();
            watcher->deleteLater();
            if (!m_subscription.error.isEmpty()) {
                emitFailed(m_subscription.error);
            } else if (!m_subscription.staging) {
                emitSucceeded();
            } else {
                m_archivePath = m_subscription.snapshot;
                executeTask();
            }
        });
        watcher->setFuture(QtConcurrent::run([instanceRoot = m_sourceRoot, gameRoot = m_updateGameRoot] {
            const auto recoveryError = PackUpdate::recover(instanceRoot, gameRoot);
            if (recoveryError.isEmpty())
                return PackSubscription::checkUpdate(instanceRoot);
            PackSubscription::Preview result;
            result.error = recoveryError;
            return result;
        }));
        return;
    }
    setStatus(tr("Validating local pack"));
    m_payloadPath = m_updateGameRoot.isEmpty() ? QDir(m_stagingPath).filePath("verified-pack-files")
                                              : QFileInfo(m_archivePath).absoluteDir().filePath("verified-pack-files");
    auto* watcher = new QFutureWatcher<ManagedPack::Bundle>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        m_pack = watcher->result();
        watcher->deleteLater();
        if (!m_pack.error.isEmpty()) {
            emitFailed(m_pack.error);
            return;
        }
        if (m_updateGameRoot.isEmpty() && m_subscription.staging && m_pack.manifest != m_subscription.manifest) {
            emitFailed(tr("The staged pack no longer matches the reviewed subscription."));
            return;
        }
        if (!m_updateGameRoot.isEmpty()) {
            const auto verified = m_subscription.state.value("verified").toObject();
            if (m_pack.manifest.value("packId") != m_subscription.state.value("packId") ||
                m_pack.manifest.value("generation") != verified.value("generation") ||
                m_pack.manifest.value("revision") != verified.value("revision")) {
                emitFailed(tr("The pack manifest does not match the signed release."));
                return;
            }
        }
        m_downloadNetwork = std::make_unique<QNetworkAccessManager>();
        downloadNext();
    });
    watcher->setFuture(QtConcurrent::run(ManagedPack::prepareBundle, m_archivePath, m_payloadPath));
}

bool LocalPackImportTask::abort()
{
    if (m_reply) {
        m_stopped = true;
        m_reply->abort();
        return true;
    }
    return m_creation && m_creation->abort();
}

void LocalPackImportTask::downloadNext()
{
    if (m_downloadIndex == m_pack.downloads.size()) {
        if (!m_updateGameRoot.isEmpty()) {
            setAbortable(false);
            setStatus(tr("Installing the verified pack update"));
            auto* watcher = new QFutureWatcher<QString>(this);
            connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
                const auto error = watcher->result();
                watcher->deleteLater();
                if (error.isEmpty())
                    emitSucceeded();
                else
                    emitFailed(error);
            });
            watcher->setFuture(QtConcurrent::run(PackUpdate::install, m_sourceRoot, m_updateGameRoot, m_payloadPath,
                                                m_pack.manifest, m_subscription.state));
        } else if (m_sourceRoot.isEmpty())
            createInstance();
        else
            createUpdatedCopy();
        return;
    }

    setAbortable(true);
    setStatus(tr("Downloading pinned pack files"));
    setProgress(m_downloadIndex, m_pack.downloads.size());
    const auto& entry = m_pack.downloads.at(m_downloadIndex);
    const auto target = QDir(m_payloadPath).filePath(entry.path);
    m_file = std::make_unique<QSaveFile>(target);
    if (!QDir().mkpath(QFileInfo(target).absolutePath()) || !m_file->open(QIODevice::WriteOnly)) {
        m_file.reset();
        emitFailed(tr("Could not stage a pack download."));
        return;
    }

    m_hash.reset();
    m_bytes = 0;
    requestDownload(entry.url);
}

void LocalPackImportTask::requestDownload(const QUrl& url)
{
    QNetworkRequest request(url);
    for (const auto& header : Net::ApiHeaderProxy().headers(request))
        request.setRawHeader(header.headerName, header.headerValue);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setTransferTimeout(30'000);
    m_reply = m_downloadNetwork->get(request);
    m_reply->setReadBufferSize(64 * 1024);
    QTimer::singleShot(300'000, m_reply, &QNetworkReply::abort);
    connect(m_reply, &QNetworkReply::readyRead, this, [this] {
        if (m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 && !readDownload())
            m_reply->abort();
    });
    connect(m_reply, &QNetworkReply::finished, this, [this] {
        const auto& expected = m_pack.downloads.at(m_downloadIndex);
        const auto status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto target = m_reply->url().resolved(m_reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
        if (!m_stopped && m_reply->error() == QNetworkReply::NoError && status >= 300 && status < 400 &&
            ManagedPack::supportedDownloadRedirect(m_reply->url(), target, expected.path)) {
            m_reply->deleteLater();
            requestDownload(target);
            return;
        }
        const bool verified = !m_stopped && m_reply->error() == QNetworkReply::NoError &&
                              status == 200 &&
                              readDownload() && m_bytes == expected.size && m_hash.result() == expected.sha256 && m_file->commit();
        m_file.reset();
        const bool curseForgeKeyRejected = status == 401 && m_reply->url().host() == BuildConfig.FLAME_DOWNLOAD_HOST;
        m_reply->deleteLater();
        m_reply = nullptr;
        if (m_stopped) {
            emitAborted();
        } else if (curseForgeKeyRejected) {
            emitFailed(tr("CurseForge requires a valid API key. Check the CurseForge key in Launcher Settings → APIs."));
        } else if (!verified) {
            emitFailed(tr("A pinned pack download failed or did not match its declared size and SHA-256."));
        } else {
            ++m_downloadIndex;
            downloadNext();
        }
    });
}

bool LocalPackImportTask::readDownload()
{
    const auto& expected = m_pack.downloads.at(m_downloadIndex);
    while (m_reply->bytesAvailable() > 0) {
        const auto data = m_reply->read(64 * 1024);
        if (data.isEmpty() || data.size() > expected.size - m_bytes || m_file->write(data) != data.size())
            return false;
        m_hash.addData(data);
        m_bytes += data.size();
    }
    return true;
}

void LocalPackImportTask::createInstance()
{
    setAbortable(false);
    if (!QDir(m_stagingPath).rename("verified-pack-files", "minecraft")) {
        emitFailed(tr("Could not move verified pack files into the new instance."));
        return;
    }
    const auto server = m_pack.manifest.value("server").toObject();
    if (!ManagedPack::writeLocalState(m_stagingPath, m_pack.manifest, server) ||
        !ServersPage::seedServerEntry(QDir(m_stagingPath).filePath("minecraft/servers.dat"), server.value("name").toString(),
                                      server.value("address").toString())) {
        emitFailed(tr("Could not save the managed pack inventory or Multiplayer entry."));
        return;
    }
    if (m_subscription.staging) {
        if (PackSubscription::existingInstance(*APPLICATION->instances(), m_subscription.state)) {
            emitFailed(tr("An instance already uses this subscription."));
            return;
        }
        if (!PackSubscription::installState(m_subscription, ManagedPack::readLocalState(m_stagingPath), m_stagingPath)) {
            emitFailed(tr("Could not save the subscription and its read key."));
            return;
        }
    }
    const QString fabricUid = "net.fabricmc.fabric-loader";
    auto* index = APPLICATION->metadataIndex();
    auto task = makeShared<VanillaCreationTask>(index->get("net.minecraft", m_pack.minecraft), fabricUid,
                                                index->get(fabricUid, m_pack.fabricLoader));
    task->setStagingPath(m_stagingPath);
    task->setParentSettings(m_globalSettings);
    task->setName(*this);
    task->setIcon(m_instIcon);
    task->setGroup(m_instGroup);
    connect(task.get(), &Task::abortStatusChanged, this, &LocalPackImportTask::setAbortable);
    connect(task.get(), &Task::abortButtonTextChanged, this, &LocalPackImportTask::setAbortButtonText);
    connect(task.get(), &Task::succeeded, this, [this] {
        if (m_subscription.staging && PackSubscription::existingInstance(*APPLICATION->instances(), m_subscription.state))
            emitFailed(tr("An instance already uses this subscription."));
        else
            emitSucceeded();
    });
    connect(task.get(), &Task::failed, this, &LocalPackImportTask::emitFailed);
    connect(task.get(), &Task::aborted, this, &LocalPackImportTask::emitAborted);
    propagateFromOther(task.get());
    m_creation = task;
    task->start();
}

void LocalPackImportTask::createUpdatedCopy()
{
    setAbortable(false);
    setStatus(tr("Preparing an updated copy"));
    auto* watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const auto error = watcher->result();
        watcher->deleteLater();
        if (!error.isEmpty()) {
            emitFailed(error);
            return;
        }
        const QDir staging(m_stagingPath);
        auto previous = ManagedPack::readLocalState(m_stagingPath).value("seededServer").toObject();
        const auto server = m_pack.manifest.value("server").toObject();
        bool updated = false;
        if (!ServersPage::updateSeededServer(staging.filePath("minecraft/servers.dat"),
                  {previous.value("name").toString(), previous.value("address").toString()},
                  {server.value("name").toString(), server.value("address").toString()}, updated) ||
            !ManagedPack::writeLocalState(m_stagingPath, m_pack.manifest, updated ? server : previous) ||
            !FS::deletePath(m_payloadPath)) {
            emitFailed(tr("Could not finish the updated copy. The original instance was kept."));
            return;
        }
        {
            auto settings = std::make_unique<INISettingsObject>(staging.filePath("instance.cfg"));
            MinecraftInstance instance(m_globalSettings, std::move(settings), m_stagingPath);
            instance.setName(name());
            instance.regenerateUuid();
            instance.setShortcuts({});
            instance.setLinkedInstances({});
        }
        emitSucceeded();
    });
    watcher->setFuture(QtConcurrent::run(ManagedPack::prepareUpdatedCopy, m_sourceRoot, m_stagingPath, m_payloadPath, m_pack.manifest));
}
