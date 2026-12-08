// SPDX-License-Identifier: GPL-3.0-only

#include "PackPublisher.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>

#include "ManagedPackBundle.h"
#include "InstanceList.h"
#include "PackCredentials.h"
#include "PackReleaseCrypto.h"
#include "PackSubscription.h"

namespace {
constexpr qint64 MaxCounter = 9007199254740991LL;
constexpr qint64 MaxRecord = 16 * 1024;
constexpr qint64 MaxResponse = 256 * 1024;

QUrl publicCurrentRecordUrl(const QString& api, const QString& packId)
{
    // GitHub can serve a cached anonymous Contents API response immediately after a publish.
    return QUrl(api + "/contents/packs/" + packId + "/current.json?centralised_check=" + QUuid::createUuid().toString(QUuid::Id128));
}

QByteArray json(const QJsonObject& object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QString base64url(const QByteArray& bytes)
{
    return QString::fromLatin1(bytes.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

QByteArray decode(const QJsonValue& field)
{
    const auto encoded = field.toString();
    const auto decoded = QByteArray::fromBase64Encoding(encoded.toLatin1(),
                                                       QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    return decoded && base64url(decoded.decoded) == encoded ? decoded.decoded : QByteArray{};
}

bool validPackId(const QString& id)
{
    static const QRegularExpression pattern(R"(\A[0-9a-f]{32}\z)");
    return pattern.match(id).hasMatch();
}

bool validHash(const QString& value, int length)
{
    return value.size() == length && QString::fromLatin1(QByteArray::fromHex(value.toLatin1()).toHex()) == value;
}

QString hashFile(QFile& file)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return file.seek(0) && hash.addData(&file) && file.seek(0) ? QString::fromLatin1(hash.result().toHex()) : QString{};
}

PackPublisher::Result fail(const QString& error)
{
    return { error, {}, 0, {} };
}

struct Response {
    int status = 0;
    bool complete = false;
    QByteArray body;
    QUrl redirect;
    bool transient() const { return !status || status == 408 || status >= 500 || (!complete && status >= 200 && status < 300); }
    bool is(int code) const { return complete && status == code; }
    QJsonObject object() const { return QJsonDocument::fromJson(body).object(); }
};

Response exchange(QNetworkAccessManager& network,
                  const QUrl& url,
                  const QByteArray& token,
                  const QByteArray& method = "GET",
                  const QByteArray& data = {},
                  QFile* upload = nullptr,
                  QFile* download = nullptr,
                  qint64 downloadLimit = 0)
{
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setHeader(QNetworkRequest::UserAgentHeader, "CentralisedMC");
    request.setRawHeader("Cache-Control", "no-cache");
    request.setRawHeader("Accept", download ? "application/octet-stream" : "application/vnd.github+json");
    if (url.host() == "api.github.com" || url.host() == "uploads.github.com") {
        request.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
        if (!token.isEmpty())
            request.setRawHeader("Authorization", "Bearer " + token);
    }
    request.setTransferTimeout(30'000);
    QNetworkReply* reply;
    if (upload) {
        if (!upload->seek(0))
            return {};
        request.setHeader(QNetworkRequest::ContentTypeHeader, "application/octet-stream");
        request.setHeader(QNetworkRequest::ContentLengthHeader, upload->size());
        request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
        reply = network.post(request, upload);
    } else {
        if (!data.isEmpty())
            request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        reply = method == "GET" ? network.get(request) : network.sendCustomRequest(request, method, data);
    }

    reply->setReadBufferSize(64 * 1024);
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    bool timedOut = false;
    QObject::connect(&deadline, &QTimer::timeout, reply, [&] {
        timedOut = true;
        reply->abort();
    });
    Response response;
    qint64 downloaded = 0;
    bool valid = true;
    auto drain = [&] {
        if (!valid)
            return;
        const bool asset = download && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
        while (reply->bytesAvailable() > 0) {
            const auto bytes = reply->read(64 * 1024);
            if (bytes.isEmpty() || (asset ? bytes.size() > downloadLimit - downloaded || download->write(bytes) != bytes.size()
                                         : bytes.size() > MaxResponse - response.body.size())) {
                valid = false;
                reply->abort();
                return;
            }
            if (asset)
                downloaded += bytes.size();
            else
                response.body += bytes;
        }
    };
    QObject::connect(reply, &QIODevice::readyRead, &loop, drain);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    deadline.start(upload || download ? 300'000 : 30'000);
    if (!reply->isFinished())
        loop.exec(QEventLoop::ExcludeUserInputEvents);
    deadline.stop();
    drain();
    response.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    response.redirect = reply->url().resolved(reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
    const auto error = reply->error();
    // Qt reports HTTP errors as network errors as well. Preserve complete HTTP error statuses.
    response.complete = valid && !timedOut && (error == QNetworkReply::NoError || (response.status >= 400 && int(error) >= 200));
    reply->deleteLater();
    return response;
}

QString requestError(const QString& action, const Response& response)
{
    if (response.status == 429 || response.status == 403)
        return QObject::tr("%1 GitHub denied the request or is rate limiting it. Check access or try again later.").arg(action);
    return response.status ? QObject::tr("%1 GitHub returned HTTP %2.").arg(action).arg(response.status)
                           : QObject::tr("%1 Could not reach GitHub before the request ended.").arg(action);
}

struct Current {
    bool valid = false;
    QString sha;
    QByteArray record;
    QByteArray payload;
    QJsonObject fields;
};

Current readSignedRecord(const QByteArray& bytes, const QString& repository, const QString& packId, const QByteArray& publicKey)
{
    if (bytes.size() > MaxRecord)
        return {};
    const auto record = ManagedPack::parseProtocolObject(bytes);
    const auto payload = decode(record.value("payload"));
    if (record.size() != 3 || record.value("v").toInteger() != 1 ||
        !PackReleaseCrypto::verifyRecord(payload, decode(record.value("signature")), publicKey))
        return {};
    const auto fields = ManagedPack::parseProtocolObject(payload);
    const auto assetSize = fields.value("assetSize").toInteger();
    const auto revision = fields.value("revision").toInteger();
    const auto generation = fields.value("generation").toInteger();
    const auto timestamp = fields.value("publishedAt").toString();
    const auto date = QDateTime::fromString(timestamp, Qt::ISODate);
    if (fields.size() != 9 || fields.value("owner").toString() != repository.section('/', 0, 0) ||
        fields.value("repo").toString() != repository.section('/', 1, 1) || fields.value("packId").toString() != packId ||
        generation < 1 || generation > MaxCounter || revision < 1 || revision > MaxCounter ||
        fields.value("assetId").toInteger() < 1 || fields.value("assetId").toInteger() > MaxCounter ||
        assetSize <= 65 || assetSize > ManagedPack::MaxBundleSize || !validHash(fields.value("assetSha256").toString(), 64) ||
        !date.isValid() || timestamp != date.toUTC().toString(Qt::ISODate))
        return {};
    return { true, {}, bytes, payload, fields };
}

Current readCurrent(const Response& response, const QString& repository, const QString& packId, const QByteArray& publicKey)
{
    if (response.is(404))
        return { true, {}, {}, {}, {} };
    if (!response.is(200))
        return {};
    const auto content = response.object();
    const auto sha = content.value("sha").toString();
    if (content.value("type") != QStringLiteral("file") || content.value("encoding") != QStringLiteral("base64") || !validHash(sha, 40))
        return {};
    auto encoded = content.value("content").toString().toLatin1();
    encoded.replace("\n", "");
    const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.toBase64() != encoded)
        return {};
    auto result = readSignedRecord(decoded.decoded, repository, packId, publicKey);
    result.sha = sha;
    return result;
}

bool verifyCurrentAsset(QNetworkAccessManager& network,
                        const QString& api,
                        const Current& current,
                        const PackReleaseCrypto::Identity& identity,
                        const QByteArray& readKey,
                        const QTemporaryDir& staging,
                        const QString& snapshot)
{
    const auto size = current.fields.value("assetSize").toInteger();
    QFile encrypted(staging.filePath("release.clpk"));
    if (!encrypted.open(QIODevice::ReadWrite | QIODevice::NewOnly))
        return false;
    const auto assetId = current.fields.value("assetId").toInteger();
    auto response = exchange(network, QUrl(api + "/releases/assets/" + QString::number(assetId)), {}, "GET", {}, nullptr, &encrypted, size);
    if (response.is(302) || response.is(307)) {
        const auto url = response.redirect;
        if (url.scheme() != "https" || url.port(443) != 443 || !url.userInfo().isEmpty() || url.hasFragment() ||
            (url.host() != "release-assets.githubusercontent.com" && url.host() != "objects.githubusercontent.com" &&
             url.host() != "github-releases.githubusercontent.com"))
            return false;
        response = exchange(network, url, {}, "GET", {}, nullptr, &encrypted, size);
    }
    const bool verified = response.is(200) && encrypted.size() == size &&
                          hashFile(encrypted) == current.fields.value("assetSha256").toString();
    encrypted.close();
    return verified && PackReleaseCrypto::decryptAsset(encrypted.fileName(), snapshot, readKey, identity);
}

qint64 verifiedAsset(const QJsonObject& asset, const QString& name, qint64 size, const QString& digest)
{
    const auto id = asset.value("id").toInteger();
    return asset.value("name").toString() == name && asset.value("state") == QStringLiteral("uploaded") &&
                   asset.value("size").toInteger() == size && asset.value("digest").toString() == "sha256:" + digest &&
                   id > 0 && id <= MaxCounter
               ? id : 0;
}

bool writeBinding(const QString& instanceRoot, const QJsonObject& binding)
{
    QSaveFile file(QDir(instanceRoot).filePath("publisher.json"));
    const auto bytes = json(binding);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}
}

namespace PackPublisher {
QJsonObject readBinding(const QString& instanceRoot)
{
    QFile file(QDir(instanceRoot).filePath("publisher.json"));
    if (!file.open(QIODevice::ReadOnly) || file.size() > MaxRecord)
        return {};
    return ManagedPack::parseProtocolObject(file.read(MaxRecord + 1));
}

Result publish(Request request)
{
    const QDir instance(request.instanceRoot);
    QLockFile lock(instance.filePath("publisher.lock"));
    lock.setStaleLockTime(0);
    if (!lock.tryLock())
        return fail(QObject::tr("Another publish is already in progress, or the instance does not allow locking."));
    const auto binding = readBinding(request.instanceRoot);
    const auto previousRevision = binding.value("revision").toInteger(-1);
    const auto previousHash = binding.value("payloadSha256").toString();
    if (instance.exists("publisher.json") &&
        (binding.value("v").toInteger() != 1 || !validPackId(binding.value("packId").toString()) ||
         !PackCredentials::validRepository(binding.value("repository").toString()) || previousRevision < 0 ||
         previousRevision > MaxCounter || (previousRevision > 0 && !validHash(previousHash, 64))))
        return fail(QObject::tr("The instance's saved publishing details could not be read."));
    if (!binding.isEmpty() && (request.repository != binding.value("repository").toString() ||
                               request.packId != binding.value("packId").toString() ||
                               request.generation != binding.value("generation").toInteger()))
        return fail(QObject::tr("This instance is already linked to a different publishing identity. Reopen the publish dialog and use the saved identity."));
    if (!PackCredentials::validRepository(request.repository) || request.generation < 1 || request.generation > MaxCounter)
        return fail(QObject::tr("Enter a valid public GitHub repository and key generation."));

    QByteArray token;
    if (PackCredentials::read("github-publish/" + request.repository, token) != PackCredentials::Status::Ok ||
        !PackCredentials::validToken(QString::fromUtf8(token)))
        return fail(QObject::tr("Save a valid GitHub token for this repository in Publishing Credentials."));

    const bool firstPack = request.packId.isEmpty();
    const bool recovering = !firstPack && binding.isEmpty();
    if (firstPack) {
        request.packId = QString::fromLatin1(PackReleaseCrypto::randomKey().left(16).toHex());
        request.generation = 1;
    }
    if (!validPackId(request.packId))
        return fail(QObject::tr("Could not determine a valid pack ID."));

    QByteArray keys;
    const auto entry = PackCredentials::recoveryEntry(request.packId, request.generation);
    const auto status = PackCredentials::read(entry, keys);
    if (firstPack) {
        if (status != PackCredentials::Status::Missing)
            return fail(QObject::tr("Could not reserve a new pack identity in the system credential store."));
        keys = PackReleaseCrypto::randomKey() + PackReleaseCrypto::randomKey();
        if (keys.size() != 64 || PackCredentials::write(entry, keys) != PackCredentials::Status::Ok)
            return fail(QObject::tr("Could not save new pack keys to the system credential store."));
    } else if (status != PackCredentials::Status::Ok || keys.size() != 64) {
        return fail(QObject::tr("Could not load the keys for this pack. Restore the correct keys in Publishing Credentials."));
    }

    auto state = binding;
    QByteArray replacementKey;
    if (request.rotateInvite) {
        if (previousRevision < 1 || request.generation == MaxCounter)
            return fail(QObject::tr("Publish the pack before rotating its invite."));
        const auto nextEntry = PackCredentials::recoveryEntry(request.packId, request.generation + 1);
        QByteArray nextKeys;
        const auto nextStatus = PackCredentials::read(nextEntry, nextKeys);
        if (nextStatus == PackCredentials::Status::Missing) {
            replacementKey = PackReleaseCrypto::randomKey();
            if (replacementKey.size() != 32 || PackCredentials::write(nextEntry, keys.left(32) + replacementKey) != PackCredentials::Status::Ok)
                return fail(QObject::tr("Could not save the replacement pack key."));
        } else {
            if (nextStatus != PackCredentials::Status::Ok || nextKeys.size() != 64 || nextKeys.left(32) != keys.left(32) ||
                nextKeys.mid(32) == keys.mid(32))
                return fail(QObject::tr("Could not load the saved replacement pack key."));
            replacementKey = nextKeys.mid(32);
        }
    }
    if (firstPack) {
        state = { { "v", 1 }, { "repository", request.repository }, { "packId", request.packId }, { "generation", request.generation },
                  { "revision", 0 }, { "payloadSha256", "" } };
        if (!writeBinding(request.instanceRoot, state))
            return fail(QObject::tr("Could not save the new publishing identity to the instance."));
    }

    QNetworkAccessManager network;
    Backup backup;
    if (request.workingToRestore > 0) {
        if (workingRevision(request.instanceRoot) != request.workingToRestore)
            return fail(QObject::tr("The working backup changed. Reopen Pack history and try again."));
        backup = openWorking(request.instanceRoot);
        if (!backup.error.isEmpty())
            return fail(backup.error);
        request.backupSnapshot = backup.snapshot;
    }
    auto result = publishRevision(network, request, token, keys, qMax<qint64>(0, previousRevision), previousHash, recovering, replacementKey);
    if (result.revision > 0) {
        const auto generation = request.generation + (replacementKey.isEmpty() ? 0 : 1);
        state = { { "v", 1 }, { "repository", request.repository }, { "packId", request.packId }, { "generation", generation },
                  { "revision", result.revision }, { "payloadSha256", result.payloadSha256 } };
        if (!writeBinding(request.instanceRoot, state))
            result.error = QObject::tr("The release is current on GitHub, but the launcher could not save its publishing details locally.");
    }
    return result;
}

Result publishRevision(QNetworkAccessManager& network,
                       const Request& request,
                       const QByteArray& token,
                       const QByteArray& keys,
                       qint64 previousRevision,
                       const QString& previousPayloadSha256,
                       bool recovering,
                       const QByteArray& replacementKey)
{
    if (!PackCredentials::validRepository(request.repository) || !validPackId(request.packId) ||
        request.generation < 1 || request.generation > MaxCounter || keys.size() != 64 ||
        !PackCredentials::validToken(QString::fromUtf8(token)))
        return fail(QObject::tr("Invalid publishing repository or credentials."));

    const auto seed = keys.left(32);
    const auto readKey = keys.mid(32);
    const bool rotating = !replacementKey.isEmpty();
    if (rotating && (replacementKey.size() != 32 || replacementKey == readKey || request.generation == MaxCounter))
        return fail(QObject::tr("Invalid replacement pack key."));
    const auto nextGeneration = request.generation + (rotating ? 1 : 0);
    const auto nextKey = rotating ? replacementKey : readKey;
    const auto publicKey = PackReleaseCrypto::publicKey(seed);
    if (publicKey.isEmpty())
        return fail(QObject::tr("Could not load the publisher's signing key."));

    const auto api = "https://api.github.com/repos/" + request.repository;
    const auto repository = exchange(network, QUrl(api), token);
    if (!repository.is(200))
        return fail(requestError(QObject::tr("Could not open the publishing repository."), repository));
    const auto repo = repository.object();
    const auto branch = repo.value("default_branch").toString();
    if (repo.value("private") != false || repo.value("full_name").toString().toLower() != request.repository || branch.isEmpty())
        return fail(QObject::tr("The publishing repository must be public and have a default branch."));

    const auto pointerPath = api + "/contents/packs/" + request.packId + "/current.json";
    const QUrl pointerRead(pointerPath + "?ref=" + QString::fromLatin1(QUrl::toPercentEncoding(branch)));
    const auto initial = exchange(network, pointerRead, token);
    const auto current = readCurrent(initial, request.repository, request.packId, publicKey);
    const auto currentRevision = current.fields.value("revision").toInteger();
    const auto currentGeneration = current.fields.value("generation").toInteger();
    const auto digest = [](const QByteArray& bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()); };
    if (!initial.is(200) && !initial.is(404))
        return fail(requestError(QObject::tr("Could not read the current release."), initial));
    if (!current.valid || (currentRevision && currentGeneration != request.generation && currentGeneration != nextGeneration) ||
        currentRevision < previousRevision || ((recovering || rotating) && currentRevision == 0) ||
        (previousRevision > 0 && currentRevision == previousRevision && digest(current.payload) != previousPayloadSha256))
        return fail(QObject::tr("The current release is missing, stale, or does not match the saved publisher identity."));
    if (currentRevision == MaxCounter)
        return fail(QObject::tr("This pack has reached the highest supported revision."));

    QTemporaryDir staging;
    if (!staging.isValid())
        return fail(QObject::tr("Could not create private staging for the pack."));
    const PackReleaseCrypto::Identity previous{ request.packId, currentGeneration, currentRevision };
    const auto previousKey = currentGeneration == request.generation ? readKey : nextKey;
    if (currentRevision && request.backupSnapshot.isEmpty() &&
        !verifyCurrentAsset(network, api, current, previous, previousKey, staging, staging.filePath("previous.zip")))
        return fail(QObject::tr("Could not verify the current release asset with the saved pack key."));

    const PackReleaseCrypto::Identity identity{ request.packId, nextGeneration, currentRevision + 1 };
    auto manifest = request.manifest;
    manifest.insert("packId", identity.packId);
    manifest.insert("generation", identity.generation);
    manifest.insert("revision", identity.revision);
    const auto snapshot = staging.filePath("pack.clpack");
    const auto buildError = request.backupSnapshot.isEmpty()
                                ? ManagedPack::buildSnapshot(request.gameRoot, manifest, snapshot)
                                : ManagedPack::rebuildSnapshot(request.backupSnapshot, snapshot, identity.packId, identity.generation, identity.revision);
    if (!buildError.isEmpty())
        return fail(buildError);
    QFile encrypted(staging.filePath("asset.clpk"));
    if (!PackReleaseCrypto::encryptAsset(snapshot, encrypted.fileName(), nextKey, identity) || !encrypted.open(QIODevice::ReadOnly))
        return fail(QObject::tr("Could not encrypt the snapshot."));
    const auto assetDigest = hashFile(encrypted);
    if (assetDigest.isEmpty())
        return fail(QObject::tr("Could not hash the encrypted snapshot."));

    const auto tag = "clmc-" + QUuid::createUuid().toString(QUuid::Id128);
    const QUrl releases(api + "/releases");
    const auto newRelease = json({ { "tag_name", tag }, { "target_commitish", branch }, { "draft", false }, { "prerelease", true },
                                   { "make_latest", "false" } });
    auto release = exchange(network, releases, token, "POST", newRelease);
    if (release.transient()) {
        release = exchange(network, QUrl(api + "/releases/tags/" + tag), token);
        if (release.is(404))
            release = exchange(network, releases, token, "POST", newRelease);
    }
    if (!release.is(201) && !release.is(200))
        return fail(requestError(QObject::tr("Could not create the encrypted release."), release));
    const auto releaseInfo = release.object();
    const auto releaseId = releaseInfo.value("id").toInteger();
    if (releaseId < 1 || releaseId > MaxCounter || releaseInfo.value("tag_name").toString() != tag || releaseInfo.value("draft") != false)
        return fail(QObject::tr("GitHub did not return the expected public release."));

    const auto releasesPath = "/repos/" + request.repository + "/releases/" + QString::number(releaseId) + "/assets";
    qint64 assetId = 0;
    for (int attempt = 0; attempt < 2 && !assetId; ++attempt) {
        // GitHub may leave a starter asset after a failed upload. Use a fresh opaque name on retry.
        const auto name = QUuid::createUuid().toString(QUuid::Id128) + ".clpk";
        const QUrl uploadUrl("https://uploads.github.com" + releasesPath + "?name=" + name);
        const auto uploaded = exchange(network, uploadUrl, token, "POST", {}, &encrypted);
        if (uploaded.is(201)) {
            auto asset = uploaded.object();
            const auto uploadedId = asset.value("id").toInteger();
            if (uploadedId > 0 && uploadedId <= MaxCounter && asset.value("digest").toString().isEmpty()) {
                const auto metadata = exchange(network, QUrl(api + "/releases/assets/" + QString::number(uploadedId)), token);
                if (metadata.is(200) && metadata.object().value("id").toInteger() == uploadedId)
                    asset = metadata.object();
            }
            assetId = verifiedAsset(asset, name, encrypted.size(), assetDigest);
            if (!assetId)
                return fail(QObject::tr("GitHub did not confirm the encrypted asset's size and SHA-256."));
        } else if (uploaded.transient()) {
            const auto listed = exchange(network, QUrl("https://api.github.com" + releasesPath), token);
            if (!listed.is(200))
                return fail(requestError(QObject::tr("Could not determine whether the encrypted upload completed."), listed));
            const auto assets = QJsonDocument::fromJson(listed.body);
            if (!assets.isArray())
                return fail(QObject::tr("GitHub did not return a valid release asset list."));
            for (const auto& entry : assets.array()) {
                assetId = verifiedAsset(entry.toObject(), name, encrypted.size(), assetDigest);
                if (assetId)
                    break;
            }
        } else {
            return fail(requestError(QObject::tr("Could not upload the encrypted pack."), uploaded));
        }
    }
    if (!assetId)
        return fail(QObject::tr("GitHub did not complete the encrypted upload. Try publishing again."));

    QJsonObject locator{ { "owner", request.repository.section('/', 0, 0) }, { "repo", request.repository.section('/', 1, 1) },
                         { "packId", identity.packId }, { "generation", identity.generation } };
    auto fields = locator;
    fields.insert("revision", identity.revision);
    fields.insert("assetId", assetId);
    fields.insert("assetSize", encrypted.size());
    fields.insert("assetSha256", assetDigest);
    fields.insert("publishedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    const auto payload = json(fields);
    const auto signature = PackReleaseCrypto::signRecord(payload, seed);
    if (signature.isEmpty())
        return fail(QObject::tr("Could not sign the current-release record."));
    const auto record = json({ { "v", 1 }, { "payload", base64url(payload) }, { "signature", base64url(signature) } });
    QJsonObject update{ { "message", "Update managed pack record" }, { "content", QString::fromLatin1(record.toBase64()) }, { "branch", branch } };
    if (!current.sha.isEmpty())
        update.insert("sha", current.sha);

    locator.insert("v", 1);
    locator.insert("readKey", base64url(nextKey));
    locator.insert("publicKey", base64url(publicKey));
    const Result published{ {}, "CL1." + base64url(json(locator)), identity.revision, digest(payload) };
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto written = exchange(network, QUrl(pointerPath), token, "PUT", json(update));
        if (written.is(200) || written.is(201))
            return published;
        if (!written.transient() && written.status != 409 && written.status != 422)
            return fail(requestError(QObject::tr("Could not update the current-release record."), written));

        const auto seen = readCurrent(exchange(network, pointerRead, token), request.repository, request.packId, publicKey);
        if (!seen.valid)
            return fail(QObject::tr("Could not confirm the current release after the update. Reopen Publish update to check before trying again."));
        if (seen.record == record)
            return published;
        if (seen.sha != current.sha || written.status == 409 || written.status == 422)
            return fail(QObject::tr("The current release changed during publishing. Reopen Publish update and try again."));
    }
    return fail(QObject::tr("GitHub did not confirm the current-release update. Reopen Publish update to check the current release."));
}

namespace {
QByteArray workingRecord(const QString& instanceRoot)
{
    const QFileInfo directory(QDir(instanceRoot).filePath("pack-history"));
    const QFileInfo record(QDir(directory.absoluteFilePath()).filePath("working.json"));
    QFile file(record.absoluteFilePath());
    if (!directory.isDir() || directory.isSymLink() || directory.isJunction() || !record.isFile() || record.isSymLink() ||
        !file.open(QIODevice::ReadOnly))
        return {};
    const auto bytes = file.read(MaxRecord + 1);
    return bytes.size() <= MaxRecord ? bytes : QByteArray{};
}

QJsonObject workingFields(const QByteArray& bytes)
{
    return ManagedPack::parseProtocolObject(decode(ManagedPack::parseProtocolObject(bytes).value("payload")));
}

QString archiveName(const Current& current)
{
    return current.fields.value("assetSha256").toString() + ".clpk";
}

bool matchesManifest(const ManagedPack::Bundle& bundle, const Current& release)
{
    return bundle.error.isEmpty() && bundle.manifest.value("packId") == release.fields.value("packId") &&
           bundle.manifest.value("generation") == release.fields.value("generation") &&
           bundle.manifest.value("revision") == release.fields.value("revision");
}

bool saveArchive(const QString& source, const QString& target, const Current& current)
{
    const QFileInfo info(target);
    QFile saved(target);
    if (info.isSymLink() || info.isJunction())
        return false;
    if (info.exists()) {
        if (!info.isFile() || !saved.open(QIODevice::ReadOnly))
            return false;
        if (saved.size() == current.fields.value("assetSize").toInteger() &&
            hashFile(saved) == current.fields.value("assetSha256").toString())
            return true;
        saved.close();
    }
    QFile input(source);
    QSaveFile output(target);
    if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))
        return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 copied = 0;
    const auto expected = current.fields.value("assetSize").toInteger();
    while (!input.atEnd()) {
        const auto bytes = input.read(64 * 1024);
        if (bytes.isEmpty() || bytes.size() > expected - copied || output.write(bytes) != bytes.size())
            return false;
        hash.addData(bytes);
        copied += bytes.size();
    }
    return copied == expected && QString::fromLatin1(hash.result().toHex()) == current.fields.value("assetSha256").toString() &&
           output.commit();
}
}

qint64 workingRevision(const QString& instanceRoot)
{
    const auto binding = readBinding(instanceRoot);
    const auto fields = workingFields(workingRecord(instanceRoot));
    return fields.value("packId") == binding.value("packId") ? fields.value("revision").toInteger() : 0;
}

QString markWorking(const QString& instanceRoot, qint64 expectedRevision)
{
    const auto binding = readBinding(instanceRoot);
    QByteArray keys;
    PackCredentials::read(PackCredentials::recoveryEntry(binding.value("packId").toString(), binding.value("generation").toInteger()), keys);
    QNetworkAccessManager network;
    return markWorkingWithNetwork(network, instanceRoot, expectedRevision, keys);
}

QString markWorkingWithNetwork(QNetworkAccessManager& network, const QString& instanceRoot, qint64 expectedRevision, const QByteArray& keys)
{
    const QDir root(instanceRoot);
    QLockFile lock(root.filePath("publisher.lock"));
    lock.setStaleLockTime(0);
    if (!lock.tryLock())
        return QObject::tr("Another publishing operation is in progress.");
    const auto binding = readBinding(instanceRoot);
    const auto packId = binding.value("packId").toString();
    const auto repository = binding.value("repository").toString();
    const auto generation = binding.value("generation").toInteger();
    if (expectedRevision < 1 || binding.value("revision").toInteger() != expectedRevision ||
        !validPackId(packId) || !PackCredentials::validRepository(repository) || keys.size() != 64)
        return QObject::tr("The current publication or its keys are unavailable. Reopen Pack history and try again.");
    const auto api = "https://api.github.com/repos/" + repository;
    const auto response = exchange(network, publicCurrentRecordUrl(api, packId), {});
    const auto current = readCurrent(response, repository, packId, PackReleaseCrypto::publicKey(keys.left(32)));
    if (!current.valid || current.fields.value("revision").toInteger() != expectedRevision ||
        current.fields.value("generation").toInteger() != generation ||
        QString::fromLatin1(QCryptographicHash::hash(current.payload, QCryptographicHash::Sha256).toHex()) != binding.value("payloadSha256").toString())
        return QObject::tr("GitHub did not return the expected signed current release.");

    QTemporaryDir staging;
    if (!staging.isValid())
        return QObject::tr("Could not stage the working backup.");
    const auto snapshot = staging.filePath("pack.clpack");
    if (!verifyCurrentAsset(network, api, current, { packId, generation, expectedRevision }, keys.mid(32), staging, snapshot) ||
        !matchesManifest(ManagedPack::prepareBundle(snapshot, staging.filePath("files")), current))
        return QObject::tr("The current release could not be verified as a working backup.");

    const auto dir = root.filePath("pack-history");
    const QFileInfo history(dir);
    if (history.isSymLink() || history.isJunction() || !root.mkpath("pack-history") ||
        !saveArchive(staging.filePath("release.clpk"), QDir(dir).filePath(archiveName(current)), current))
        return QObject::tr("Could not save the encrypted backup.");
    const auto recordPath = QDir(dir).filePath("working.json");
    QSaveFile record(recordPath);
    if (QFileInfo(recordPath).isSymLink() || !record.open(QIODevice::WriteOnly) ||
        record.write(current.record) != current.record.size() || !record.commit())
        return QObject::tr("Could not save the working release selection.");
    return {};
}

Backup openWorking(const QString& instanceRoot)
{
    const auto binding = readBinding(instanceRoot);
    const auto fields = workingFields(workingRecord(instanceRoot));
    QByteArray activeKeys;
    QByteArray backupKeys;
    const auto packId = binding.value("packId").toString();
    PackCredentials::read(PackCredentials::recoveryEntry(packId, binding.value("generation").toInteger()), activeKeys);
    PackCredentials::read(PackCredentials::recoveryEntry(packId, fields.value("generation").toInteger()), backupKeys);
    if (activeKeys.size() != 64 || backupKeys.size() != 64 || backupKeys.left(32) != activeKeys.left(32))
        return { QObject::tr("The working backup or its original read key is unavailable."), {}, {} };
    return openWorkingWithKeys(instanceRoot, activeKeys.left(32), backupKeys.mid(32));
}

Backup openWorkingWithKeys(const QString& instanceRoot, const QByteArray& signingSeed, const QByteArray& readKey)
{
    const auto binding = readBinding(instanceRoot);
    const auto id = binding.value("packId").toString();
    const auto record = readSignedRecord(workingRecord(instanceRoot), binding.value("repository").toString(), id,
                                         PackReleaseCrypto::publicKey(signingSeed));
    if (!record.valid)
        return { QObject::tr("No verified working backup is available."), {}, {} };
    const auto encrypted = QDir(instanceRoot).filePath("pack-history/" + archiveName(record));
    QFile file(encrypted);
    if (!QFileInfo(encrypted).isFile() || QFileInfo(encrypted).isSymLink() || !file.open(QIODevice::ReadOnly) ||
        file.size() != record.fields.value("assetSize").toInteger() || hashFile(file) != record.fields.value("assetSha256").toString())
        return { QObject::tr("The saved working backup is missing or damaged."), {}, {} };
    file.close();
    auto staging = std::make_shared<QTemporaryDir>();
    if (!staging->isValid())
        return { QObject::tr("Could not stage the working backup."), {}, {} };
    const auto snapshot = staging->filePath("pack.clpack");
    if (!PackReleaseCrypto::decryptAsset(encrypted, snapshot, readKey,
                                        { id, record.fields.value("generation").toInteger(), record.fields.value("revision").toInteger() }))
        return { QObject::tr("Could not decrypt the saved working backup."), {}, {} };
    return { {}, snapshot, staging };
}

Result restoreWorking(const QString& instanceRoot, qint64 expectedRevision)
{
    const auto binding = readBinding(instanceRoot);
    Request request;
    request.repository = binding.value("repository").toString();
    request.packId = binding.value("packId").toString();
    request.generation = binding.value("generation").toInteger();
    request.instanceRoot = instanceRoot;
    request.workingToRestore = expectedRevision;
    return publish(request);
}
}

namespace PackSubscription {
namespace {
Preview failure(const QString& message)
{
    Preview result;
    result.error = message;
    return result;
}

bool writeState(const QString& instanceRoot, const QJsonObject& state)
{
    const auto bytes = json(state);
    QSaveFile file(QDir(instanceRoot).filePath("subscription.json"));
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

Preview fetch(QNetworkAccessManager& network, QJsonObject state, const QByteArray& readKey, const QString& instanceRoot = {})
{
    const auto repository = state.value("owner").toString() + '/' + state.value("repo").toString();
    const auto packId = state.value("packId").toString();
    const auto generation = state.value("generation").toInteger();
    const auto publisher = state.value("publicKey").toString();
    const auto publicKey = decode(state.value("publicKey"));
    if (state.value("v").toInteger() != 1 || !PackCredentials::validRepository(repository) || !validPackId(packId) ||
        generation < 1 || generation > MaxCounter || publicKey.size() != 32)
        return failure(QObject::tr("The pack subscription details are invalid."));
    const auto keyRef = QStringLiteral("pack-read/%1/%2/%3").arg(packId, publisher).arg(generation);
    if (!instanceRoot.isEmpty() && state.value("keyRef").toString() != keyRef)
        return failure(QObject::tr("The subscription key reference is invalid."));
    const auto api = "https://api.github.com/repos/" + repository;
    const auto response = exchange(network, publicCurrentRecordUrl(api, packId), {});
    if (!response.is(200))
        return failure(requestError(QObject::tr("Could not find the current pack release."), response));
    const auto current = readCurrent(response, repository, packId, publicKey);
    if (!current.valid)
        return failure(QObject::tr("The current release could not be verified with this invite's publisher key."));
    const auto signedGeneration = current.fields.value("generation").toInteger();
    if (signedGeneration > generation)
        return failure(QObject::tr("A new invite is required. Ask the publisher for the current code."));
    if (signedGeneration != generation)
        return failure(QObject::tr("The signed release uses an older key generation than this invite."));

    const auto revision = current.fields.value("revision").toInteger();
    const auto installed = state.value("installed").toObject().value("revision").toInteger();
    const auto saved = state.value("verified").toObject();
    const auto highest = saved.value("revision").toInteger();
    const auto digest = QString::fromLatin1(QCryptographicHash::hash(current.payload, QCryptographicHash::Sha256).toHex());
    if (revision < qMax(highest, installed) || (revision == highest && saved.value("payloadSha256").toString() != digest))
        return failure(QObject::tr("GitHub returned a stale or conflicting signed release."));
    const QJsonObject verified{ { "revision", revision }, { "generation", generation }, { "payloadSha256", digest } };
    state.insert("verified", verified);
    state.insert("keyRef", keyRef);
    if (!instanceRoot.isEmpty() && revision != highest && !writeState(instanceRoot, state))
        return failure(QObject::tr("Could not save the verified pack revision."));
    if (revision == installed)
        return {};
    if (readKey.size() != 32)
        return failure(QObject::tr("The pack read key is unavailable. Check your subscription invite."));

    Preview result;
    result.staging = std::make_shared<QTemporaryDir>();
    if (!result.staging->isValid())
        return failure(QObject::tr("Could not create private staging for the pack."));
    result.snapshot = result.staging->filePath("pack.clpack");
    if (!verifyCurrentAsset(network, api, current, { packId, generation, revision }, readKey, *result.staging, result.snapshot))
        return failure(QObject::tr("Could not verify or decrypt the current pack asset."));
    if (instanceRoot.isEmpty()) {
        QTemporaryDir unpacked(result.staging->filePath("preview-XXXXXX"));
        if (!unpacked.isValid())
            return failure(QObject::tr("Could not create private staging for preview validation."));
        const auto bundle = ManagedPack::prepareBundle(result.snapshot, unpacked.filePath("files"));
        if (!bundle.error.isEmpty())
            return failure(bundle.error);
        for (const auto* field : { "packId", "revision", "generation" }) {
            if (bundle.manifest.value(QLatin1StringView(field)) != current.fields.value(QLatin1StringView(field)))
                return failure(QObject::tr("The pack manifest does not match the signed release."));
        }
        result.manifest = bundle.manifest;
        result.readKey = readKey;
    }
    result.state = state;
    return result;
}
}

Preview preview(const QString& code)
{
    QNetworkAccessManager network;
    return previewWithNetwork(network, code);
}

Preview previewWithNetwork(QNetworkAccessManager& network, const QString& code)
{
    qsizetype start = 0;
    qsizetype end = code.size();
    const QStringView whitespace(u" \t\r\n\v\f");
    while (start < end && whitespace.contains(code.at(start)))
        ++start;
    while (start < end && whitespace.contains(code.at(end - 1)))
        --end;
    const auto input = QStringView(code).mid(start, end - start);
    if (input.size() > 1024 || !input.startsWith(u"CL1."))
        return failure(QObject::tr("Enter a valid CentralisedMC invite code."));
    const auto invite = ManagedPack::parseProtocolObject(decode(input.mid(4).toString()));
    const auto readKey = decode(invite.value("readKey"));
    if (invite.size() != 7 || readKey.size() != 32)
        return failure(QObject::tr("Enter a valid CentralisedMC invite code."));
    auto state = invite;
    state.remove("readKey");
    return fetch(network, state, readKey);
}

Preview checkUpdate(const QString& instanceRoot)
{
    QNetworkAccessManager network;
    const auto state = readState(instanceRoot);
    const auto entry = QStringLiteral("pack-read/%1/%2/%3").arg(state.value("packId").toString(), state.value("publicKey").toString())
                           .arg(state.value("generation").toInteger());
    QByteArray key;
    if (entry == state.value("keyRef").toString())
        PackCredentials::read(entry, key);
    return fetch(network, state, key, instanceRoot);
}

Preview checkUpdateWithNetwork(QNetworkAccessManager& network, const QString& instanceRoot, const QByteArray& readKey)
{
    return fetch(network, readState(instanceRoot), readKey, instanceRoot);
}

QJsonObject readState(const QString& instanceRoot)
{
    const auto path = QDir(instanceRoot).filePath("subscription.json");
    QFile file(path);
    constexpr qsizetype limit = 1024 * 1024;
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || !file.open(QIODevice::ReadOnly) || file.size() > limit)
        return {};
    const auto bytes = file.read(limit + 1);
    return bytes.size() <= limit ? ManagedPack::parseProtocolObject(bytes) : QJsonObject{};
}

BaseInstance* existingInstance(const InstanceList& instances, const QJsonObject& subscription)
{
    const auto packId = subscription.value("packId");
    const auto publisher = subscription.value("publicKey");
    for (int index = 0; index < instances.count(); ++index) {
        auto* instance = instances.at(index);
        const auto current = readState(instance->instanceRoot());
        if (!current.isEmpty() && current.value("packId") == packId && current.value("publicKey") == publisher)
            return instance;
    }
    return nullptr;
}

Connection connection(const QJsonObject& current, const QJsonObject& reviewed)
{
    if (current.value("v").toInteger() != 1 || reviewed.value("v").toInteger() != 1)
        return Connection::Conflict;
    for (const auto* field : { "owner", "repo", "packId", "publicKey" }) {
        const auto key = QLatin1StringView(field);
        if (current.value(key).toString().isEmpty() || current.value(key) != reviewed.value(key))
            return Connection::Conflict;
    }
    const auto generation = current.value("generation").toInteger();
    const auto nextGeneration = reviewed.value("generation").toInteger();
    const auto verified = current.value("verified").toObject();
    const auto installed = current.value("installed").toObject();
    const auto next = reviewed.value("verified").toObject();
    const auto highest = qMax(verified.value("revision").toInteger(), installed.value("revision").toInteger());
    const auto revision = next.value("revision").toInteger();
    if (generation < 1 || nextGeneration < generation || revision < 1 || revision < highest ||
        (revision == highest && (nextGeneration != generation ||
                                 (verified.value("revision").toInteger() == highest &&
                                  next.value("payloadSha256") != verified.value("payloadSha256")))))
        return Connection::Conflict;
    return nextGeneration == generation ? Connection::Existing : Connection::Replacement;
}

namespace {
bool saveState(const Preview& preview, const QJsonObject& state, const QString& instanceRoot)
{
    using PackCredentials::Status;
    const auto entry = state.value("keyRef").toString();
    if (entry.isEmpty() || preview.readKey.size() != 32)
        return false;
    QByteArray existing;
    const auto status = PackCredentials::read(entry, existing);
    if (status == Status::Error || (status == Status::Ok && existing != preview.readKey) ||
        (status == Status::Missing && PackCredentials::write(entry, preview.readKey) != Status::Ok))
        return false;
    return writeState(instanceRoot, state);
}
}

bool reconnect(const Preview& preview, const QString& instanceRoot)
{
    QLockFile lock(QDir(instanceRoot).filePath("subscription.lock"));
    lock.setStaleLockTime(0);
    if (!lock.tryLock())
        return false;
    auto state = readState(instanceRoot);
    if (connection(state, preview.state) != Connection::Replacement)
        return false;
    for (const auto* field : { "generation", "keyRef", "verified" })
        state.insert(QLatin1StringView(field), preview.state.value(QLatin1StringView(field)));
    return saveState(preview, state, instanceRoot);
}

bool installState(const Preview& preview, const QJsonObject& localPack, const QString& instanceRoot)
{
    if (localPack.isEmpty())
        return false;
    auto state = preview.state;
    QJsonObject installed;
    for (const auto* field : { "revision", "generation", "files", "seededServer" })
        installed.insert(QLatin1StringView(field), localPack.value(QLatin1StringView(field)));
    state.insert("installed", installed);
    return saveState(preview, state, instanceRoot);
}
}
