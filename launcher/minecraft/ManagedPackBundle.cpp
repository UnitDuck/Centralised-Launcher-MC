// SPDX-License-Identifier: GPL-3.0-only

#include "ManagedPackBundle.h"

#include <archive.h>
#include <archive_entry.h>
#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStringDecoder>
#include <QTemporaryDir>
#include <array>
#include <memory>

#include "BaseInstance.h"
#include "BuildConfig.h"
#include "HardwareInfo.h"
#include "archive/ArchiveWriter.h"

namespace ManagedPack {
bool isVisualPackPath(const QString& path)
{
    static const QRegularExpression pattern(R"(\A(?:resourcepacks|shaderpacks|texturepacks)/[^/]+\z)");
    return path.endsWith(".zip", Qt::CaseInsensitive) && pattern.match(path).hasMatch();
}

bool validPath(const QString& path)
{
    static const QRegularExpression segmentPattern(R"(\A[A-Za-z0-9_.+ -]{1,120}\z)");
    static const QRegularExpression archiveSegmentPattern(R"(\A[A-Za-z0-9_.+ ()\[\]!,&'-]{1,120}\z)");
    static const QRegularExpression reserved(R"(^(CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9])(?:\.|$))", QRegularExpression::CaseInsensitiveOption);
    const auto parts = path.split('/');
    if (path.size() > 240 || parts.size() < 2)
        return false;
    const bool config = parts.first() == "config";
    const bool mod = parts.first() == "mods" && parts.size() == 2 && path.endsWith(".jar", Qt::CaseInsensitive);
    if (!config && !mod && !isVisualPackPath(path))
        return false;
    const auto& allowedSegment = config ? segmentPattern : archiveSegmentPattern;
    for (const auto& part : parts) {
        if (!allowedSegment.match(part).hasMatch() || part.startsWith(' ') || part.endsWith(' ') || part.endsWith('.') ||
            reserved.match(part).hasMatch())
            return false;
    }
    return true;
}

bool validServer(const QString& address)
{
    static const QRegularExpression addressPattern(R"(\A(\[[a-fA-F0-9:.]+\]|[a-zA-Z0-9.-]+)(?::([0-9]{1,5}))?\z)");
    static const QRegularExpression dnsLabel(R"(^[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$)");
    const auto match = addressPattern.match(address);
    if (!match.hasMatch())
        return false;
    const auto port = match.captured(2);
    if (!port.isEmpty() && (port.toInt() < 1 || port.toInt() > 65535))
        return false;
    auto host = match.captured(1);
    if (host.startsWith('['))
        return QHostAddress(host.mid(1, host.size() - 2)).protocol() == QAbstractSocket::IPv6Protocol;
    if (host.endsWith('.'))
        host.chop(1);
    if (host.size() > 253)
        return false;
    for (const auto& label : host.split('.')) {
        if (!dnsLabel.match(label).hasMatch())
            return false;
    }
    return true;
}

static bool safeDownloadUrl(const QUrl& url)
{
    return url.isValid() && url.scheme() == "https" && url.userInfo().isEmpty() &&
           !url.hasQuery() && !url.hasFragment() && url.port(443) == 443;
}

bool supportedDownload(const QUrl& url, const QString& path)
{
    if (!safeDownloadUrl(url))
        return false;
    if (url.host() == "cdn.modrinth.com")
        return url.path().startsWith("/data/");
    static const QRegularExpression curseForgePath(R"(\A/files/[0-9]+/[0-9]+/[^/]+\z)");
    return validPath(path) && !path.startsWith("config/") && url.host() == BuildConfig.FLAME_DOWNLOAD_HOST &&
           curseForgePath.match(url.path(QUrl::FullyDecoded)).hasMatch() && url.fileName() == path.section('/', -1);
}

bool supportedDownloadRedirect(const QUrl& source, const QUrl& target, const QString& path)
{
    return source.host() == BuildConfig.FLAME_DOWNLOAD_HOST && supportedDownload(source, path) &&
           target.host() == "mediafilez.forgecdn.net" && safeDownloadUrl(target) &&
           target.path(QUrl::FullyDecoded) == source.path(QUrl::FullyDecoded);
}

namespace {
constexpr qint64 MaxManifestSize = 1024 * 1024;
constexpr qint64 MaxJsonInteger = 9007199254740991;

bool strictJsonTokens(const QByteArray& data)
{
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString source = decoder(data);
    if (decoder.hasError() || data.startsWith("\xef\xbb\xbf"))
        return false;

    // Qt checks the grammar. Inspect keys before its JSON object collapses duplicate members.
    QList<QSet<QString>> keys;
    for (qsizetype pos = 0; pos < source.size(); ++pos) {
        const auto first = source.at(pos);
        if (first == '{' || first == '[') {
            keys.append(QSet<QString>());
        } else if (first == '}' || first == ']') {
            keys.removeLast();
        } else if (first == '"') {
            const auto start = pos++;
            while (source.at(pos) != '"') {
                if (source.at(pos) == '\\') {
                    if (source.at(++pos) == 'u') {
                        const auto unit = QStringView(source).mid(pos + 1, 4).toUShort(nullptr, 16);
                        pos += 4;
                        if (QChar::isHighSurrogate(unit)) {
                            const auto next = QStringView(source).mid(pos + 1, 6);
                            if (!next.startsWith(u"\\u") || !QChar::isLowSurrogate(next.mid(2).toUShort(nullptr, 16)))
                                return false;
                            pos += 6;
                        } else if (QChar::isLowSurrogate(unit)) {
                            return false;
                        }
                    }
                }
                ++pos;
            }
            auto end = pos + 1;
            while (end < source.size() && source.at(end).isSpace())
                ++end;
            if (end < source.size() && source.at(end) == ':') {
                const auto token = QStringView(source).mid(start, pos - start + 1);
                const auto string = QJsonDocument::fromJson("[" + token.toUtf8() + "]").array().at(0).toString();
                if (keys.last().contains(string))
                    return false;
                keys.last().insert(string);
            }
        } else if (first == '-' || first.isDigit()) {
            const auto start = pos;
            while (pos + 1 < source.size() && source.at(pos + 1).isDigit())
                ++pos;
            if (pos + 1 < source.size() && QStringView(u".eE").contains(source.at(pos + 1)))
                return false;
            bool ok = false;
            const auto integer = QStringView(source).mid(start, pos - start + 1).toLongLong(&ok);
            if (!ok || first == '-' || integer > MaxJsonInteger)
                return false;
        }
    }
    return true;
}

bool fields(const QJsonObject& object, const QStringList& required, const QStringList& optional = {})
{
    for (const auto& key : required) {
        if (!object.contains(key))
            return false;
    }
    for (auto item = object.constBegin(); item != object.constEnd(); ++item) {
        if (!required.contains(item.key()) && !optional.contains(item.key()))
            return false;
    }
    return true;
}

bool text(const QJsonValue& value, qsizetype min, qsizetype max)
{
    const auto size = value.toString().toUcs4().size();
    return value.isString() && size >= min && size <= max;
}

bool validManifest(const QJsonObject& manifest)
{
    static const QRegularExpression packId(R"(\A[0-9a-f]{32}\z)");
    static const QRegularExpression version(R"(\A[A-Za-z0-9][A-Za-z0-9._+\-]{0,63}\z)");
    const auto revision = manifest.value("revision").toInteger();
    const auto server = manifest.value("server").toObject();
    const auto mode = server.value("loginMode").toString();
    const auto restored = manifest.value("restoredFrom").toInteger();
    return fields(manifest, { "v", "packId", "generation", "revision", "name", "changelog", "minecraft", "fabricLoader", "maxRamMiB", "server", "files" },
                  { "restoredFrom" }) &&
           manifest.value("v").toInteger() == 1 && packId.match(manifest.value("packId").toString()).hasMatch() &&
           manifest.value("generation").toInteger() > 0 && revision > 0 && (!manifest.contains("restoredFrom") || (restored > 0 && restored < revision)) &&
           text(manifest.value("name"), 1, 120) && text(manifest.value("changelog"), 0, 4096) &&
           version.match(manifest.value("minecraft").toString()).hasMatch() && version.match(manifest.value("fabricLoader").toString()).hasMatch() &&
           manifest.value("maxRamMiB").toInteger() > 0 && fields(server, { "name", "address", "loginMode" }) &&
           text(server.value("name"), 1, 120) && validServer(server.value("address").toString()) &&
           (mode == "username" || mode == "microsoft" || mode == "elyby") && manifest.value("files").isArray();
}

using Archive = std::unique_ptr<archive, decltype(&archive_read_free)>;

bool copyEntry(archive* zip, QIODevice& target, qint64 size, QCryptographicHash* hash = nullptr)
{
    std::array<char, 64 * 1024> block;
    qint64 written = 0;
    for (;;) {
        const auto count = archive_read_data(zip, block.data(), block.size());
        if (count <= 0)
            return count == 0 && written == size;
        if (count > size - written || target.write(block.data(), count) != count)
            return false;
        if (hash)
            hash->addData(QByteArrayView(block.data(), count));
        written += count;
    }
}
}  // namespace

QJsonObject parseProtocolObject(const QByteArray& bytes)
{
    const auto document = QJsonDocument::fromJson(bytes);
    return document.isObject() && strictJsonTokens(bytes) ? document.object() : QJsonObject{};
}

bool writeLocalState(const QString& instanceRoot, const QJsonObject& manifest, const QJsonObject& seededServer)
{
    QJsonArray inventory;
    for (const auto& value : manifest.value("files").toArray()) {
        auto file = value.toObject();
        file.remove("source");
        inventory.append(file);
    }
    QJsonObject state;
    for (const auto& field : {"v", "packId", "generation", "revision", "minecraft", "fabricLoader", "maxRamMiB", "server"})
        state.insert(field, manifest.value(field));
    state.insert("files", inventory);
    state.insert("seededServer", seededServer);
    const auto bytes = QJsonDocument(state).toJson(QJsonDocument::Compact);
    QSaveFile target(QDir(instanceRoot).filePath("local-pack.json"));
    return target.open(QIODevice::WriteOnly) && target.write(bytes) == bytes.size() && target.commit();
}

QJsonObject readLocalState(const QString& instanceRoot)
{
    QFile file(QDir(instanceRoot).filePath("local-pack.json"));
    if (!file.open(QIODevice::ReadOnly) || file.size() > MaxManifestSize)
        return {};
    const auto data = QJsonDocument::fromJson(file.read(MaxManifestSize + 1)).object();
    return data.value("v").toInt() == 1 && data.value("files").isArray() ? data : QJsonObject{};
}

QStringList extraMods(const QString& gameRoot, const QJsonObject& state)
{
    QSet<QString> known;
    for (const auto& value : state.value("files").toArray())
        known.insert(value.toObject().value("path").toString().toLower());
    const QDir mods(QDir(gameRoot).filePath("mods"));
    QStringList extra;
    for (const auto& file : mods.entryList(QDir::Files | QDir::Hidden | QDir::System)) {
        if (file.endsWith(".jar", Qt::CaseInsensitive) && !known.contains(("mods/" + file).toLower()))
            extra.append(file);
    }
    return extra;
}

QPair<int, int> effectiveRam(BaseInstance* instance)
{
    auto* settings = instance->settings();
    const int maximum = settings->get("MaxMemAlloc").toInt();
    const int minimum = settings->get("MinMemAlloc").toInt();
    if (settings->get("OverrideMemory").toBool())
        return {qMin(minimum, maximum), qMax(minimum, maximum)};
    const auto recommended = readLocalState(instance->instanceRoot()).value("maxRamMiB").toInteger();
    if (recommended <= 0)
        return {qMin(minimum, maximum), qMax(minimum, maximum)};
    const auto total = HardwareInfo::totalRamMiB();
    const auto limit = total ? qMin<quint64>(total / 2, 32768) : static_cast<quint64>(qMax(1, maximum));
    const int cap = static_cast<int>(qBound<qint64>(128, recommended, qMax<qint64>(128, static_cast<qint64>(limit))));
    return {qBound(128, minimum, cap), cap};
}

bool holdExtraMods(const QString& instanceRoot, const QString& gameRoot, const QStringList& mods)
{
    const QDir source(QDir(gameRoot).filePath("mods"));
    const QFileInfo sourceInfo(source.absolutePath());
    if (sourceInfo.isSymLink() || sourceInfo.isJunction())
        return false;
    QTemporaryDir holding(QDir(instanceRoot).filePath("held-mods-XXXXXX"));
    if (!holding.isValid())
        return false;
    holding.setAutoRemove(false);
    QStringList moved;
    for (const auto& mod : mods) {
        if (QFile::rename(source.filePath(mod), holding.filePath(mod))) {
            moved.append(mod);
            continue;
        }
        for (const auto& name : moved)
            QFile::rename(holding.filePath(name), source.filePath(name));
        QDir().rmdir(holding.path());
        return false;
    }
    return true;
}

QString prepareUpdatedCopy(const QString& sourceRoot, const QString& stagingRoot, const QString& payloadPath, const QJsonObject& manifest)
{
    const auto previous = readLocalState(sourceRoot);
    if (previous.isEmpty() || previous.value("packId") != manifest.value("packId") ||
        previous.value("revision").toInteger() >= manifest.value("revision").toInteger() ||
        previous.value("generation").toInteger() > manifest.value("generation").toInteger())
        return QObject::tr("Select a newer local bundle for this pack.");
    if (previous.value("minecraft") != manifest.value("minecraft") || previous.value("fabricLoader") != manifest.value("fabricLoader"))
        return QObject::tr("This local update requires the same Minecraft and Fabric Loader versions. Import a new instance for a version change.");

    const QDir source(sourceRoot);
    const QDir staging(stagingRoot);
    QDirIterator entries(sourceRoot, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (entries.hasNext()) {
        const auto item = entries.nextFileInfo();
        const auto relative = source.relativeFilePath(item.absoluteFilePath());
        if (relative == "subscription.json")
            continue;
        const auto destination = staging.filePath(relative);
        if (item.isSymLink() || item.isJunction() ||
            (!item.isDir() && !item.isFile()) || QFileInfo::exists(destination))
            return QObject::tr("The instance contains a link, unsupported file, or conflicting path. The original instance was kept.");
        if (item.isDir() ? !QDir().mkpath(destination) :
                           (!QDir().mkpath(QFileInfo(destination).absolutePath()) || !QFile::copy(item.absoluteFilePath(), destination)))
            return QObject::tr("Could not copy the instance. The original instance was kept.");
    }

    const QDir game(staging.filePath("minecraft"));
    const QDir payload(payloadPath);
    const QDir backups(staging.filePath(QString("config-backups/revision-%1").arg(previous.value("revision").toInteger())));
    QMap<QString, QJsonObject> oldFiles;
    QMap<QString, QJsonObject> newFiles;
    for (const auto& value : previous.value("files").toArray()) {
        const auto file = value.toObject();
        const auto path = file.value("path").toString();
        if (!validPath(path) || oldFiles.contains(path.toLower()))
            return QObject::tr("The installed managed inventory is invalid.");
        oldFiles.insert(path.toLower(), file);
    }
    for (const auto& value : manifest.value("files").toArray()) {
        const auto file = value.toObject();
        newFiles.insert(file.value("path").toString().toLower(), file);
    }
    auto affected = QSet<QString>(oldFiles.keyBegin(), oldFiles.keyEnd());
    affected.unite(QSet<QString>(newFiles.keyBegin(), newFiles.keyEnd()));
    for (const auto& key : affected) {
        const auto old = oldFiles.value(key);
        const auto next = newFiles.value(key);
        const auto newPath = next.value("path").toString();
        const auto oldPath = old.value("path").toString(newPath);
        const auto currentPath = game.filePath(oldPath);
        if (!QFileInfo::exists(currentPath))
            continue;
        QFile current(currentPath);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!QFileInfo(currentPath).isFile() || !current.open(QIODevice::ReadOnly) || !hash.addData(&current))
            return QObject::tr("Could not check an existing managed path.");
        current.close();
        const auto sha = QString::fromLatin1(hash.result().toHex());
        if (newPath == oldPath && sha == next.value("sha256").toString()) {
            newFiles.remove(key);
            continue;
        }
        const bool modified = sha != old.value("sha256").toString();
        if (modified && oldPath.startsWith("config/")) {
            const auto backup = backups.filePath(oldPath);
            if (!QDir().mkpath(QFileInfo(backup).absolutePath()) || !QFile::copy(currentPath, backup))
                return QObject::tr("Could not preserve a local config before replacing or removing it.");
        } else if (modified && !oldPath.startsWith("config/")) {
            return QObject::tr("A local file occupies a managed path. Move it aside before updating.\n%1").arg(oldPath);
        }
        if (!QFile::remove(currentPath))
            return QObject::tr("Could not replace or remove a managed file in the copy.");
    }
    for (const auto& entry : newFiles) {
        const auto path = entry.value("path").toString();
        const auto target = game.filePath(path);
        if (!QDir().mkpath(QFileInfo(target).absolutePath()) || !QFile::copy(payload.filePath(path), target))
            return QObject::tr("Could not install a verified file into the copy.");
    }
    return {};
}

static QString writeSnapshot(const QString& gameRoot, const QJsonObject& manifest, const QString& destination, bool checkPinnedFiles)
{
    const auto json = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
    if (json.size() > MaxManifestSize || !validManifest(manifest))
        return QObject::tr("The pack settings do not form a valid v1 manifest.");

    const QFileInfo output(destination);
    QTemporaryDir staging(output.dir().filePath(".pack-snapshot-XXXXXX"));
    if (!staging.isValid() || output.exists() || output.isSymLink())
        return QObject::tr("Choose a new file in a writable directory.");

    const QDir root(gameRoot);
    const auto archivePath = staging.filePath("snapshot.zip");
    MMCZip::ArchiveWriter archive(archivePath);
    if (!archive.open() || !archive.addFile("manifest.json", json))
        return QObject::tr("Could not write the snapshot manifest.");

    const auto files = manifest.value("files").toArray();
    qint64 total = json.size();
    if (files.size() > MaxFiles)
        return QObject::tr("The snapshot exceeds the pack file count limit.");
    for (const auto& value : files) {
        const auto file = value.toObject();
        const auto path = file.value("path").toString();
        const auto size = file.value("size").toInteger(-1);
        if (!validPath(path) || size < 0 || size > MaxExpandedSize - total)
            return QObject::tr("The snapshot contains an invalid path or exceeds the size limit.");
        total += size;
        const bool bundled = file.value("source").toObject().value("kind") == "bundle";
        if (!bundled && !checkPinnedFiles)
            continue;
        auto absolute = root.absolutePath();
        const auto parts = path.split('/');
        for (const auto& part : parts) {
            absolute += '/' + part;
            const QFileInfo info(absolute);
            if (info.isSymLink() || info.isJunction())
                return QObject::tr("A selected file became a link. Refresh the preview and try again.");
        }
        const QFileInfo fileInfo(absolute);
        if (!fileInfo.isFile() || fileInfo.size() != size)
            return QObject::tr("A selected file changed or could not be read. Refresh the preview and try again.");
        if (bundled) {
            if (!archive.addFile(absolute, "files/" + path))
                return QObject::tr("Could not add a selected file to the snapshot.");
        } else {
            QFile pinned(absolute);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (!pinned.open(QIODevice::ReadOnly) || !hash.addData(&pinned) ||
                hash.result().toHex() != file.value("sha256").toString().toLatin1())
                return QObject::tr("A pinned download changed or could not be read. Refresh the preview and try again.");
        }
    }
    if (!archive.close())
        return QObject::tr("Could not finish the pack snapshot.");
    const auto checked = prepareBundle(archivePath, staging.filePath("verified"));
    if (!checked.error.isEmpty())
        return checked.error;
    if (!QFile::rename(archivePath, destination))
        return QObject::tr("Could not save the verified snapshot.");
    return {};
}

QString buildSnapshot(const QString& gameRoot, const QJsonObject& manifest, const QString& destination)
{
    return writeSnapshot(gameRoot, manifest, destination, true);
}

QString rebuildSnapshot(const QString& snapshot, const QString& destination, const QString& packId, qint64 generation, qint64 revision)
{
    QTemporaryDir staged(QFileInfo(destination).dir().filePath(".restore-XXXXXX"));
    if (!staged.isValid())
        return QObject::tr("Could not stage the working backup.");
    const auto files = staged.filePath("files");
    auto bundle = prepareBundle(snapshot, files);
    if (!bundle.error.isEmpty())
        return bundle.error;
    auto& manifest = bundle.manifest;
    if (manifest.value("packId").toString() != packId)
        return QObject::tr("The backup belongs to a different pack.");
    manifest.insert("restoredFrom", manifest.value("revision"));
    manifest.insert("generation", generation);
    manifest.insert("revision", revision);
    return writeSnapshot(files, manifest, destination, false);
}

Bundle prepareBundle(const QString& archivePath, const QString& payloadPath)
{
    auto fail = [](const QString& message) { Bundle result; result.error = message; return result; };
    const QFileInfo archiveFile(archivePath);
    Archive zip(archive_read_new(), archive_read_free);
    if (!archiveFile.isFile() || archiveFile.size() > MaxBundleSize || !zip ||
        archive_read_support_format_zip_seekable(zip.get()) != ARCHIVE_OK ||
        archive_read_open_filename_w(zip.get(), archivePath.toStdWString().c_str(), 64 * 1024) != ARCHIVE_OK)
        return fail(QObject::tr("Could not open a local pack ZIP within the 512 MiB limit."));

    // All untrusted bytes land in a separate staging folder before entering the instance.
    QDir payload(payloadPath);
    if (payload.exists() || !QDir().mkpath(payloadPath))
        return fail(QObject::tr("Could not create the pack staging folder."));
    QByteArray manifestBytes;
    QMap<QString, File> bundled;
    QSet<QString> archivePaths;
    qint64 expanded = 0;
    archive_entry* entry = nullptr;
    int status = 0;
    while ((status = archive_read_next_header(zip.get(), &entry)) == ARCHIVE_OK) {
        const auto path = QString::fromUtf8(archive_entry_pathname_utf8(entry));
        const auto folded = path.toLower();
        const auto size = archive_entry_size(entry);
        const QByteArrayView format(archive_format_name(zip.get()));
        if (archivePaths.size() >= MaxFiles + 1 || archivePaths.contains(folded) || archive_entry_filetype(entry) != AE_IFREG ||
            archive_entry_symlink(entry) || archive_entry_hardlink(entry) || archive_entry_is_encrypted(entry) ||
            (!format.endsWith("(uncompressed)") && !format.endsWith("(deflation)")) ||
            !archive_entry_size_is_set(entry) || size < 0 || size > MaxExpandedSize - expanded)
            return fail(QObject::tr("The pack has an unsupported ZIP entry, duplicate path, or size limit violation."));
        archivePaths.insert(folded);
        expanded += size;
        if (path == "manifest.json") {
            QBuffer buffer(&manifestBytes);
            buffer.open(QIODevice::WriteOnly);
            if (size > MaxManifestSize || !copyEntry(zip.get(), buffer, size))
                return fail(QObject::tr("Could not read the pack manifest within the size limit."));
            continue;
        }
        const auto relative = path.mid(6);
        if (!path.startsWith("files/") || !validPath(relative))
            return fail(QObject::tr("The pack contains an unexpected or unsafe ZIP entry."));
        const auto target = payload.filePath(relative);
        QSaveFile file(target);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!QDir().mkpath(QFileInfo(target).absolutePath()) || !file.open(QIODevice::WriteOnly) ||
            !copyEntry(zip.get(), file, size, &hash) || !file.commit())
            return fail(QObject::tr("Could not stage a bundled file within its declared size."));
        bundled.insert(relative, File{relative, size, hash.result(), {}});
    }
    const auto document = QJsonDocument::fromJson(manifestBytes);
    const auto manifest = document.object();
    if (status != ARCHIVE_EOF || !document.isObject() || !strictJsonTokens(manifestBytes) || !validManifest(manifest))
        return fail(QObject::tr("The local pack manifest or ZIP is invalid."));

    const auto entries = manifest.value("files").toArray();
    if (entries.size() > MaxFiles)
        return fail(QObject::tr("The pack manifest exceeds the file count limit."));
    Bundle result{manifest.value("minecraft").toString(), manifest.value("fabricLoader").toString(), manifest, {}, {}};
    QSet<QString> files;
    QSet<QString> directories;
    qint64 total = manifestBytes.size();
    static const QRegularExpression digest(R"(\A[0-9a-f]{64}\z)");
    for (const auto& value : entries) {
        const auto info = value.toObject();
        const auto path = info.value("path").toString();
        const auto folded = path.toLower();
        const auto size = info.value("size").toInteger(-1);
        const auto sha256 = info.value("sha256").toString();
        if (!fields(info, { "path", "size", "sha256", "source" }) || !validPath(path) || files.contains(folded) ||
            directories.contains(folded) || size < 0 || size > MaxExpandedSize - total || !digest.match(sha256).hasMatch())
            return fail(QObject::tr("The manifest has an invalid, conflicting, or oversized file entry."));
        files.insert(folded);
        total += size;
        for (auto slash = folded.lastIndexOf('/'); slash > 0; slash = folded.lastIndexOf('/', slash - 1)) {
            const auto parent = folded.left(slash);
            if (files.contains(parent))
                return fail(QObject::tr("The manifest contains a file and directory with the same path."));
            directories.insert(parent);
        }
        const auto source = info.value("source").toObject();
        const auto kind = source.value("kind").toString();
        const auto hash = QByteArray::fromHex(sha256.toLatin1());
        if (kind == "bundle" && fields(source, { "kind" })) {
            const auto file = bundled.take(path);
            if (file.path.isEmpty() || file.size != size || file.sha256 != hash)
                return fail(QObject::tr("A bundled file is missing or failed its size or SHA-256 check."));
        } else if (kind == "download" && fields(source, { "kind", "url" })) {
            const QUrl url(source.value("url").toString(), QUrl::StrictMode);
            if (!supportedDownload(url, path))
                return fail(QObject::tr("The manifest requests a download from an unsupported URL."));
            result.downloads.append(File{path, size, hash, url});
        } else {
            return fail(QObject::tr("The manifest specifies an unsupported file source."));
        }
    }
    if (!bundled.isEmpty())
        return fail(QObject::tr("The pack ZIP contains files absent from the manifest."));
    return result;
}

}  // namespace ManagedPack
