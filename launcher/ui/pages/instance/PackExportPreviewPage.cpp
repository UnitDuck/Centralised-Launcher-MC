// SPDX-License-Identifier: GPL-3.0-only

#include "PackExportPreviewPage.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QCryptographicHash>
#include <QDirIterator>
#include <QFileDialog>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMap>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSpinBox>
#include <QTableWidget>
#include <QTextEdit>
#include <QUuid>
#include <QUrl>
#include <QtConcurrentRun>
#include <algorithm>
#include <array>
#include <limits>

#include "minecraft/ManagedPackBundle.h"
#include "Application.h"
#include "InstanceList.h"
#include "minecraft/LocalPackImportTask.h"
#include "minecraft/PackCredentials.h"
#include "minecraft/PackPublisher.h"
#include "minecraft/MinecraftInstance.h"
#include "minecraft/PackProfile.h"
#include "minecraft/mod/ModFolderModel.h"
#include "minecraft/mod/ResourcePackFolderModel.h"
#include "minecraft/mod/ShaderPackFolderModel.h"
#include "minecraft/mod/TexturePackFolderModel.h"
#include "modplatform/helpers/HashUtils.h"
#include "modplatform/flame/FlameAPI.h"
#include "net/NetJob.h"
#include "ui/pages/instance/ServersPage.h"
#include "ui/InstanceWindow.h"
#include "ui/dialogs/ProgressDialog.h"

namespace {
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
void editPublishingCredentials(QWidget* parent, const QJsonObject& binding)
{
    using namespace PackCredentials;
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("Pack Publishing Credentials"));
    QFormLayout form(&dialog);
    QLineEdit repository(binding.value("repository").toString("unitduck/centralisedmc-packs"), &dialog);
    QLineEdit token(&dialog);
    token.setEchoMode(QLineEdit::Password);
    token.setPlaceholderText(QObject::tr("Leave blank to keep the saved token"));
    QLineEdit packId(&dialog);
    QLineEdit generation(&dialog);
    QLineEdit signing(&dialog);
    QLineEdit readKey(&dialog);
    signing.setEchoMode(QLineEdit::Password);
    readKey.setEchoMode(QLineEdit::Password);
    signing.setPlaceholderText(QObject::tr("32-byte base64url key"));
    readKey.setPlaceholderText(QObject::tr("32-byte base64url key"));
    form.addRow(QObject::tr("GitHub repository"), &repository);
    form.addRow(QObject::tr("Fine-grained token"), &token);
    form.addRow(QObject::tr("Pack ID for key recovery"), &packId);
    form.addRow(QObject::tr("Key generation"), &generation);
    form.addRow(QObject::tr("Signing seed"), &signing);
    form.addRow(QObject::tr("Pack read key"), &readKey);
    QLabel status(&dialog);
    status.setWordWrap(true);
    form.addRow(&status);
    QDialogButtonBox buttons(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
    form.addRow(&buttons);
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(&buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        static const QRegularExpression validId(R"(\A[0-9a-f]{32}\z)");
        const auto repo = repository.text().trimmed().toLower();
        const auto secret = token.text().trimmed();
        const bool restoring = !packId.text().isEmpty() || !generation.text().isEmpty() || !signing.text().isEmpty() || !readKey.text().isEmpty();
        if ((!secret.isEmpty() && (!validRepository(repo) || !validToken(secret))) ||
            (secret.isEmpty() && !restoring)) {
            status.setText(QObject::tr("Enter a repository and fine-grained GitHub token, or enter the recovery details."));
            return;
        }
        if (restoring) {
            bool ok = false;
            const auto version = generation.text().trimmed().toLongLong(&ok);
            const auto id = packId.text().trimmed();
            const auto keys = decodeKey(signing.text()) + decodeKey(readKey.text());
            if (!ok || version < 1 || version > 9007199254740991LL || keys.size() != 64 || !validId.match(id).hasMatch()) {
                status.setText(QObject::tr("Enter a valid pack ID, generation, signing seed, and read key."));
                return;
            }
            const auto entry = recoveryEntry(id, version);
            QByteArray existing;
            const auto found = read(entry, existing);
            if (found == Status::Error || (found == Status::Ok && existing != keys) ||
                (found == Status::Missing && write(entry, keys) != Status::Ok)) {
                status.setText(QObject::tr("Could not store the recovery keys. Existing keys for this generation are protected."));
                return;
            }
            signing.clear();
            readKey.clear();
            packId.clear();
            generation.clear();
        }
        if (!secret.isEmpty() && write("github-publish/" + repo, secret.toUtf8()) != Status::Ok) {
            status.setText(restoring ? QObject::tr("Recovery keys saved. The GitHub token could not be saved.")
                                     : QObject::tr("The GitHub token could not be saved."));
            return;
        }
        dialog.accept();
    });
    dialog.exec();
}
#endif

using ManagedPack::MaxExpandedSize;
using ManagedPack::MaxFiles;

bool link(const QFileInfo& info)
{
    return info.isSymLink() || info.isJunction();
}

bool readableFile(const QDir& root, const QString& path)
{
    if (!ManagedPack::validPath(path) || link(QFileInfo(root.absolutePath())))
        return false;
    QString absolute = root.absolutePath();
    for (const auto& part : path.split('/')) {
        absolute += '/' + part;
        if (link(QFileInfo(absolute)))
            return false;
    }
    return QFileInfo(absolute).isFile();
}

struct PreviewFile {
    QString path;
    QString description;
    QString issue;
    QUrl url;
    QString sourceHash;
    QString sourceHashFormat;
    QString sha256;
    qint64 size = 0;
    qint64 curseForgeProject = 0;
    qint64 curseForgeFile = 0;
    bool inaccessible = false;
    bool config = false;
};

std::array<ResourceFolderModel*, 3> visualPackModels(MinecraftInstance* instance)
{
    return {instance->resourcePackList(), instance->shaderPackList(), instance->texturePackList()};
}

void useDownloadMetadata(PreviewFile& file, const Resource& resource)
{
    const auto metadata = resource.metadata();
    if (!metadata || metadata->filename != resource.fileinfo().fileName())
        return;
    if (metadata->provider == ModPlatform::ResourceProvider::FLAME) {
        file.curseForgeProject = metadata->project_id.toLongLong();
        file.curseForgeFile = metadata->file_id.toLongLong();
        return;
    }
    if (metadata->provider != ModPlatform::ResourceProvider::MODRINTH)
        return;
    file.url = metadata->url;
    file.sourceHash = metadata->hash;
    file.sourceHashFormat = metadata->hash_format;
}

void reviewCurseForgeFiles(QList<PreviewFile>& files, const QByteArray& projectResponse, const QByteArray& fileResponse)
{
    const auto projects = QJsonDocument::fromJson(projectResponse).object().value("data");
    const auto versions = QJsonDocument::fromJson(fileResponse).object().value("data");
    const auto byId = [](const QJsonArray& values) {
        QHash<qint64, QJsonObject> records;
        for (const auto& value : values) {
            const auto record = value.toObject();
            records.insert(record.value("id").toInteger(), record);
        }
        return records;
    };
    const auto projectById = byId(projects.toArray());
    const auto versionById = byId(versions.toArray());
    for (auto& entry : files) {
        if (entry.curseForgeFile <= 0 || !entry.issue.isEmpty())
            continue;
        if (!projects.isArray() || !versions.isArray()) {
            entry.issue = PackExportPreviewPage::tr("Could not verify CurseForge access. Check the connection and API key, then refresh the preview.");
            continue;
        }
        const auto project = projectById.value(entry.curseForgeProject);
        const auto file = versionById.value(entry.curseForgeFile);
        const auto url = file.value("downloadUrl").toString();
        if (project.isEmpty() || !project.value("allowModDistribution").toBool(true) || file.isEmpty() ||
            !file.value("isAvailable").toBool(true) || url.isEmpty()) {
            entry.inaccessible = true;
            entry.issue = PackExportPreviewPage::tr("CurseForge did not provide a download for third-party launchers.");
            continue;
        }
        if (entry.curseForgeProject <= 0 || file.value("modId").toInteger() != entry.curseForgeProject)
            continue;

        // Use the URL and hash returned for this file. A missing URL is never reconstructed.
        entry.url = QUrl(url, QUrl::StrictMode);
        const auto hashes = file.value("hashes").toArray();
        for (const auto& value : hashes) {
            const auto hash = value.toObject();
            if (hash.value("algo").toInt() == 1) {
                entry.sourceHash = hash.value("value").toString();
                entry.sourceHashFormat = "sha1";
                break;
            }
        }
    }
}

QList<PreviewFile> fingerprintFiles(QDir root, QList<PreviewFile> files)
{
    qint64 totalSize = 0;
    for (auto& entry : files) {
        if (!entry.issue.isEmpty())
            continue;
        if (!readableFile(root, entry.path)) {
            entry.issue = PackExportPreviewPage::tr("Unsupported path, link, or missing file");
            continue;
        }
        QFile file(root.filePath(entry.path));
        entry.size = file.size();
        if (entry.size > MaxExpandedSize - totalSize) {
            entry.issue = PackExportPreviewPage::tr("Pack size limit exceeded");
            continue;
        }
        totalSize += entry.size;
        QCryptographicHash sha256(QCryptographicHash::Sha256);
        if (!file.open(QIODevice::ReadOnly) || !sha256.addData(&file) || file.size() != entry.size) {
            entry.issue = PackExportPreviewPage::tr("File could not be read or changed while reading");
            continue;
        }
        entry.sha256 = QString::fromLatin1(sha256.result().toHex());
        if (entry.config)
            continue;
        const auto algorithm = Hashing::algorithmFromString(entry.sourceHashFormat);
        if (!ManagedPack::supportedDownload(entry.url, entry.path) ||
            (algorithm != Hashing::Algorithm::Sha1 && algorithm != Hashing::Algorithm::Sha256 && algorithm != Hashing::Algorithm::Sha512) ||
            entry.sourceHash.isEmpty() || !file.seek(0) || Hashing::hash(&file, algorithm) != entry.sourceHash.toLower()) {
            entry.issue = ManagedPack::isVisualPackPath(entry.path)
                              ? PackExportPreviewPage::tr("No verified download. Reinstall this pack from Modrinth or CurseForge.")
                              : PackExportPreviewPage::tr("No verified automatic download. Supply a supported version or confirm redistribution permission before bundling.");
        }
    }
    return files;
}
}  // namespace

PackExportPreviewPage::PackExportPreviewPage(MinecraftInstance* instance) : m_instance(instance)
{
    auto* layout = new QVBoxLayout(this);
    m_versions = new QLabel(this);
    m_versions->setTextFormat(Qt::PlainText);
    layout->addWidget(m_versions);

    auto* form = new QFormLayout;
    m_savedServers = new QComboBox(this);
    m_serverName = new QLineEdit(this);
    m_serverAddress = new QLineEdit(this);
    m_serverAddress->setPlaceholderText(tr("Address or address:port"));
    m_loginMode = new QComboBox(this);
    m_loginMode->addItem(tr("Username only"), "username");
    m_loginMode->addItem(tr("Microsoft"), "microsoft");
    m_loginMode->addItem(tr("Ely.by"), "elyby");
    m_ram = new QSpinBox(this);
    m_ram->setRange(1, std::numeric_limits<int>::max());
    form->addRow(tr("Saved server"), m_savedServers);
    form->addRow(tr("Server name"), m_serverName);
    form->addRow(tr("Server address"), m_serverAddress);
    form->addRow(tr("Server login mode"), m_loginMode);
    form->addRow(tr("Recommended RAM (MiB)"), m_ram);
    layout->addLayout(form);

    auto* configLabel = new QLabel(tr("&Config files to include"), this);
    m_configs = new QListWidget(this);
    m_configs->setMaximumHeight(110);
    configLabel->setBuddy(m_configs);
    layout->addWidget(configLabel);
    layout->addWidget(m_configs);

    auto* buttons = new QHBoxLayout;
    m_previousButton = new QPushButton(tr("Compare with Manifest…"), this);
    m_refresh = new QPushButton(tr("Refresh Preview"), this);
    m_snapshotButton = new QPushButton(tr("Save Local Snapshot…"), this);
    m_snapshotButton->setEnabled(false);
    buttons->addWidget(m_previousButton);
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    auto* credentials = new QPushButton(tr("Publishing Credentials…"), this);
    connect(credentials, &QPushButton::clicked, this,
            [this] { editPublishingCredentials(this, PackPublisher::readBinding(m_instance->instanceRoot())); });
    buttons->addWidget(credentials);
#endif
    if (!ManagedPack::readLocalState(m_instance->instanceRoot()).isEmpty()) {
        auto* updateCopy = new QPushButton(tr("Create Updated Copy…"), this);
        buttons->addWidget(updateCopy);
        connect(updateCopy, &QPushButton::clicked, this, [this] {
            if (m_instance->isRunning()) {
                QMessageBox::information(this, tr("Minecraft is running"), tr("Close Minecraft before copying this instance."));
                return;
            }
            const auto bundle = QFileDialog::getOpenFileName(this, tr("Choose a newer local bundle"), {}, tr("ShanyraqMC pack (*.clpack)"));
            if (bundle.isEmpty())
                return;
            if (auto* editor = qobject_cast<InstanceWindow*>(window()); editor && !editor->saveAll())
                return;
            auto* import = new LocalPackImportTask(bundle, m_instance->instanceRoot());
            import->setName(tr("%1 (updated)").arg(m_instance->name()));
            unique_qobject_ptr<Task> task(APPLICATION->instances()->wrapInstanceTask(import));
            ProgressDialog progress(this);
            progress.setSkipButton(true, tr("Cancel"));
            progress.execWithTask(task.get());
            if (!task->failReason().isEmpty())
                QMessageBox::critical(this, tr("Update failed"), task->failReason());
        });
    }
    buttons->addStretch();
    buttons->addWidget(m_snapshotButton);
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    m_publishButton = new QPushButton(tr("Publish update…"), this);
    m_publishButton->setEnabled(false);
    buttons->addWidget(m_publishButton);
    connect(m_publishButton, &QPushButton::clicked, this, &PackExportPreviewPage::publishUpdate);
#endif
    buttons->addWidget(m_refresh);
    layout->addLayout(buttons);
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    auto* history = new QPushButton(tr("Pack history…"), this);
    connect(history, &QPushButton::clicked, this, &PackExportPreviewPage::showPackHistory);
    layout->addWidget(history, 0, Qt::AlignLeft);
#endif

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    layout->addWidget(m_status);
    m_files = new QTableWidget(0, 3, this);
    m_files->setAccessibleName(tr("Pack file changes"));
    m_files->setHorizontalHeaderLabels({ tr("Path"), tr("Change"), tr("Source and dependencies") });
    m_files->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_files->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_files->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_files->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_files->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    layout->addWidget(m_files, 1);

    connect(m_savedServers, &QComboBox::activated, this, [this](int index) {
        if (index > 0) {
            m_serverName->setText(m_savedServers->itemText(index));
            m_serverAddress->setText(m_savedServers->itemData(index).toString());
        }
    });
    connect(m_refresh, &QPushButton::clicked, this, &PackExportPreviewPage::openedImpl);
    connect(m_snapshotButton, &QPushButton::clicked, this, &PackExportPreviewPage::saveSnapshot);
    connect(m_previousButton, &QPushButton::clicked, this, &PackExportPreviewPage::choosePreviousManifest);
    auto markDirty = [this] {
        setSnapshotReady(false);
        if (m_publishing)
            return;
        if (!m_loading)
            m_status->setText(tr("Click Refresh Preview to include your changes."));
        else
            m_refreshPending = true;
    };
    connect(m_serverName, &QLineEdit::textChanged, this, markDirty);
    connect(m_serverAddress, &QLineEdit::textChanged, this, markDirty);
    connect(m_loginMode, &QComboBox::currentIndexChanged, this, markDirty);
    connect(m_ram, &QSpinBox::valueChanged, this, markDirty);
    connect(m_configs, &QListWidget::itemChanged, this, markDirty);
    auto* mods = m_instance->loaderModList();
    auto update = [this, mods] {
        if (isOpened && !mods->hasPendingParseTasks())
            refreshPreview();
    };
    connect(mods, &ModFolderModel::updateFinished, this, update);
    connect(mods, &ModFolderModel::parseFinished, this, update);
    for (auto* model : visualPackModels(m_instance)) {
        auto updatePacks = [this] {
            if (isOpened)
                refreshPreview();
        };
        connect(model, &ResourceFolderModel::updateFinished, this, updatePacks);
        connect(model, &ResourceFolderModel::parseFinished, this, updatePacks);
    }
}

void PackExportPreviewPage::openedImpl()
{
    if (m_publishing)
        return;
    for (auto* model : visualPackModels(m_instance))
        model->update();
    setSnapshotReady(false);
    const QDir root(m_instance->gameRoot());
    const int previousServer = m_savedServers->currentIndex();
    const auto previousAddress = m_savedServers->currentData().toString();
    m_savedServers->clear();
    m_savedServers->addItem(tr("Enter server manually"));
    for (const auto& [name, address] : ServersPage::savedServerEntries(root.filePath("servers.dat")))
        m_savedServers->addItem(name, address);
    if (previousServer > 0)
        m_savedServers->setCurrentIndex(qMax(0, m_savedServers->findData(previousAddress)));
    if (!m_initialized) {
        m_ram->setValue(ManagedPack::effectiveRam(m_instance).second);
        if (m_savedServers->count() == 2) {
            m_savedServers->setCurrentIndex(1);
            m_serverName->setText(m_savedServers->itemText(1));
            m_serverAddress->setText(m_savedServers->itemData(1).toString());
        }
        m_initialized = true;
    }

    QSet<QString> selected;
    for (int i = 0; i < m_configs->count(); ++i) {
        const auto* item = m_configs->item(i);
        if (item->checkState() == Qt::Checked)
            selected.insert(item->text());
    }
    m_configs->clear();
    const auto configPath = root.filePath("config");
    if (!link(QFileInfo(configPath))) {
        QDirIterator configs(configPath, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (configs.hasNext()) {
            const auto path = root.relativeFilePath(configs.next());
            auto* item = new QListWidgetItem(path, m_configs);
            item->setCheckState(selected.contains(path) ? Qt::Checked : Qt::Unchecked);
        }
    } else {
        auto* item = new QListWidgetItem(tr("Linked config directory cannot be included"), m_configs);
        item->setFlags(Qt::NoItemFlags);
    }
    m_configs->sortItems();
    m_status->setText(tr("Scanning installed mods…"));
    m_instance->loaderModList()->update();
}

void PackExportPreviewPage::choosePreviousManifest()
{
    const auto manifestPath = QFileDialog::getOpenFileName(this, tr("Choose a previous pack manifest"), {}, tr("JSON files (*.json)"));
    if (manifestPath.isEmpty())
        return;
    QFile file(manifestPath);
    const auto document = file.open(QIODevice::ReadOnly) && file.size() <= 1024 * 1024 ? QJsonDocument::fromJson(file.readAll()) : QJsonDocument();
    const auto previous = document.object();
    const auto files = previous.value("files").toArray();
    if (previous.value("v").toInt() != 1 || !previous.value("files").isArray() || files.size() > MaxFiles) {
        m_status->setText(tr("Could not read a version 1 pack manifest. The previous comparison is still selected."));
        return;
    }
    static const QRegularExpression shaPattern(R"(^[0-9a-f]{64}$)");
    QSet<QString> seen;
    for (const auto& value : files) {
        const auto entry = value.toObject();
        const auto path = entry.value("path").toString();
        const auto folded = path.toLower();
        if (!ManagedPack::validPath(path) || seen.contains(folded) || !shaPattern.match(entry.value("sha256").toString()).hasMatch()) {
            m_status->setText(tr("The manifest has an invalid or duplicate file entry. The previous comparison is still selected."));
            return;
        }
        seen.insert(folded);
    }
    m_previous = previous;
    refreshPreview();
}

void PackExportPreviewPage::refreshPreview()
{
    if (m_publishing)
        return;
    setSnapshotReady(false);
    if (m_loading) {
        m_refreshPending = true;
        return;
    }
    const auto* profile = m_instance->getPackProfile();
    const auto minecraft = profile->getComponentVersion("net.minecraft");
    const auto fabric = profile->getComponentVersion("net.fabricmc.fabric-loader");
    m_versions->setText(tr("Minecraft %1 · Fabric Loader %2").arg(minecraft, fabric.isEmpty() ? tr("not installed") : fabric));

    QList<PreviewFile> files;
    const QDir root(m_instance->gameRoot());
    const auto mods = m_instance->loaderModList()->allMods();
    for (const auto* mod : mods) {
        if (!mod->enabled())
            continue;
        PreviewFile file;
        file.path = root.relativeFilePath(mod->fileinfo().absoluteFilePath());
        if (file.path == "mods/.index")
            continue;
        const auto metadata = mod->metadata();
        const auto version = mod->version().isEmpty() && metadata ? metadata->version_number : mod->version();
        file.description = version.isEmpty() ? mod->name() : tr("%1 %2").arg(mod->name(), version);
        if (const auto dependencies = mod->dependencies(); !dependencies.isEmpty())
            file.description += tr(" · Requires %1").arg(dependencies.join(", "));
        useDownloadMetadata(file, *mod);
        files.append(std::move(file));
    }
    for (auto* model : visualPackModels(m_instance)) {
        QMap<QString, const Resource*> indexed;
        for (const auto* resource : model->allResources())
            indexed.insert(resource->fileinfo().fileName(), resource);
        for (const auto& archive : model->dir().entryInfoList({ "*.zip" }, QDir::Files)) {
            PreviewFile file;
            file.path = root.relativeFilePath(archive.absoluteFilePath());
            file.description = archive.completeBaseName();
            if (const auto* resource = indexed.value(archive.fileName())) {
                file.description = resource->name();
                useDownloadMetadata(file, *resource);
            }
            files.append(std::move(file));
        }
    }
    for (int i = 0; i < m_configs->count(); ++i) {
        const auto* item = m_configs->item(i);
        if (item->checkState() == Qt::Checked) {
            PreviewFile file;
            file.path = item->text();
            file.config = true;
            files.append(std::move(file));
        }
    }
    QSet<QString> paths;
    QSet<QString> collisions;
    for (const auto& file : files) {
        const auto folded = file.path.toLower();
        if (paths.contains(folded))
            collisions.insert(folded);
        paths.insert(folded);
    }
    for (auto& file : files) {
        const auto folded = file.path.toLower();
        for (auto slash = folded.lastIndexOf('/'); slash > 0; slash = folded.lastIndexOf('/', slash - 1)) {
            if (paths.contains(folded.left(slash))) {
                collisions.insert(folded);
                collisions.insert(folded.left(slash));
            }
        }
    }
    for (auto& file : files) {
        if (collisions.contains(file.path.toLower()))
            file.issue = tr("Conflicting pack path");
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) { return left.path < right.path; });
    QStringList missing;
    if (minecraft.isEmpty() || fabric.isEmpty())
        missing.append(tr("Choose Minecraft and Fabric Loader versions."));
    if (m_serverName->text().trimmed().isEmpty() || m_serverName->text().trimmed().toUcs4().size() > 120 ||
        !ManagedPack::validServer(m_serverAddress->text().trimmed()))
        missing.append(tr("Enter a server name and valid address."));
    QStringList unsupported;
    for (const auto& directory : { "coremods", "datapacks" }) {
        if (!QDir(root.filePath(directory)).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty())
            unsupported.append(QString::fromLatin1(directory));
    }
    if (!unsupported.isEmpty())
        missing.append(tr("Pack format v1 excludes these asset folders: %1.").arg(unsupported.join(", ")));
    if (files.size() > MaxFiles) {
        m_files->setRowCount(0);
        missing.append(tr("The pack can contain at most %1 files.").arg(MaxFiles));
        m_status->setText(missing.join(' '));
        return;
    }
    const bool validSettings = missing.isEmpty();
    if (!m_previous.isEmpty()) {
        const auto server = m_previous.value("server").toObject();
        QStringList settings;
        if (minecraft != m_previous.value("minecraft").toString() || fabric != m_previous.value("fabricLoader").toString())
            settings.append(tr("versions"));
        if (m_ram->value() != m_previous.value("maxRamMiB").toInteger())
            settings.append(tr("RAM"));
        if (m_serverName->text().trimmed() != server.value("name").toString() || m_serverAddress->text().trimmed() != server.value("address").toString() ||
            m_loginMode->currentData().toString() != server.value("loginMode").toString())
            settings.append(tr("server"));
        if (!settings.isEmpty())
            missing.append(tr("Settings changed: %1.").arg(settings.join(", ")));
    }
    const auto previous = m_previous.value("files").toArray();
    const QJsonObject server{{"name", m_serverName->text().trimmed()}, {"address", m_serverAddress->text().trimmed()},
                             {"loginMode", m_loginMode->currentData().toString()}};
    QJsonObject draft{{"v", 1}, {"name", m_instance->name()}, {"minecraft", minecraft}, {"fabricLoader", fabric},
                      {"maxRamMiB", m_ram->value()}, {"server", server}};
    m_loading = true;
    m_refresh->setEnabled(false);
    m_previousButton->setEnabled(false);
    m_status->setText(tr("Checking file hashes…"));
    auto* watcher = new QFutureWatcher<QList<PreviewFile>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, previous, missing, draft, validSettings] {
        QMap<QString, QJsonObject> oldFiles;
        for (const auto& value : previous) {
            const auto entry = value.toObject();
            oldFiles.insert(entry.value("path").toString().toLower(), entry);
        }
        m_files->setRowCount(0);
        auto append = [this](const QString& path, const QString& change, const QString& details) {
            const int row = m_files->rowCount();
            m_files->insertRow(row);
            const QStringList cells{ path, change, details };
            for (int column = 0; column < cells.size(); ++column) {
                auto* item = new QTableWidgetItem(cells.at(column));
                item->setToolTip("<qt>" + cells.at(column).toHtmlEscaped() + "</qt>");
                m_files->setItem(row, column, item);
            }
        };
        int blocked = 0;
        QJsonArray inventory;
        for (const auto& file : watcher->result()) {
            const auto old = oldFiles.take(file.path.toLower());
            if (!file.issue.isEmpty()) {
                ++blocked;
                append(file.path, file.inaccessible ? tr("Cannot be accessed") : tr("Needs review"),
                       file.description.isEmpty() ? file.issue : file.issue + " · " + file.description);
                continue;
            }
            const auto source = old.value("source").toObject();
            const auto url = QString::fromLatin1(file.url.toEncoded());
            QJsonObject draftSource{{"kind", file.config ? "bundle" : "download"}};
            if (!file.config)
                draftSource.insert("url", url);
            inventory.append(QJsonObject{{"path", file.path}, {"size", file.size}, {"sha256", file.sha256}, {"source", draftSource}});
            const bool sameSource = file.config ? source.value("kind") == "bundle" : source.value("kind") == "download" && source.value("url") == url;
            const bool unchanged = old.value("path") == file.path && old.value("sha256") == file.sha256 && sameSource;
            const auto provider = file.url.host() == "cdn.modrinth.com" ? QStringLiteral("Modrinth") : QStringLiteral("CurseForge");
            append(file.path, old.isEmpty() ? tr("Added") : (unchanged ? tr("Unchanged") : tr("Changed")),
                   file.config ? tr("Bundled config") : tr("Pinned %1 download · %2").arg(provider, file.description));
        }
        for (const auto& entry : oldFiles)
            append(entry.value("path").toString(), tr("Removed"), {});
        QStringList status = missing;
        if (blocked)
            status.append(tr("%n file(s) need review before publishing.", nullptr, blocked));
        status.append(m_previous.isEmpty() ? tr("Comparing with an empty pack.") : tr("Comparing with revision %1.").arg(m_previous.value("revision").toInteger()));
        m_status->setText(status.join(' '));
        m_snapshot = draft;
        m_snapshot.insert("files", inventory);
        setSnapshotReady(validSettings && blocked == 0 && !m_refreshPending);
        m_loading = false;
        m_refresh->setEnabled(true);
        m_previousButton->setEnabled(true);
        watcher->deleteLater();
        if (m_refreshPending) {
            m_refreshPending = false;
            if (isOpened)
                refreshPreview();
        }
    });
    QStringList curseForgeProjectIds;
    QStringList curseForgeFileIds;
    for (const auto& file : files) {
        if (file.curseForgeFile > 0 && file.issue.isEmpty()) {
            curseForgeProjectIds.append(QString::number(file.curseForgeProject));
            curseForgeFileIds.append(QString::number(file.curseForgeFile));
        }
    }
    curseForgeProjectIds.removeDuplicates();
    curseForgeFileIds.removeDuplicates();
    if (curseForgeFileIds.isEmpty()) {
        watcher->setFuture(QtConcurrent::run(fingerprintFiles, root, files));
        return;
    }
    if (!(APPLICATION->capabilities() & Application::SupportsFlame)) {
        reviewCurseForgeFiles(files, {}, {});
        watcher->setFuture(QtConcurrent::run(fingerprintFiles, root, files));
        return;
    }
    auto [projectJob, projectResponse] = FlameAPI().getProjects(curseForgeProjectIds);
    auto [fileJob, fileResponse] = FlameAPI().getFiles(curseForgeFileIds);
    static_cast<NetJob*>(projectJob.get())->setAskRetry(false);
    static_cast<NetJob*>(fileJob.get())->setAskRetry(false);
    auto review = makeShared<ConcurrentTask>("Review CurseForge downloads");
    review->addTask(projectJob);
    review->addTask(fileJob);
    connect(review.get(), &Task::finished, watcher, [watcher, root, files, review, projectJob, fileJob, projectResponse, fileResponse]() mutable {
        reviewCurseForgeFiles(files, projectJob->wasSuccessful() ? *projectResponse : QByteArray{},
                             fileJob->wasSuccessful() ? *fileResponse : QByteArray{});
        watcher->setFuture(QtConcurrent::run(fingerprintFiles, root, std::move(files)));
    });
    review->start();
}

void PackExportPreviewPage::saveSnapshot()
{
    // Local snapshots use the previous manifest's identity, or start a new pack.
    auto draft = m_snapshot;
    const auto oldRevision = m_previous.value("revision").toInteger();
    const auto oldGeneration = m_previous.value("generation").toInteger();
    const auto oldId = m_previous.value("packId").toString();
    if (oldRevision < 0 || oldRevision >= 9007199254740991LL) {
        QMessageBox::critical(this, tr("Snapshot failed"), tr("The previous manifest does not have a usable revision."));
        return;
    }
    draft.insert("packId", oldId.isEmpty() ? QUuid::createUuid().toString(QUuid::Id128) : oldId);
    draft.insert("revision", oldRevision + 1);
    draft.insert("generation", oldGeneration > 0 ? oldGeneration : 1);
    bool accepted = false;
    const auto changelog = QInputDialog::getMultiLineText(this, tr("Local Snapshot"), tr("Changelog"), {}, &accepted);
    if (!accepted)
        return;
    draft.insert("changelog", changelog);
    auto path = QFileDialog::getSaveFileName(this, tr("Save Unencrypted Local Snapshot"), {}, tr("ShanyraqMC pack (*.clpack)"));
    if (path.isEmpty())
        return;
    if (!path.endsWith(".clpack", Qt::CaseInsensitive))
        path += ".clpack";
    const auto root = m_instance->gameRoot();
    auto* watcher = new QFutureWatcher<QString>(this);
    setSnapshotReady(false);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const auto error = watcher->result();
        watcher->deleteLater();
        if (error.isEmpty())
            m_status->setText(tr("Verified local snapshot saved."));
        else
            QMessageBox::critical(this, tr("Snapshot failed"), error);
        openedImpl();
    });
    watcher->setFuture(QtConcurrent::run(ManagedPack::buildSnapshot, root, draft, path));
}

void PackExportPreviewPage::setSnapshotReady(bool ready)
{
    m_snapshotButton->setEnabled(ready && !m_publishing);
    if (m_publishButton)
        m_publishButton->setEnabled(ready && !m_publishing);
}

void PackExportPreviewPage::publishUpdate()
{
    if (m_publishing || !m_publishButton || !m_publishButton->isEnabled())
        return;

    PackPublisher::Request request;
    request.instanceRoot = m_instance->instanceRoot();
    request.gameRoot = m_instance->gameRoot();
    const auto binding = PackPublisher::readBinding(request.instanceRoot);
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Publish update"));
    QFormLayout form(&dialog);
    QLineEdit repository(binding.value("repository").toString("unitduck/centralisedmc-packs"), &dialog);
    QLineEdit packId(binding.value("packId").toString(), &dialog);
    QLineEdit generation(QString::number(binding.value("generation").toInteger(1)), &dialog);
    QTextEdit changelog(&dialog);
    changelog.setAcceptRichText(false);
    repository.setReadOnly(!binding.isEmpty());
    packId.setReadOnly(!binding.isEmpty());
    generation.setReadOnly(!binding.isEmpty());
    packId.setPlaceholderText(tr("Leave blank for a new pack"));
    form.addRow(tr("Public GitHub repository"), &repository);
    form.addRow(tr("Existing pack ID"), &packId);
    form.addRow(tr("Key generation"), &generation);
    form.addRow(tr("Changelog"), &changelog);
    QCheckBox rotate(tr("Replace the invite for future updates"), &dialog);
    rotate.setToolTip(tr("Players will need the new code to receive this and later updates."));
    if (binding.value("revision").toInteger() > 0)
        form.addRow(&rotate);
    else
        rotate.hide();
    QLabel description(tr("The selected files and changelog will be encrypted. Anyone with the invite can install this update."), &dialog);
    description.setWordWrap(true);
    form.addRow(&description);
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons.button(QDialogButtonBox::Ok)->setText(tr("Publish"));
    form.addRow(&buttons);
    connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted)
        return;
    if (!m_publishButton->isEnabled()) {
        QMessageBox::information(this, tr("Preview changed"), tr("Refresh the preview before publishing."));
        return;
    }
    request.repository = repository.text().trimmed().toLower();
    request.packId = packId.text().trimmed();
    request.generation = request.packId.isEmpty() ? 1 : generation.text().trimmed().toLongLong();
    request.rotateInvite = rotate.isChecked();
    request.manifest = m_snapshot;
    request.manifest.insert("changelog", changelog.toPlainText());

    m_publishing = true;
    setSnapshotReady(false);
    m_status->setText(tr("Publishing encrypted update…"));
    auto* watcher = new QFutureWatcher<PackPublisher::Result>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const auto result = watcher->result();
        watcher->deleteLater();
        m_publishing = false;
        showPublishResult(result);
        openedImpl();
    });
    watcher->setFuture(QtConcurrent::run(PackPublisher::publish, request));
}

void PackExportPreviewPage::showPublishResult(const PackPublisher::Result& result)
{
    if (result.revision == 0) {
        QMessageBox::critical(this, tr("Publish failed"), result.error);
        return;
    }
    QMessageBox message(this);
    message.setWindowTitle(tr("Update published"));
    message.setTextFormat(Qt::PlainText);
    message.setText(tr("Revision %1 is current on GitHub.").arg(result.revision));
    if (!result.error.isEmpty())
        message.setInformativeText(result.error);
    auto* copy = message.addButton(tr("Copy invite"), QMessageBox::ActionRole);
    message.addButton(QMessageBox::Close);
    message.exec();
    if (message.clickedButton() == copy)
        QApplication::clipboard()->setText(result.invite);
}

void PackExportPreviewPage::showPackHistory()
{
    if (m_publishing)
        return;
    const auto root = m_instance->instanceRoot();
    const auto current = PackPublisher::readBinding(root).value("revision").toInteger();
    const auto working = PackPublisher::workingRevision(root);
    QMessageBox history(QMessageBox::Information, tr("Pack history"),
                        current > 0 ? tr("Last published revision %1").arg(current) : tr("Publish an update to start tracking pack history."),
                        QMessageBox::Close, this);
    history.setInformativeText(working > 0 ? tr("Confirmed working revision %1").arg(working) : tr("No working backup has been marked."));
    auto* mark = history.addButton(tr("Mark working"), QMessageBox::ActionRole);
    auto* open = history.addButton(tr("Open backup instance"), QMessageBox::ActionRole);
    auto* restore = history.addButton(tr("Restore backup for everyone"), QMessageBox::ActionRole);
    mark->setEnabled(current > 0);
    open->setEnabled(working > 0);
    restore->setEnabled(working > 0);
    history.exec();
    const auto choice = history.clickedButton();
    if (choice != mark && choice != open && choice != restore)
        return;
    if (choice == mark && QMessageBox::question(this, tr("Mark working"),
            tr("Confirm that revision %1 has been tested with your server.").arg(current),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
        return;
    if (choice == restore && QMessageBox::question(this, tr("Restore backup for everyone"),
            tr("Publish working revision %1 as a new update? Subscribers will receive it on Play. "
               "Back up the server world separately before changing server mods or Minecraft versions.").arg(working),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
        return;

    m_publishing = true;
    setSnapshotReady(false);
    if (choice == mark) {
        m_status->setText(tr("Saving the verified working backup…"));
        auto* watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, current] {
            const auto error = watcher->result();
            watcher->deleteLater();
            m_publishing = false;
            if (error.isEmpty())
                QMessageBox::information(this, tr("Working backup saved"), tr("Revision %1 is marked working.").arg(current));
            else
                QMessageBox::warning(this, tr("Backup failed"), error);
            openedImpl();
        });
        watcher->setFuture(QtConcurrent::run(PackPublisher::markWorking, root, current));
    } else if (choice == open) {
        m_status->setText(tr("Opening the working backup…"));
        auto* watcher = new QFutureWatcher<PackPublisher::Backup>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, working] {
            const auto backup = watcher->result();
            watcher->deleteLater();
            if (backup.error.isEmpty()) {
                auto* import = new LocalPackImportTask(backup.snapshot);
                import->setName(tr("%1 (working backup %2)").arg(m_instance->name()).arg(working));
                unique_qobject_ptr<Task> task(APPLICATION->instances()->wrapInstanceTask(import));
                ProgressDialog progress(this);
                progress.setSkipButton(true, tr("Cancel"));
                progress.execWithTask(task.get());
                if (!task->failReason().isEmpty())
                    QMessageBox::warning(this, tr("Backup instance failed"), task->failReason());
            } else {
                QMessageBox::warning(this, tr("Backup instance failed"), backup.error);
            }
            m_publishing = false;
            openedImpl();
        });
        watcher->setFuture(QtConcurrent::run(PackPublisher::openWorking, root));
    } else {
        m_status->setText(tr("Publishing the working backup…"));
        auto* watcher = new QFutureWatcher<PackPublisher::Result>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
            const auto result = watcher->result();
            watcher->deleteLater();
            m_publishing = false;
            showPublishResult(result);
            openedImpl();
        });
        watcher->setFuture(QtConcurrent::run(PackPublisher::restoreWorking, root, working));
    }
}
