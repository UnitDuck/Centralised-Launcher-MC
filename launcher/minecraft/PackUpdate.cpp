// SPDX-License-Identifier: GPL-3.0-only

#include "PackUpdate.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QSaveFile>
#include <QSet>
#include <QStorageInfo>
#include <optional>
#include <limits>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <signal.h>
#endif

#include "ManagedPackBundle.h"
#include "PackSubscription.h"
#include "ui/pages/instance/ServersPage.h"

namespace PackUpdate {
namespace {
constexpr auto Journal = "journal.json";
constexpr auto WorkDir = ".pack-update";
constexpr auto ProcessMarker = ".pack-game-process";
constexpr qint64 MaxJournal = 2 * 1024 * 1024;

bool safePath(const QDir& root, const QString& relative)
{
    QFileInfo info(root.absolutePath());
    if (!info.isDir() || info.isSymLink() || info.isJunction())
        return false;
    auto path = root.absolutePath();
    const auto parts = relative.split('/');
    for (qsizetype index = 0; index < parts.size(); ++index) {
        path += '/' + parts.at(index);
        info.setFile(path);
        if (info.isSymLink() || info.isJunction() || (index + 1 < parts.size() && info.exists() && !info.isDir()))
            return false;
    }
    return true;
}

std::optional<QString> fileHash(const QString& path)
{
    const QFileInfo info(path);
    if (!info.exists())
        return QString{};
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!info.isFile() || !file.open(QIODevice::ReadOnly) || !hash.addData(&file))
        return {};
    return QString::fromLatin1(hash.result().toHex());
}

bool writeJson(const QString& path, const QJsonObject& object)
{
    QSaveFile file(path);
    const auto bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

bool copyAtomic(const QString& source, const QString& target, const QString& expected)
{
    QFile input(source);
    QSaveFile output(target);
    if (!input.open(QIODevice::ReadOnly) || !QDir().mkpath(QFileInfo(target).absolutePath()) || !output.open(QIODevice::WriteOnly))
        return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!input.atEnd()) {
        const auto bytes = input.read(64 * 1024);
        if (bytes.isEmpty() || output.write(bytes) != bytes.size())
            return false;
        hash.addData(bytes);
    }
    return QString::fromLatin1(hash.result().toHex()) == expected && output.commit();
}

QJsonObject readJson(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const auto bytes = file.read(MaxJournal + 1);
    return bytes.size() <= MaxJournal ? ManagedPack::parseProtocolObject(bytes) : QJsonObject{};
}

bool allowedTarget(const QString& path, const QString& gameDir, qint64 revision)
{
    if (path.startsWith(gameDir + '/'))
        return path == gameDir + "/servers.dat" || ManagedPack::validPath(path.mid(gameDir.size() + 1));
    const auto configBackup = QStringLiteral("config-backups/before-revision-%1/").arg(revision);
    const auto packBackup = QStringLiteral("pack-backups/before-revision-%1/").arg(revision);
    if (path.startsWith(configBackup)) {
        const auto original = path.mid(configBackup.size());
        return original.startsWith("config/") && ManagedPack::validPath(original);
    }
    if (path.startsWith(packBackup)) {
        const auto name = path.mid(packBackup.size());
        if (name.startsWith("rollback-config/config/"))
            return ManagedPack::validPath(name.mid(16));
        return name == "local-pack.json" || name == "mmc-pack.json" || name == "snapshot.json" || ManagedPack::validPath(name);
    }
    return path == "local-pack.json" || path == "mmc-pack.json" || path == "subscription.json";
}

bool validHash(const QString& hash)
{
    return hash.isEmpty() || (hash.size() == 64 && QString::fromLatin1(QByteArray::fromHex(hash.toLatin1()).toHex()) == hash);
}

bool addOperation(const QDir& root, const QDir& work, QJsonArray& operations, const QString& path,
                  const QString& source, const QString& before, const QString& after)
{
    if (before == after)
        return true;
    if (!safePath(root, path) || (!after.isEmpty() && !copyAtomic(source, work.filePath(QString::number(operations.size())), after)))
        return false;
    operations.append(QJsonObject{ { "path", path }, { "before", before }, { "after", after } });
    return true;
}

QJsonObject installedState(const QJsonObject& local)
{
    QJsonObject installed;
    for (const auto* field : { "revision", "generation", "files", "seededServer" })
        installed.insert(QLatin1StringView(field), local.value(QLatin1StringView(field)));
    return installed;
}

QString apply(const QDir& root, const QDir& work, const QString& gameDir)
{
    const auto journal = readJson(work.filePath(Journal));
    const auto revision = journal.value("revision").toInteger();
    const auto operations = journal.value("operations").toArray();
    if (journal.value("v").toInteger() != 1 || revision < 1 || journal.value("gameDir").toString() != gameDir ||
        operations.size() < 2 || operations.size() > 4 * ManagedPack::MaxFiles + 4 ||
        operations.last().toObject().value("path").toString() != "subscription.json")
        return QObject::tr("The interrupted pack update has an invalid journal.");
    QSet<QString> paths;
    for (qsizetype index = 0; index < operations.size(); ++index) {
        const auto op = operations.at(index).toObject();
        const auto path = op.value("path").toString();
        const auto before = op.value("before").toString();
        const auto after = op.value("after").toString();
        if (!allowedTarget(path, gameDir, revision) || paths.contains(path.toLower()) ||
            !op.value("before").isString() || !op.value("after").isString() || !validHash(before) || !validHash(after) ||
            (path == "subscription.json" && (index + 1 != operations.size() || after.isEmpty())) || !safePath(root, path))
            return QObject::tr("The interrupted pack update contains an unsafe file operation.");
        paths.insert(path.toLower());
        const auto actual = fileHash(root.filePath(path));
        if (!actual || (*actual != before && *actual != after))
            return QObject::tr("A file changed while a pack update was pending. Restore it before retrying.\n%1").arg(path);
        if (!after.isEmpty() && *actual != after) {
            const auto staged = QString::number(index);
            if (!safePath(work, staged) || fileHash(work.filePath(staged)) != std::optional<QString>(after))
                return QObject::tr("A staged pack file is missing or damaged.");
        }
    }
    // Keep the staged bytes until every operation has committed so an interrupted update can be replayed.
    for (qsizetype index = 0; index < operations.size(); ++index) {
        const auto op = operations.at(index).toObject();
        const auto path = op.value("path").toString();
        const auto target = root.filePath(path);
        const auto after = op.value("after").toString();
        if (!safePath(root, path))
            return QObject::tr("A managed path became unsafe during the pack update.");
        const auto actual = fileHash(target);
        if (!actual || (*actual != after && *actual != op.value("before").toString()))
            return QObject::tr("A managed file changed during the pack update.");
        if (*actual == after)
            continue;
        if (after.isEmpty() ? !QFile::remove(target) : !copyAtomic(work.filePath(QString::number(index)), target, after))
            return QObject::tr("Could not finish the staged pack update. Free disk space or close programs using the instance, then retry.");
    }
    if (!QFile::remove(work.filePath(Journal)))
        return QObject::tr("Could not finalize the pack update journal.");
    QDir(work).removeRecursively();
    return {};
}

QString gameDirectory(const QDir& root, const QString& gameRoot)
{
    const auto relative = root.relativeFilePath(QDir(gameRoot).absolutePath());
    return relative == "minecraft" || relative == ".minecraft" ? relative : QString{};
}

bool updateComponents(const QDir& root, const QDir& work, const QJsonObject& manifest)
{
    auto profile = QJsonDocument::fromJson([&] {
        QFile file(root.filePath("mmc-pack.json"));
        return file.open(QIODevice::ReadOnly) ? file.read(MaxJournal + 1) : QByteArray{};
    }()).object();
    if (profile.value("formatVersion").toInt() != 1 || !profile.value("components").isArray())
        return false;
    QJsonArray components;
    int changed = 0;
    for (const auto& value : profile.value("components").toArray()) {
        const auto component = value.toObject();
        const auto uid = component.value("uid").toString();
        if (uid == "net.minecraft" || uid == "net.fabricmc.fabric-loader") {
            const auto patch = QStringLiteral("patches/%1.json").arg(uid);
            if (!safePath(root, patch) || QFileInfo::exists(root.filePath(patch)))
                return false;
            const bool minecraft = uid == "net.minecraft";
            components.append(QJsonObject{ { "uid", uid }, { "version", manifest.value(minecraft ? "minecraft" : "fabricLoader") },
                                           { "important", minecraft } });
            ++changed;
        } else if (!component.value("dependencyOnly").toBool()) {
            components.append(component);
        }
    }
    profile.insert("components", components);
    return changed == 2 && writeJson(work.filePath("profile"), profile);
}
}

bool rememberGameProcess(const QString& instanceRoot, qint64 pid)
{
    const QDir root(instanceRoot);
    if (!safePath(root, ProcessMarker))
        return false;
    QSaveFile file(root.filePath(ProcessMarker));
    const auto bytes = QByteArray::number(pid);
    return pid > 0 && file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

void forgetGameProcess(const QString& instanceRoot)
{
    QFile::remove(QDir(instanceRoot).filePath(ProcessMarker));
}

bool gameProcessMayBeRunning(const QString& instanceRoot)
{
    const QDir root(instanceRoot);
    if (!safePath(root, ProcessMarker))
        return true;
    QFile file(root.filePath(ProcessMarker));
    if (!file.exists())
        return false;
    if (!file.open(QIODevice::ReadOnly))
        return true;
    const auto pid = file.read(24).toLongLong();
    if (pid <= 0 || pid > std::numeric_limits<int>::max())
        return true;
#ifdef Q_OS_WIN
    const auto process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process)
        return GetLastError() != ERROR_INVALID_PARAMETER;
    const bool running = WaitForSingleObject(process, 0) != WAIT_OBJECT_0;
    CloseHandle(process);
    return running;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH;
#endif
}

QString recover(const QString& instanceRoot, const QString& gameRoot)
{
    const QDir root(instanceRoot);
    if (!safePath(root, WorkDir))
        return QObject::tr("The pack update staging path is unsafe.");
    const QDir work(root.filePath(WorkDir));
    const auto gameDir = gameDirectory(root, gameRoot);
    if (gameDir.isEmpty() || !safePath(root, gameDir))
        return QObject::tr("The Minecraft folder is unsafe for a managed update.");
    if (!work.exists())
        return QFileInfo::exists(work.absolutePath()) ? QObject::tr("The pack update staging path is occupied.") : QString{};
    if (!safePath(work, Journal))
        return QObject::tr("The pack update journal path is unsafe.");
    if (QFileInfo::exists(work.filePath(Journal)))
        return apply(root, work, gameDir);
    return QDir(work).removeRecursively() ? QString{} : QObject::tr("Could not clean incomplete pack staging.");
}

QJsonObject installedInventory(const QString& instanceRoot)
{
    const QDir root(instanceRoot);
    if (!safePath(root, "local-pack.json"))
        return {};
    const auto local = ManagedPack::readLocalState(instanceRoot);
    const auto subscription = PackSubscription::readState(instanceRoot);
    const auto installed = subscription.value("installed").toObject();
    if (local.isEmpty() || subscription.value("v").toInteger() != 1 || local.value("packId") != subscription.value("packId") ||
        installed.value("revision").toInteger() < 1 || installed != installedState(local))
        return {};
    return local;
}

bool installedUsable(const QString& instanceRoot, const QString& gameRoot)
{
    const QDir root(instanceRoot);
    const QDir game(gameRoot);
    if (gameDirectory(root, gameRoot).isEmpty() || !safePath(root, WorkDir) ||
        !safePath(root, QStringLiteral("%1/%2").arg(WorkDir, Journal)) ||
        QFileInfo::exists(root.filePath(QStringLiteral("%1/%2").arg(WorkDir, Journal))) ||
        !safePath(root, "mmc-pack.json") || !QFileInfo(root.filePath("mmc-pack.json")).isFile())
        return false;
    const auto local = installedInventory(instanceRoot);
    if (local.isEmpty())
        return false;
    for (const auto& value : local.value("files").toArray()) {
        const auto file = value.toObject();
        const auto path = file.value("path").toString();
        const auto hash = file.value("sha256").toString();
        if (!ManagedPack::validPath(path) || !safePath(game, path) ||
            (path.startsWith("mods/") && (hash.isEmpty() || fileHash(game.filePath(path)) != std::optional<QString>(hash))))
            return false;
    }
    return true;
}

bool hasPrevious(const QString& instanceRoot)
{
    const auto revision = PackSubscription::readState(instanceRoot).value("installed").toObject().value("revision").toInteger();
    const QDir root(instanceRoot);
    const auto path = QStringLiteral("pack-backups/before-revision-%1/snapshot.json").arg(revision);
    return revision > 1 && safePath(root, path) && QFileInfo(root.filePath(path)).isFile();
}

QString unsubscribe(const QString& instanceRoot, const QString& gameRoot)
{
    if (const auto error = recover(instanceRoot, gameRoot); !error.isEmpty())
        return error;
    const QDir root(instanceRoot);
    if (!safePath(root, "subscription.json") || !QFile::remove(root.filePath("subscription.json")))
        return QObject::tr("Could not remove the local subscription.");
    return {};
}

QString restorePrevious(const QString& instanceRoot, const QString& gameRoot)
{
    if (const auto error = recover(instanceRoot, gameRoot); !error.isEmpty())
        return error;
    const QDir root(instanceRoot);
    const auto gameDir = gameDirectory(root, gameRoot);
    auto subscription = PackSubscription::readState(instanceRoot);
    const auto revision = subscription.value("installed").toObject().value("revision").toInteger();
    const auto packBackup = QStringLiteral("pack-backups/before-revision-%1/").arg(revision);
    const auto configBackup = QStringLiteral("config-backups/before-revision-%1/").arg(revision);
    if (!hasPrevious(instanceRoot))
        return QObject::tr("The previous managed snapshot is unavailable.");
    const auto snapshot = readJson(root.filePath(packBackup + "snapshot.json"));
    const auto from = snapshot.value("from").toInteger();
    const auto files = snapshot.value("files").toArray();
    if (snapshot.value("v").toInteger() != 1 || snapshot.value("to").toInteger() != revision || from < 1 ||
        from >= revision || files.size() < 1 || files.size() > 2 * ManagedPack::MaxFiles + 2 || !root.mkdir(WorkDir))
        return QObject::tr("Could not open the previous managed snapshot.");
    const QDir work(root.filePath(WorkDir));
    QJsonArray operations;
    QJsonObject previous;
    bool profileChanged = false;
    for (const auto& value : files) {
        const auto item = value.toObject();
        const auto path = item.value("path").toString();
        const auto saved = item.value("saved").toString();
        const auto before = item.value("before").toString();
        const auto after = item.value("after").toString();
        const bool metadata = path == "local-pack.json" || path == "mmc-pack.json";
        const auto relative = metadata ? path : path.mid(gameDir.size() + 1);
        if ((!metadata && (!path.startsWith(gameDir + '/') || !ManagedPack::validPath(relative))) ||
            (saved != packBackup + relative && (!relative.startsWith("config/") || saved != configBackup + relative)) ||
            !item.value("before").isString() || !item.value("after").isString() ||
            !validHash(before) || !validHash(after) || !safePath(root, path) || !safePath(root, saved))
            return QObject::tr("The previous snapshot contains an unsafe path.");
        if (path == "mmc-pack.json") {
            profileChanged = true;
            continue;
        }
        const auto current = fileHash(root.filePath(path));
        if (!current)
            return QObject::tr("Could not read a file before restoring.\n%1").arg(path);
        if (*current != after && *current != before) {
            if (!relative.startsWith("config/"))
                return QObject::tr("A file was edited after the update. Move or back it up before restoring.\n%1").arg(path);
            if (!current->isEmpty()) {
                const auto copy = packBackup + "rollback-config/" + relative;
                if (!safePath(root, copy))
                    return QObject::tr("The backup path for a local config is unsafe.");
                const auto existing = fileHash(root.filePath(copy));
                if (!existing || (*existing != *current &&
                    (!existing->isEmpty() || !addOperation(root, work, operations, copy, root.filePath(path), {}, *current))))
                    return QObject::tr("Could not preserve a config edited after the update.\n%1").arg(path);
            }
        }
        if (path == "local-pack.json") {
            if (fileHash(root.filePath(saved)) != std::optional<QString>(before))
                return QObject::tr("The previous pack inventory is damaged.");
            previous = readJson(root.filePath(saved));
            continue;
        }
        if (!addOperation(root, work, operations, path, root.filePath(saved), *current, before))
            return QObject::tr("Could not stage a file from the previous snapshot.\n%1").arg(path);
    }
    if (previous.value("revision").toInteger() != from || previous.value("packId") != subscription.value("packId"))
        return QObject::tr("The previous pack inventory is invalid.");
    if (profileChanged) {
        const auto current = fileHash(root.filePath("mmc-pack.json"));
        const auto staged = work.filePath("profile");
        if (!current || !updateComponents(root, work, previous))
            return QObject::tr("Could not prepare the previous Minecraft and Fabric versions.");
        const auto hash = fileHash(staged);
        if (!hash || !addOperation(root, work, operations, "mmc-pack.json", staged, *current, *hash))
            return QObject::tr("Could not stage the previous Minecraft and Fabric profile.");
    }
    // The Multiplayer list may have been edited since the update. Keep the current list and its tracked entry.
    previous.insert("seededServer", subscription.value("installed").toObject().value("seededServer"));
    subscription.insert("installed", installedState(previous));
    for (const auto& [path, object] : { std::pair{QStringLiteral("local-pack.json"), previous},
                                        std::pair{QStringLiteral("subscription.json"), subscription} }) {
        const auto current = fileHash(root.filePath(path));
        const auto staged = work.filePath(path);
        if (!current || !writeJson(staged, object))
            return QObject::tr("Could not stage the previous installed revision.");
        const auto hash = fileHash(staged);
        if (!hash || !addOperation(root, work, operations, path, staged, *current, *hash))
            return QObject::tr("Could not stage the previous installed revision.");
    }
    if (!writeJson(work.filePath(Journal), {{ "v", 1 }, { "revision", revision }, { "gameDir", gameDir }, { "operations", operations }}))
        return QObject::tr("Could not record the snapshot restore.");
    return apply(root, work, gameDir);
}

QString install(const QString& instanceRoot, const QString& gameRoot, const QString& payloadPath,
                const QJsonObject& manifest, QJsonObject subscription)
{
    const QDir root(instanceRoot);
    const auto gameDir = gameDirectory(root, gameRoot);
    const auto previous = ManagedPack::readLocalState(instanceRoot);
    const auto installed = subscription.value("installed").toObject();
    const auto verified = subscription.value("verified").toObject();
    const auto revision = verified.value("revision").toInteger();
    if (gameDir.isEmpty() || !safePath(root, gameDir) || !safePath(root, WorkDir) || !safePath(root, "local-pack.json") ||
        !safePath(root, "subscription.json") || !safePath(root, "mmc-pack.json") ||
        subscription != PackSubscription::readState(instanceRoot) || previous.isEmpty() ||
        previous.value("packId") != subscription.value("packId") || previous.value("revision") != installed.value("revision") ||
        previous.value("generation") != installed.value("generation") || previous.value("files") != installed.value("files") ||
        previous.value("seededServer") != installed.value("seededServer") ||
        revision <= previous.value("revision").toInteger() || manifest.value("revision") != verified.value("revision") ||
        manifest.value("generation") != verified.value("generation") || manifest.value("packId") != subscription.value("packId"))
        return QObject::tr("The staged release does not match this instance's verified subscription.");

    const QDir work(root.filePath(WorkDir));
    if (!root.mkdir(WorkDir))
        return QObject::tr("Could not create the pack update staging folder.");
    const auto backup = QStringLiteral("config-backups/before-revision-%1").arg(revision);
    const auto packBackup = QStringLiteral("pack-backups/before-revision-%1").arg(revision);
    QJsonArray operations;
    QJsonArray previousFiles;
    auto stage = [&](const QString& path, const QString& source, const QString& before, const QString& after) {
        return addOperation(root, work, operations, path, source, before, after);
    };
    auto savePrevious = [&](const QString& target, const QString& saved, const QString& before, const QString& after) {
        if (!before.isEmpty()) {
            if (!safePath(root, saved))
                return false;
            const auto existing = fileHash(root.filePath(saved));
            if (!existing || (*existing != before && (!existing->isEmpty() || !stage(saved, root.filePath(target), {}, before))))
                return false;
        }
        previousFiles.append(QJsonObject{ { "path", target }, { "saved", saved }, { "before", before }, { "after", after } });
        return true;
    };
    auto stageGenerated = [&](const QString& path, const QString& source) {
        const auto before = fileHash(root.filePath(path));
        const auto after = fileHash(source);
        return before && after && !after->isEmpty() &&
               ((path != "local-pack.json" && path != "mmc-pack.json") ||
                savePrevious(path, packBackup + '/' + path, *before, *after)) &&
               stage(path, source, *before, *after);
    };

    QMap<QString, QJsonObject> oldFiles;
    QMap<QString, QJsonObject> newFiles;
    for (const auto& value : installed.value("files").toArray()) {
        const auto file = value.toObject();
        const auto path = file.value("path").toString();
        if (!ManagedPack::validPath(path) || oldFiles.contains(path.toLower()) || file.value("sha256").toString().isEmpty() ||
            !validHash(file.value("sha256").toString()))
            return QObject::tr("The saved managed file inventory is invalid.");
        oldFiles.insert(path.toLower(), file);
    }
    for (const auto& value : manifest.value("files").toArray()) {
        const auto file = value.toObject();
        const auto path = file.value("path").toString();
        newFiles.insert(path.toLower(), file);
    }
    auto affected = QSet<QString>(oldFiles.keyBegin(), oldFiles.keyEnd());
    affected.unite(QSet<QString>(newFiles.keyBegin(), newFiles.keyEnd()));
    auto sorted = affected.values();
    sorted.sort();
    for (qsizetype index = 1; index < sorted.size(); ++index) {
        const auto& path = sorted.at(index);
        for (auto slash = path.lastIndexOf('/'); slash > 0; slash = path.lastIndexOf('/', slash - 1)) {
            if (affected.contains(path.left(slash)))
                return QObject::tr("A managed file changed to a directory or vice versa. Rename it in the pack before updating.");
        }
    }
    for (const auto& key : sorted) {
        const auto old = oldFiles.value(key);
        const auto next = newFiles.value(key);
        const auto path = old.value("path").toString(next.value("path").toString());
        const auto target = gameDir + '/' + path;
        if (!safePath(root, target) || (!next.isEmpty() && path != next.value("path").toString()))
            return QObject::tr("A managed path is unsafe or changed letter case.\n%1").arg(path);
        const auto actual = fileHash(root.filePath(target));
        if (!actual)
            return QObject::tr("Could not inspect a managed path.\n%1").arg(path);
        const auto desired = next.value("sha256").toString();
        if (*actual == desired)
            continue;
        const bool modified = !actual->isEmpty() && *actual != old.value("sha256").toString();
        if (modified && !path.startsWith("config/"))
            return QObject::tr("A local file occupies a managed path. Move it aside before updating.\n%1").arg(path);
        if (!savePrevious(target, (modified ? backup : packBackup) + '/' + path, *actual, desired))
            return QObject::tr("Could not preserve a managed file before updating.\n%1").arg(path);
        if (!stage(target, QDir(payloadPath).filePath(path), *actual, desired))
            return QObject::tr("Could not stage a verified managed file.\n%1").arg(path);
    }

    const auto server = manifest.value("server").toObject();
    auto seeded = installed.value("seededServer").toObject();
    const auto pair = [](const QJsonObject& entry) { return qMakePair(entry.value("name").toString(), entry.value("address").toString()); };
    const auto serverPath = gameDir + "/servers.dat";
    if (!safePath(root, serverPath))
        return QObject::tr("The Multiplayer list path is unsafe.");
    if (pair(server) != pair(seeded) && QFileInfo::exists(root.filePath(serverPath))) {
        const auto staged = work.filePath("servers.dat");
        bool updated = false;
        if (!QFile::copy(root.filePath(serverPath), staged) || !ServersPage::updateSeededServer(staged, pair(seeded), pair(server), updated))
            return QObject::tr("Could not prepare the updated Multiplayer entry.");
        if (updated) {
            if (!stageGenerated(serverPath, staged))
                return QObject::tr("Could not stage the updated Multiplayer entry.");
            seeded = server;
        }
    }
    if (previous.value("minecraft") != manifest.value("minecraft") || previous.value("fabricLoader") != manifest.value("fabricLoader")) {
        if (!updateComponents(root, work, manifest) || !stageGenerated("mmc-pack.json", work.filePath("profile")))
            return QObject::tr("Could not stage the new Minecraft and Fabric versions. Check for local component patches.");
    }
    if (!ManagedPack::writeLocalState(work.absolutePath(), manifest, seeded) ||
        !stageGenerated("local-pack.json", work.filePath("local-pack.json")))
        return QObject::tr("Could not stage the new managed inventory.");
    const auto local = ManagedPack::readLocalState(work.absolutePath());
    subscription.insert("installed", installedState(local));
    const auto snapshot = packBackup + "/snapshot.json";
    if (!safePath(root, snapshot) ||
        !writeJson(work.filePath("snapshot"), { { "v", 1 }, { "from", installed.value("revision") }, { "to", revision }, { "files", previousFiles } }) ||
        !stageGenerated(snapshot, work.filePath("snapshot")))
        return QObject::tr("Could not record the previous managed snapshot.");
    if (!writeJson(work.filePath("subscription.json"), subscription) ||
        !stageGenerated("subscription.json", work.filePath("subscription.json")))
        return QObject::tr("Could not stage the installed subscription revision.");
    qint64 stagedBytes = 0;
    for (qsizetype index = 0; index < operations.size(); ++index)
        stagedBytes += QFileInfo(work.filePath(QString::number(index))).size();
    const QStorageInfo storage(root.absolutePath());
    if (storage.isReady() && storage.bytesAvailable() >= 0 && storage.bytesAvailable() < stagedBytes)
        return QObject::tr("There is not enough disk space to apply the staged pack update.");
    if (!writeJson(work.filePath(Journal), { { "v", 1 }, { "revision", revision }, { "gameDir", gameDir }, { "operations", operations } }))
        return QObject::tr("Could not record the pack update transaction.");
    return apply(root, work, gameDir);
}
}
