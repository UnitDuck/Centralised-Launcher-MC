// SPDX-License-Identifier: GPL-3.0-only

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrlQuery>
#include <algorithm>

#include "minecraft/ManagedPackBundle.h"
#include "minecraft/PackPublisher.h"
#include "minecraft/PackReleaseCrypto.h"
#include "minecraft/PackSubscription.h"
#include "minecraft/PackUpdate.h"

namespace {
QByteArray read(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

QByteArray json(const QJsonObject& value)
{
    return QJsonDocument(value).toJson(QJsonDocument::Compact);
}

bool write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).absolutePath()) && file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QString sha(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QByteArray field(const QJsonObject& value, const char* key)
{
    return QByteArray::fromBase64(value.value(QLatin1StringView(key)).toString().toLatin1(), QByteArray::Base64UrlEncoding);
}

QByteArray contents(const QByteArray& record)
{
    return json({ { "type", "file" }, { "encoding", "base64" }, { "sha", QString(40, 'a') },
                  { "content", QString::fromLatin1(record.toBase64()) } });
}

class Reply : public QNetworkReply {
   public:
    Reply(const QNetworkRequest& request, QObject* parent, int status, QByteArray body = {}, const QUrl& redirect = {})
        : QNetworkReply(parent), m_body(std::move(body))
    {
        setRequest(request);
        setUrl(request.url());
        if (status)
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        if (!redirect.isEmpty())
            setAttribute(QNetworkRequest::RedirectionTargetAttribute, redirect);
        if (status == 404)
            setError(ContentNotFoundError, "HTTP 404");
        else if (status == 409)
            setError(UnknownContentError, "HTTP 409");
        else if (status >= 500)
            setError(UnknownServerError, "Server error");
        else if (!status)
            setError(TimeoutError, "timeout");
        open(QIODevice::ReadOnly);
        QTimer::singleShot(0, this, [this] {
            if (!isFinished()) {
                emit readyRead();
                setFinished(true);
                emit finished();
            }
        });
    }

    void abort() override
    {
        if (!isFinished()) {
            setError(OperationCanceledError, "aborted");
            setFinished(true);
            emit finished();
        }
    }

    qint64 bytesAvailable() const override { return m_body.size() - m_position + QNetworkReply::bytesAvailable(); }

   protected:
    qint64 readData(char* output, qint64 capacity) override
    {
        const auto count = qMin<qint64>(capacity, m_body.size() - m_position);
        if (count <= 0)
            return -1;
        std::copy_n(m_body.constData() + m_position, count, output);
        m_position += count;
        return count;
    }

   private:
    QByteArray m_body;
    qint64 m_position = 0;
};

class GitHub : public QNetworkAccessManager {
   public:
    enum Scenario { Retry, RejectedDigest, PointerConflict };
    Scenario scenario = Retry;
    QByteArray current;
    QByteArray previousAsset;
    QByteArray latestAsset;
    QJsonObject update;
    int uploads = 0;
    int writes = 0;
    int pointerReads = 0;
    bool publicDownload = false;
    bool subscriber = false;
    bool validRequests = true;
    QString firstUploadName;

   protected:
    QNetworkReply* createRequest(Operation op, const QNetworkRequest& request, QIODevice* data) override
    {
        const auto host = request.url().host();
        const auto path = request.url().path();
        const auto root = QStringLiteral("/repos/example-owner/managed-pack-fixture");
        const auto pointer = root + "/contents/packs/00112233445566778899aabbccddeeff/current.json";
        auto respond = [&](int status, const QByteArray& body = {}) { return new Reply(request, this, status, body); };
        const bool download = path.startsWith(root + "/releases/assets/") || host == "release-assets.githubusercontent.com";
        validRequests &= request.url().scheme() == "https" &&
                         request.rawHeader("Authorization") == (subscriber || download ? "" : "Bearer github_pat_fixture");
        if (host == "api.github.com" && path == root && op == GetOperation)
            return respond(200, json({ { "private", false }, { "default_branch", "main" }, { "full_name", "Example-Owner/Managed-Pack-Fixture" } }));
        if (host == "api.github.com" && path == pointer && op == GetOperation) {
            ++pointerReads;
            const QUrlQuery query(request.url());
            validRequests &= subscriber ? !query.queryItemValue("centralised_check").isEmpty() : query.queryItemValue("ref") == "main";
            return current.isEmpty() ? respond(404) : respond(200, contents(current));
        }
        if (host == "api.github.com" && path == pointer && op == CustomOperation && data &&
            request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PUT") {
            ++writes;
            update = QJsonDocument::fromJson(data->readAll()).object();
            validRequests &= update.value("branch").toString() == "main";
            if (scenario == PointerConflict)
                return respond(409);
            current = QByteArray::fromBase64(update.value("content").toString().toLatin1());
            return respond(0);  // The write reached GitHub before the client timed out.
        }
        if (host == "api.github.com" && path == root + "/releases" && op == CustomOperation && data &&
            request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "POST") {
            const auto body = QJsonDocument::fromJson(data->readAll()).object();
            const auto tag = body.value("tag_name").toString();
            validRequests &= tag.startsWith("clmc-") && !body.contains("body") && !body.contains("name");
            return respond(201, json({ { "tag_name", tag }, { "id", 2 }, { "draft", false } }));
        }
        if (host == "api.github.com" && download && op == GetOperation) {
            validRequests &= request.rawHeader("Accept") == "application/octet-stream";
            return new Reply(request, this, 302, {}, QUrl("https://release-assets.githubusercontent.com/fixture"));
        }
        if (host == "release-assets.githubusercontent.com" && path == "/fixture" && op == GetOperation) {
            publicDownload = true;
            return respond(200, previousAsset);
        }
        if (host == "api.github.com" && path == root + "/releases/2/assets" && op == GetOperation)
            return respond(200, QJsonDocument(QJsonArray{ QJsonObject{ { "name", firstUploadName }, { "state", "starter" } } }).toJson());
        if (host == "uploads.github.com" && path == root + "/releases/2/assets" && op == PostOperation && data) {
            ++uploads;
            latestAsset = data->readAll();
            const auto name = QUrlQuery(request.url()).queryItemValue("name");
            validRequests &= latestAsset.startsWith("CLPK1") && request.header(QNetworkRequest::ContentLengthHeader).toLongLong() == latestAsset.size();
            if (scenario == Retry && uploads == 1) {
                firstUploadName = name;
                return respond(502);
            }
            validRequests &= name.endsWith(".clpk") && name != firstUploadName;
            const auto digest = QCryptographicHash::hash(latestAsset, QCryptographicHash::Sha256).toHex();
            return respond(201, json({ { "name", name }, { "id", 3 }, { "size", latestAsset.size() }, { "state", "uploaded" },
                                       { "digest", scenario == RejectedDigest ? QString("sha256:wrong") : "sha256:" + QString::fromLatin1(digest) } }));
        }
        validRequests = false;
        return respond(404);
    }
};
}

class PackPublisherTest : public QObject {
    Q_OBJECT

   private slots:
    void subscribe()
    {
        const auto fixture = QFINDTESTDATA("testdata/managed-pack-v1/invite.txt");
        QVERIFY(!fixture.isEmpty());
        const auto dir = QFileInfo(fixture).absoluteDir();
        const auto code = QString::fromLatin1(read(fixture)).trimmed();
        GitHub network;
        network.subscriber = true;
        network.current = read(dir.filePath("current.json"));
        network.previousAsset = read(dir.filePath("asset.clpk"));

        const auto reviewed = PackSubscription::previewWithNetwork(network, " \t" + code + "\r\n");
        QVERIFY2(reviewed.error.isEmpty(), qPrintable(reviewed.error));
        QVERIFY(network.validRequests);
        QVERIFY(network.publicDownload);
        QCOMPARE(reviewed.manifest.value("name").toString(), QStringLiteral("Managed Pack Smoke Test"));
        QCOMPARE(reviewed.manifest.value("server").toObject().value("address").toString(), QStringLiteral("127.0.0.1:25566"));
        QCOMPARE(reviewed.state.value("verified").toObject().value("revision").toInteger(), 1);
        QCOMPARE(reviewed.readKey.size(), 32);
        QVERIFY(!reviewed.state.contains("readKey"));
        QVERIFY(reviewed.state.value("keyRef").toString().startsWith("pack-read/"));
        QVERIFY(QFile::exists(reviewed.snapshot));

        const auto reads = network.pointerReads;
        const auto malformed = PackSubscription::previewWithNetwork(network, code + "=");
        QVERIFY(!malformed.error.isEmpty());
        QCOMPARE(network.pointerReads, reads);

        network.publicDownload = false;
        auto tampered = QJsonDocument::fromJson(network.current).object();
        tampered.insert("signature", QString(86, 'A'));
        network.current = json(tampered);
        const auto rejected = PackSubscription::previewWithNetwork(network, code);
        QVERIFY(!rejected.error.isEmpty());
        QVERIFY(!rejected.staging);
        QVERIFY(!network.publicDownload);

        network.current = read(dir.filePath("current.json"));
        network.previousAsset[49] ^= 1;
        const auto damaged = PackSubscription::previewWithNetwork(network, code);
        QVERIFY(network.publicDownload);
        QVERIFY(!damaged.error.isEmpty());
        QVERIFY(!damaged.staging);
    }

    void rotateInvite()
    {
        using PackSubscription::Connection;
        const auto fixture = QFINDTESTDATA("testdata/managed-pack-v1/invite.txt");
        QVERIFY(!fixture.isEmpty());
        const auto dir = QFileInfo(fixture).absoluteDir();
        const auto oldCode = QString::fromLatin1(read(fixture)).trimmed();
        GitHub network;
        network.subscriber = true;
        network.current = read(dir.filePath("current.json"));
        network.previousAsset = read(dir.filePath("asset.clpk"));
        const auto before = PackSubscription::previewWithNetwork(network, oldCode);
        QVERIFY2(before.error.isEmpty(), qPrintable(before.error));
        auto saved = before.state;
        saved.insert("installed", QJsonObject{ { "generation", 1 }, { "revision", 1 } });
        saved.insert("maxRamOverrideMiB", 4096);
        QCOMPARE(PackSubscription::connection(saved, before.state), Connection::Existing);

        network.subscriber = false;
        auto manifest = before.manifest;
        manifest.insert("files", QJsonArray{ manifest.value("files").toArray().first() });
        const auto seed = QByteArray(32, '\x11');
        const auto newKey = QByteArray(32, '\x42');
        PackPublisher::Request request{ "example-owner/managed-pack-fixture", before.state.value("packId").toString(), 1, {},
                                        dir.filePath("files"), manifest };
        const auto digest = before.state.value("verified").toObject().value("payloadSha256").toString();
        const auto rotated = PackPublisher::publishRevision(network, request, "github_pat_fixture", seed + before.readKey, 1, digest, false, newKey);
        QVERIFY2(rotated.error.isEmpty(), qPrintable(rotated.error));
        QCOMPARE(rotated.revision, 2);
        network.previousAsset = network.latestAsset;
        network.subscriber = true;
        network.publicDownload = false;
        const auto expired = PackSubscription::previewWithNetwork(network, oldCode);
        QVERIFY(expired.error.contains("new invite"));
        QVERIFY(!network.publicDownload);
        const auto replacement = PackSubscription::previewWithNetwork(network, rotated.invite);
        QVERIFY2(replacement.error.isEmpty(), qPrintable(replacement.error));
        QVERIFY(network.validRequests);
        QCOMPARE(replacement.state.value("publicKey"), saved.value("publicKey"));
        QCOMPARE(replacement.state.value("generation").toInteger(), 2);
        QCOMPARE(PackSubscription::connection(saved, replacement.state), Connection::Replacement);

        auto conflict = replacement.state;
        conflict.insert("repo", "another-repo");
        QCOMPARE(PackSubscription::connection(saved, conflict), Connection::Conflict);
        conflict = replacement.state;
        auto stale = conflict.value("verified").toObject();
        stale.insert("revision", 1);
        conflict.insert("verified", stale);
        QCOMPARE(PackSubscription::connection(saved, conflict), Connection::Conflict);

        QTemporaryDir staging;
        QVERIFY(staging.isValid());
        QFile encrypted(staging.filePath("rotated.clpk"));
        QVERIFY(encrypted.open(QIODevice::WriteOnly));
        QCOMPARE(encrypted.write(network.latestAsset), network.latestAsset.size());
        encrypted.close();
        QVERIFY(!PackReleaseCrypto::decryptAsset(encrypted.fileName(), staging.filePath("rejected.zip"), before.readKey,
                                                 { request.packId, 2, 2 }));
        QVERIFY(!QFile::exists(staging.filePath("rejected.zip")));
    }

    void checkUpdateAndRecover()
    {
        const auto fixture = QFINDTESTDATA("testdata/managed-pack-v1/invite.txt");
        QVERIFY(!fixture.isEmpty());
        const auto dir = QFileInfo(fixture).absoluteDir();
        GitHub network;
        network.subscriber = true;
        const auto oldRecord = read(dir.filePath("current.json"));
        network.current = oldRecord;
        network.previousAsset = read(dir.filePath("asset.clpk"));
        const auto before = PackSubscription::previewWithNetwork(network, QString::fromLatin1(read(fixture)));
        QVERIFY2(before.error.isEmpty(), qPrintable(before.error));
        auto saved = before.state;
        QTemporaryDir instance;
        QVERIFY(instance.isValid());
        QVERIFY(!PackUpdate::gameProcessMayBeRunning(instance.path()));
        QVERIFY(PackUpdate::rememberGameProcess(instance.path(), QCoreApplication::applicationPid()));
        QVERIFY(PackUpdate::gameProcessMayBeRunning(instance.path()));
        PackUpdate::forgetGameProcess(instance.path());
        QVERIFY(!PackUpdate::gameProcessMayBeRunning(instance.path()));
        const auto game = instance.filePath("minecraft");
        const auto config = QStringLiteral("config/managed-smoke.properties");
        const auto first = before.manifest.value("files").toArray().first().toObject();
        auto old = before.manifest;
        old.insert("files", QJsonArray{ first });
        auto server = old.value("server").toObject();
        server.remove("loginMode");
        QVERIFY(ManagedPack::writeLocalState(instance.path(), old, server));
        const auto local = ManagedPack::readLocalState(instance.path());
        QJsonObject installed{ { "revision", 1 }, { "generation", 1 }, { "files", local.value("files") }, { "seededServer", server } };
        saved.insert("installed", installed);
        saved.insert("maxRamOverrideMiB", 4096);
        const auto statePath = instance.filePath("subscription.json");
        QVERIFY(write(statePath, json(saved)));
        QVERIFY(write(instance.filePath("minecraft/" + config), "player config"));
        QVERIFY(write(instance.filePath("minecraft/saves/personal/level.dat"), "world"));
        QVERIFY(write(instance.filePath("minecraft/options.txt"), "keybinds"));
        QVERIFY(write(instance.filePath("mmc-pack.json"),
                      json({ { "formatVersion", 1 },
                             { "components", QJsonArray{
                                 QJsonObject{ { "uid", "net.minecraft" }, { "version", old.value("minecraft") }, { "important", true } },
                                 QJsonObject{ { "uid", "net.fabricmc.fabric-loader" }, { "version", old.value("fabricLoader") } },
                                 QJsonObject{ { "uid", "net.fabricmc.intermediary" }, { "dependencyOnly", true } } } } })));

        network.publicDownload = false;
        const auto same = PackSubscription::checkUpdateWithNetwork(network, instance.path(), before.readKey);
        QVERIFY(same.error.isEmpty());
        QVERIFY(!same.staging);
        QVERIFY(!network.publicDownload);

        QTemporaryDir source;
        QVERIFY(source.isValid());
        const QByteArray updated = "publisher config";
        QVERIFY(write(source.filePath(config), updated));
        auto changedFile = first;
        changedFile.insert("size", updated.size());
        changedFile.insert("sha256", sha(updated));
        auto manifest = old;
        manifest.insert("fabricLoader", "0.20.2");
        manifest.insert("files", QJsonArray{ changedFile });
        PackPublisher::Request request{ "example-owner/managed-pack-fixture", before.state.value("packId").toString(), 1, {},
                                        source.path(), manifest };
        network.subscriber = false;
        const auto seed = QByteArray(32, '\x11');
        const auto published = PackPublisher::publishRevision(network, request, "github_pat_fixture", seed + before.readKey, 1,
                                                              saved.value("verified").toObject().value("payloadSha256").toString());
        QVERIFY2(published.error.isEmpty(), qPrintable(published.error));
        const auto newRecord = network.current;
        network.subscriber = true;
        network.previousAsset.clear();
        const auto failed = PackSubscription::checkUpdateWithNetwork(network, instance.path(), before.readKey);
        QVERIFY(!failed.error.isEmpty());
        const auto verified = PackSubscription::readState(instance.path());
        QCOMPARE(verified.value("verified").toObject().value("revision").toInteger(), 2);
        QCOMPARE(verified.value("installed").toObject().value("revision").toInteger(), 1);

        network.current = oldRecord;
        network.publicDownload = false;
        const auto stale = PackSubscription::checkUpdateWithNetwork(network, instance.path(), before.readKey);
        QVERIFY(stale.error.contains("stale"));
        QVERIFY(!network.publicDownload);
        network.current = newRecord;
        network.previousAsset = network.latestAsset;
        const auto retry = PackSubscription::checkUpdateWithNetwork(network, instance.path(), before.readKey);
        QVERIFY2(retry.error.isEmpty(), qPrintable(retry.error));
        const auto payload = source.filePath("verified");
        const auto bundle = ManagedPack::prepareBundle(retry.snapshot, payload);
        QVERIFY2(bundle.error.isEmpty(), qPrintable(bundle.error));
        const auto error = PackUpdate::install(instance.path(), game, payload, bundle.manifest, retry.state);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(read(instance.filePath("minecraft/" + config)), updated);
        QCOMPARE(read(instance.filePath("config-backups/before-revision-2/" + config)), QByteArray("player config"));
        QCOMPARE(read(instance.filePath("minecraft/saves/personal/level.dat")), QByteArray("world"));
        QCOMPARE(read(instance.filePath("minecraft/options.txt")), QByteArray("keybinds"));
        const auto profile = QJsonDocument::fromJson(read(instance.filePath("mmc-pack.json"))).object().value("components").toArray();
        QCOMPARE(profile.size(), 2);
        QCOMPARE(profile.at(1).toObject().value("version").toString(), QStringLiteral("0.20.2"));
        auto after = PackSubscription::readState(instance.path());
        QCOMPARE(after.value("installed").toObject().value("revision").toInteger(), 2);
        QCOMPARE(after.value("maxRamOverrideMiB").toInteger(), 4096);

        // Simulate a crash after the first replacement but before installed state was committed.
        const auto work = instance.filePath(".pack-update/");
        const auto oldState = read(statePath);
        installed = after.value("installed").toObject();
        installed.insert("revision", 3);
        after.insert("installed", installed);
        const auto newState = json(after);
        const QByteArray third = "replacement from interrupted update";
        QVERIFY(write(instance.filePath("minecraft/" + config), third));
        QVERIFY(write(work + "1", newState));
        const QJsonArray operations{ QJsonObject{ { "path", "minecraft/" + config }, { "before", sha(updated) }, { "after", sha(third) } },
                                     QJsonObject{ { "path", "subscription.json" }, { "before", sha(oldState) }, { "after", sha(newState) } } };
        QVERIFY(write(work + "journal.json", json({ { "v", 1 }, { "revision", 3 }, { "gameDir", "minecraft" },
                                                   { "operations", operations } })));
        const auto recovery = PackUpdate::recover(instance.path(), game);
        QVERIFY2(recovery.isEmpty(), qPrintable(recovery));
        QCOMPARE(read(statePath), newState);
        QVERIFY(!QFile::exists(work + "journal.json"));
    }

    void managedModsInventory()
    {
        QTemporaryDir instance;
        QVERIFY(instance.isValid());
        const auto game = instance.filePath("minecraft");
        QVERIFY(write(QDir(game).filePath("mods/published.jar"), "published"));
        QVERIFY(write(QDir(game).filePath("mods/personal.jar"), "personal"));
        const auto packId = QStringLiteral("00112233445566778899aabbccddeeff");
        const QJsonObject server{ { "name", "Fixture" }, { "address", "localhost" } };
        const QJsonObject manifest{ { "v", 1 }, { "packId", packId }, { "revision", 1 }, { "generation", 1 },
                                    { "files", QJsonArray{ QJsonObject{ { "path", "mods/published.jar" }, { "size", 9 },
                                                                      { "sha256", sha("published") } } } } };
        QVERIFY(ManagedPack::writeLocalState(instance.path(), manifest, server));
        QVERIFY(PackUpdate::installedInventory(instance.path()).isEmpty());
        const auto local = ManagedPack::readLocalState(instance.path());
        QJsonObject installed{ { "revision", 1 }, { "generation", 1 }, { "files", local.value("files") }, { "seededServer", server } };
        const auto subscription = instance.filePath("subscription.json");
        QVERIFY(write(subscription, json({ { "v", 1 }, { "packId", packId }, { "installed", installed } })));
        const auto inventory = PackUpdate::installedInventory(instance.path());
        QVERIFY(!inventory.isEmpty());
        QCOMPARE(ManagedPack::extraMods(game, inventory), QStringList{ "personal.jar" });
        installed.insert("files", QJsonArray{});
        QVERIFY(write(subscription, json({ { "v", 1 }, { "packId", packId }, { "installed", installed } })));
        QVERIFY(PackUpdate::installedInventory(instance.path()).isEmpty());
        QVERIFY(QFile::exists(QDir(game).filePath("mods/personal.jar")));
        QVERIFY(QFile::exists(QDir(game).filePath("mods/published.jar")));
    }

    void visualPackDownloads()
    {
        QTemporaryDir staging;
        QVERIFY(staging.isValid());
        const auto fixture = QFINDTESTDATA("testdata/managed-pack-v1/manifest.json");
        QVERIFY(!fixture.isEmpty());
        auto manifest = QJsonDocument::fromJson(read(fixture)).object();
        const QMap<QString, QString> downloads{
            { "mods/Allowed.jar", "https://edge.forgecdn.net/files/1234/57/Allowed.jar" },
            { "mods/Resourcify (26.3-fabric)-1.8.8.jar", "https://cdn.modrinth.com/data/RLzHAoZe/versions/jOSph1PB/Resourcify%20%2826.3-fabric%29-1.8.8.jar" },
            { "resourcepacks/Textures [HD].zip", "https://cdn.modrinth.com/data/demo/versions/one/Textures%20%5BHD%5D.zip" },
            { "shaderpacks/Lighting.zip", "https://edge.forgecdn.net/files/1234/56/Lighting.zip" },
            { "texturepacks/Legacy.zip", "https://cdn.modrinth.com/data/demo/versions/one/Legacy.zip" },
        };
        const QByteArray bytes = "visual pack fixture";
        QJsonArray inventory;
        for (auto it = downloads.cbegin(); it != downloads.cend(); ++it) {
            QVERIFY(write(staging.filePath(it.key()), bytes));
            inventory.append(QJsonObject{ { "path", it.key() }, { "size", bytes.size() }, { "sha256", sha(bytes) },
                                          { "source", QJsonObject{ { "kind", "download" }, { "url", it.value() } } } });
        }
        manifest.insert("files", inventory);
        const auto snapshot = staging.filePath("visual-packs.clpack");
        const auto error = ManagedPack::buildSnapshot(staging.path(), manifest, snapshot);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const auto bundle = ManagedPack::prepareBundle(snapshot, staging.filePath("extracted"));
        QVERIFY2(bundle.error.isEmpty(), qPrintable(bundle.error));
        QCOMPARE(bundle.downloads.size(), downloads.size());
        for (const auto& file : bundle.downloads) {
            QCOMPARE(file.url, QUrl(downloads.value(file.path)));
            QCOMPARE(file.sha256.toHex(), sha(bytes).toLatin1());
        }
        QVERIFY(!ManagedPack::validPath("shaderpacks/../Lighting.zip"));
        QVERIFY(!ManagedPack::validPath("shaderpacks/NUL.zip"));
        QVERIFY(!ManagedPack::validPath("shaderpacks/Lighting.jar"));
        QVERIFY(!ManagedPack::validPath("mods/../Resourcify (26.3-fabric)-1.8.8.jar"));
        QVERIFY(!ManagedPack::validPath("mods/NUL.jar"));
        QVERIFY(!ManagedPack::validPath("mods/Resourcify (26.3-fabric).zip"));
        QVERIFY(!ManagedPack::supportedDownload(QUrl(downloads.value("shaderpacks/Lighting.zip")), "mods/Lighting.jar"));
        QVERIFY(!ManagedPack::supportedDownload(QUrl(downloads.value("mods/Allowed.jar")), "config/Allowed.jar"));
        const QUrl edge("https://edge.forgecdn.net/files/1234/57/Allowed+Name.jar");
        const QUrl media("https://mediafilez.forgecdn.net/files/1234/57/Allowed%2BName.jar");
        QVERIFY(ManagedPack::supportedDownloadRedirect(edge, media, "mods/Allowed+Name.jar"));
        QVERIFY(!ManagedPack::supportedDownloadRedirect(edge, media, "config/Allowed+Name.jar"));
        QVERIFY(!ManagedPack::supportedDownloadRedirect(media, media, "mods/Allowed+Name.jar"));
        QVERIFY(!ManagedPack::supportedDownloadRedirect(edge, QUrl("https://mediafilez.forgecdn.net/files/1234/58/Allowed+Name.jar"), "mods/Allowed+Name.jar"));
        QVERIFY(!ManagedPack::supportedDownloadRedirect(edge, QUrl("https://example.org/files/1234/57/Allowed+Name.jar"), "mods/Allowed+Name.jar"));
        QVERIFY(!ManagedPack::supportedDownloadRedirect(edge, QUrl("https://mediafilez.forgecdn.net/files/1234/57/Allowed+Name.jar?q=1"), "mods/Allowed+Name.jar"));
        QVERIFY(!ManagedPack::supportedDownload(QUrl("https://edge.forgecdn.net/files/1234/56/Lighting.zip?api-key=fixture"), "shaderpacks/Lighting.zip"));
        QVERIFY(!ManagedPack::supportedDownload(QUrl("https://edge.forgecdn.net/files/1234/56/Other.zip"), "shaderpacks/Lighting.zip"));
    }

    void restoreAndUnsubscribe()
    {
        QTemporaryDir instance;
        QVERIFY(instance.isValid());
        const auto game = instance.filePath("minecraft");
        const auto file = QStringLiteral("config/fixture.cfg");
        const auto shader = QStringLiteral("shaderpacks/Managed.zip");
        const auto resource = QStringLiteral("resourcepacks/Managed.zip");
        const auto legacy = QStringLiteral("texturepacks/Local.zip");
        const auto target = QDir(game).filePath(file);
        const QByteArray original = "my config";
        const QByteArray replacement = "published config";
        QVERIFY(write(target, original));
        QVERIFY(write(QDir(game).filePath(shader), "old shader"));
        QVERIFY(write(QDir(game).filePath(legacy), "personal textures"));
        QVERIFY(write(QDir(game).filePath("saves/world/level.dat"), "world"));
        QVERIFY(write(instance.filePath("instance.cfg"), "OverrideMemory=true\nMaxMemAlloc=4096\n"));
        QVERIFY(write(instance.filePath("mmc-pack.json"), json({ { "formatVersion", 1 }, { "components", QJsonArray{} } })));
        const QJsonObject server{ { "name", "Test" }, { "address", "localhost" }, { "loginMode", "username" } };
        auto manifest = QJsonObject{ { "v", 1 }, { "packId", "00112233445566778899aabbccddeeff" }, { "revision", 1 },
                                     { "generation", 1 }, { "minecraft", "26.3" }, { "fabricLoader", "0.20.1" }, { "server", server },
                                     { "files", QJsonArray{ QJsonObject{ { "path", file }, { "sha256", sha("old published config") } },
                                                            QJsonObject{ { "path", shader }, { "sha256", sha("old shader") } } } } };
        QVERIFY(ManagedPack::writeLocalState(instance.path(), manifest, server));
        const auto local = ManagedPack::readLocalState(instance.path());
        const QJsonObject installed{ { "revision", 1 }, { "generation", 1 }, { "files", local.value("files") }, { "seededServer", server } };
        const QJsonObject verified{ { "revision", 2 }, { "generation", 1 }, { "payloadSha256", sha("signed pointer") } };
        const QJsonObject subscription{ { "v", 1 }, { "packId", manifest.value("packId") }, { "installed", installed },
                                        { "verified", verified }, { "maxRamOverrideMiB", 4096 } };
        QVERIFY(write(instance.filePath("subscription.json"), json(subscription)));
        QVERIFY(PackUpdate::installedUsable(instance.path(), game));
        QTemporaryDir payload;
        QVERIFY(payload.isValid());
        QVERIFY(write(payload.filePath(file), replacement));
        QVERIFY(write(payload.filePath(resource), "new textures"));
        manifest.insert("revision", 2);
        manifest.insert("files", QJsonArray{ QJsonObject{ { "path", file }, { "sha256", sha(replacement) } },
                                              QJsonObject{ { "path", resource }, { "sha256", sha("new textures") } } });
        const auto install = PackUpdate::install(instance.path(), game, payload.path(), manifest, subscription);
        QVERIFY2(install.isEmpty(), qPrintable(install));
        QVERIFY(PackUpdate::hasPrevious(instance.path()));
        QCOMPARE(read(target), replacement);
        QVERIFY(!QFile::exists(QDir(game).filePath(shader)));
        QCOMPARE(read(QDir(game).filePath(resource)), QByteArray("new textures"));
        QCOMPARE(read(QDir(game).filePath(legacy)), QByteArray("personal textures"));
        QVERIFY(write(target, "edited after update"));
        const auto restore = PackUpdate::restorePrevious(instance.path(), game);
        QVERIFY2(restore.isEmpty(), qPrintable(restore));
        QCOMPARE(read(target), original);
        QCOMPARE(read(QDir(game).filePath(shader)), QByteArray("old shader"));
        QVERIFY(!QFile::exists(QDir(game).filePath(resource)));
        QCOMPARE(read(instance.filePath("pack-backups/before-revision-2/rollback-config/" + file)), QByteArray("edited after update"));
        QCOMPARE(PackSubscription::readState(instance.path()), subscription);
        const auto retry = PackUpdate::install(instance.path(), game, payload.path(), manifest, subscription);
        QVERIFY2(retry.isEmpty(), qPrintable(retry));
        const auto detach = PackUpdate::unsubscribe(instance.path(), game);
        QVERIFY2(detach.isEmpty(), qPrintable(detach));
        QVERIFY(!QFile::exists(instance.filePath("subscription.json")));
        QCOMPARE(read(target), replacement);
        QCOMPARE(read(QDir(game).filePath("saves/world/level.dat")), QByteArray("world"));
        QVERIFY(read(instance.filePath("instance.cfg")).contains("MaxMemAlloc=4096"));
    }

    void publisherRestore()
    {
        const auto fixture = QFINDTESTDATA("testdata/managed-pack-v1/invite.txt");
        QVERIFY(!fixture.isEmpty());
        const auto dir = QFileInfo(fixture).absoluteDir();
        const auto code = QString::fromLatin1(read(fixture));
        GitHub network;
        network.subscriber = true;
        network.current = read(dir.filePath("current.json"));
        network.previousAsset = read(dir.filePath("asset.clpk"));
        const auto original = PackSubscription::previewWithNetwork(network, code);
        QVERIFY2(original.error.isEmpty(), qPrintable(original.error));

        QTemporaryDir admin;
        QVERIFY(admin.isValid());
        const auto repository = QStringLiteral("example-owner/managed-pack-fixture");
        const auto packId = original.state.value("packId").toString();
        const auto seed = QByteArray(32, '\x11');
        const auto keys = seed + original.readKey;
        const auto binding = [&](qint64 revision, const QString& digest) {
            return json({ { "v", 1 }, { "repository", repository }, { "packId", packId }, { "generation", 1 },
                          { "revision", revision }, { "payloadSha256", digest } });
        };
        auto digest = original.state.value("verified").toObject().value("payloadSha256").toString();
        QVERIFY(write(admin.filePath("publisher.json"), binding(1, digest)));
        const auto mark = PackPublisher::markWorkingWithNetwork(network, admin.path(), 1, keys);
        QVERIFY2(mark.isEmpty(), qPrintable(mark));
        QCOMPARE(PackPublisher::workingRevision(admin.path()), 1);
        const auto retained = PackPublisher::openWorkingWithKeys(admin.path(), seed, original.readKey);
        QVERIFY2(retained.error.isEmpty(), qPrintable(retained.error));
        QCOMPARE(read(retained.snapshot), read(original.snapshot));
        QVERIFY(!PackPublisher::openWorkingWithKeys(admin.path(), seed, QByteArray(32, '\x7f')).error.isEmpty());

        const auto workingBundle = ManagedPack::prepareBundle(retained.snapshot, admin.filePath("working-files"));
        QVERIFY2(workingBundle.error.isEmpty(), qPrintable(workingBundle.error));
        QCOMPARE(workingBundle.downloads.size(), 1);
        const auto config = QStringLiteral("config/managed-smoke.properties");
        const auto mod = workingBundle.downloads.first();
        const auto workingConfig = read(admin.filePath("working-files/" + config));

        // The actual pinned Modrinth download belongs to the network installer. Use the snapshot's
        // bundled config for the local transaction and verify the pinned entry separately below.
        auto localManifest = workingBundle.manifest;
        localManifest.insert("files", QJsonArray{ localManifest.value("files").toArray().first() });
        QTemporaryDir installedBad;
        QTemporaryDir skippedBad;
        QVERIFY(installedBad.isValid() && skippedBad.isValid());
        const auto prepareClient = [&](const QTemporaryDir& client) {
            const auto server = localManifest.value("server").toObject();
            if (!ManagedPack::writeLocalState(client.path(), localManifest, server))
                return false;
            const auto local = ManagedPack::readLocalState(client.path());
            auto state = original.state;
            state.insert("installed", QJsonObject{ { "revision", 1 }, { "generation", 1 }, { "files", local.value("files") },
                                                  { "seededServer", server } });
            state.insert("maxRamOverrideMiB", 4096);
            return write(client.filePath("subscription.json"), json(state)) &&
                   write(client.filePath("minecraft/" + config), workingConfig) &&
                   write(client.filePath("minecraft/saves/personal/level.dat"), "personal world");
        };
        QVERIFY(prepareClient(installedBad));
        QVERIFY(prepareClient(skippedBad));

        const QByteArray brokenConfig = "bad release settings";
        QVERIFY(write(admin.filePath("draft/" + config), brokenConfig));
        auto bad = localManifest;
        auto entry = bad.value("files").toArray().first().toObject();
        entry.insert("size", brokenConfig.size());
        entry.insert("sha256", sha(brokenConfig));
        bad.insert("files", QJsonArray{ entry });
        PackPublisher::Request request;
        request.repository = repository;
        request.packId = packId;
        request.gameRoot = admin.filePath("draft");
        request.manifest = bad;
        network.subscriber = false;
        network.scenario = GitHub::RejectedDigest;
        const auto failed = PackPublisher::publishRevision(network, request, "github_pat_fixture", keys, 1, digest);
        QCOMPARE(failed.revision, 0);
        QCOMPARE(PackPublisher::workingRevision(admin.path()), 1);
        network.scenario = GitHub::Retry;
        const auto broken = PackPublisher::publishRevision(network, request, "github_pat_fixture", keys, 1, digest);
        QVERIFY2(broken.error.isEmpty(), qPrintable(broken.error));
        QCOMPARE(broken.revision, 2);
        QVERIFY(write(admin.filePath("publisher.json"), binding(2, broken.payloadSha256)));
        QCOMPARE(PackPublisher::workingRevision(admin.path()), 1);
        network.previousAsset = network.latestAsset;
        network.subscriber = true;
        auto update = PackSubscription::checkUpdateWithNetwork(network, installedBad.path(), original.readKey);
        QVERIFY2(update.error.isEmpty(), qPrintable(update.error));
        auto payload = admin.filePath("broken-files");
        auto bundle = ManagedPack::prepareBundle(update.snapshot, payload);
        QVERIFY(bundle.error.isEmpty());
        auto error = PackUpdate::install(installedBad.path(), installedBad.filePath("minecraft"), payload, bundle.manifest, update.state);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(read(installedBad.filePath("minecraft/" + config)), brokenConfig);

        request.backupSnapshot = retained.snapshot;
        network.previousAsset.clear();
        network.subscriber = false;
        const auto restored = PackPublisher::publishRevision(network, request, "github_pat_fixture", keys, 2, broken.payloadSha256);
        QVERIFY2(restored.error.isEmpty(), qPrintable(restored.error));
        QCOMPARE(restored.revision, 3);
        QCOMPARE(restored.invite, broken.invite);
        QCOMPARE(PackPublisher::workingRevision(admin.path()), 1);

        network.previousAsset = network.latestAsset;
        network.subscriber = true;
        for (const auto* client : { &installedBad, &skippedBad }) {
            update = PackSubscription::checkUpdateWithNetwork(network, client->path(), original.readKey);
            QVERIFY2(update.error.isEmpty(), qPrintable(update.error));
            payload = client->filePath("restored-files");
            bundle = ManagedPack::prepareBundle(update.snapshot, payload);
            QVERIFY2(bundle.error.isEmpty(), qPrintable(bundle.error));
            QCOMPARE(bundle.manifest.value("restoredFrom").toInteger(), 1);
            QCOMPARE(bundle.downloads.size(), 1);
            QCOMPARE(bundle.downloads.first().sha256, mod.sha256);
            QCOMPARE(bundle.downloads.first().url, mod.url);
            auto bundledOnly = bundle.manifest;
            bundledOnly.insert("files", localManifest.value("files"));
            error = PackUpdate::install(client->path(), client->filePath("minecraft"), payload, bundledOnly, update.state);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(read(client->filePath("minecraft/" + config)), workingConfig);
            QCOMPARE(read(client->filePath("minecraft/saves/personal/level.dat")), QByteArray("personal world"));
            const auto state = PackSubscription::readState(client->path());
            QCOMPARE(state.value("installed").toObject().value("revision").toInteger(), 3);
            QCOMPARE(state.value("maxRamOverrideMiB").toInteger(), 4096);
        }
        QVERIFY(network.validRequests);
    }
    void publish_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::newRow("retry upload and reconcile pointer timeout") << int(GitHub::Retry);
        QTest::newRow("reject asset digest before writing pointer") << int(GitHub::RejectedDigest);
        QTest::newRow("verify old asset and stop at a pointer conflict") << int(GitHub::PointerConflict);
    }

    void publish()
    {
        QFETCH(int, scenario);
        GitHub network;
        network.scenario = GitHub::Scenario(scenario);
        const auto fixture = QFINDTESTDATA("testdata/managed-pack-v1/manifest.json");
        QVERIFY(!fixture.isEmpty());
        const auto dir = QFileInfo(fixture).absoluteDir();
        auto manifest = QJsonDocument::fromJson(read(fixture)).object();
        QJsonArray bundledFiles;
        for (const auto& item : manifest.value("files").toArray()) {
            if (item.toObject().value("source").toObject().value("kind").toString() == "bundle")
                bundledFiles.append(item);
        }
        manifest.insert("files", bundledFiles);
        manifest.insert("changelog", "private test changelog");
        const auto invite = QJsonDocument::fromJson(QByteArray::fromBase64(read(dir.filePath("invite.txt")).trimmed().mid(4),
                                                                       QByteArray::Base64UrlEncoding)).object();
        const auto seed = QByteArray(32, '\x11');
        const auto readKey = field(invite, "readKey");
        const auto publicKey = field(invite, "publicKey");
        if (scenario == GitHub::PointerConflict) {
            network.current = read(dir.filePath("current.json"));
            network.previousAsset = read(dir.filePath("asset.clpk"));
        }
        PackPublisher::Request request{ "example-owner/managed-pack-fixture", invite.value("packId").toString(), 1, {},
                                        dir.filePath("files"), manifest };
        const auto result = PackPublisher::publishRevision(network, request, "github_pat_fixture", seed + readKey, 0, {},
                                                           scenario == GitHub::PointerConflict);
        QVERIFY(network.validRequests);
        if (scenario == GitHub::RejectedDigest) {
            QCOMPARE(network.writes, 0);
            QCOMPARE(result.revision, 0);
            QVERIFY(result.error.contains("SHA-256"));
            return;
        }
        QCOMPARE(network.writes, 1);
        QCOMPARE(network.pointerReads, 2);
        if (scenario == GitHub::PointerConflict) {
            QVERIFY(network.publicDownload);
            QCOMPARE(network.update.value("sha").toString(), QString(40, 'a'));
            QCOMPARE(result.revision, 0);
            QVERIFY(result.error.contains("changed"));
            return;
        }
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QCOMPARE(result.revision, 1);
        QCOMPARE(network.uploads, 2);
        QVERIFY(!network.update.contains("sha"));
        QVERIFY(result.invite.startsWith("CL1."));
        QCOMPARE(QJsonDocument::fromJson(QByteArray::fromBase64(result.invite.mid(4).toLatin1(), QByteArray::Base64UrlEncoding)).object(), invite);

        const auto record = QJsonDocument::fromJson(network.current).object();
        const auto payload = field(record, "payload");
        QVERIFY(PackReleaseCrypto::verifyRecord(payload, field(record, "signature"), publicKey));
        QVERIFY(!payload.contains("private test changelog"));
        const auto signedFields = QJsonDocument::fromJson(payload).object();
        QCOMPARE(signedFields.value("assetId").toInteger(), 3);
        QCOMPARE(signedFields.value("assetSize").toInteger(), network.latestAsset.size());

        QTemporaryDir staging;
        QVERIFY(staging.isValid());
        QFile encrypted(staging.filePath("uploaded.clpk"));
        QVERIFY(encrypted.open(QIODevice::WriteOnly));
        QCOMPARE(encrypted.write(network.latestAsset), network.latestAsset.size());
        encrypted.close();
        const auto snapshot = staging.filePath("decrypted.clpack");
        QVERIFY(PackReleaseCrypto::decryptAsset(encrypted.fileName(), snapshot, readKey, { request.packId, 1, 1 }));
        const auto bundle = ManagedPack::prepareBundle(snapshot, staging.filePath("files"));
        QVERIFY2(bundle.error.isEmpty(), qPrintable(bundle.error));
        QCOMPARE(bundle.manifest.value("changelog").toString(), QStringLiteral("private test changelog"));
    }
};

QTEST_GUILESS_MAIN(PackPublisherTest)
#include "PackPublisher_test.moc"
