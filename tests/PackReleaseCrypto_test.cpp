// SPDX-License-Identifier: GPL-3.0-only

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

#include "minecraft/PackReleaseCrypto.h"

namespace {
QByteArray read(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

QByteArray decode(const QString& value)
{
    return QByteArray::fromBase64(value.toLatin1(), QByteArray::Base64UrlEncoding);
}
}

class PackReleaseCryptoTest : public QObject {
    Q_OBJECT

   private slots:
    void fixture()
    {
        using namespace PackReleaseCrypto;
        const auto inviteFile = QFINDTESTDATA("testdata/managed-pack-v1/invite.txt");
        const auto recordFile = QFINDTESTDATA("testdata/managed-pack-v1/current.json");
        const auto assetFile = QFINDTESTDATA("testdata/managed-pack-v1/asset.clpk");
        const auto invite = QJsonDocument::fromJson(QByteArray::fromBase64(read(inviteFile).trimmed().mid(4),
                                                                       QByteArray::Base64UrlEncoding)).object();
        const auto record = QJsonDocument::fromJson(read(recordFile)).object();
        const auto payload = decode(record.value("payload").toString());
        const auto signature = decode(record.value("signature").toString());
        const auto key = publicKey(QByteArray(32, '\x11'));
        QCOMPARE(key, decode(invite.value("publicKey").toString()));
        QCOMPARE(signRecord(payload, QByteArray(32, '\x11')), signature);
        QVERIFY(verifyRecord(payload, signature, key));
        QVERIFY(!verifyRecord(payload + ' ', signature, key));

        const auto signedFields = QJsonDocument::fromJson(payload).object();
        const Identity identity{ signedFields.value("packId").toString(), signedFields.value("generation").toInteger(),
                                 signedFields.value("revision").toInteger() };
        const auto readKey = decode(invite.value("readKey").toString());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto zip = temp.filePath("fixture.zip");
        QVERIFY(decryptAsset(assetFile, zip, readKey, identity));
        QCOMPARE(read(zip).left(4), QByteArray("PK\x03\x04"));

        // Take the streaming path through several chunks as well as opening the small fixture.
        const QByteArray snapshot = read(zip) + QByteArray(128 * 1024, 'z');
        QFile snapshotFile(temp.filePath("snapshot.bin"));
        QVERIFY(snapshotFile.open(QIODevice::WriteOnly));
        QCOMPARE(snapshotFile.write(snapshot), snapshot.size());
        snapshotFile.close();
        const auto encrypted = temp.filePath("repacked.clpk");
        const auto encryptedAgain = temp.filePath("repacked-again.clpk");
        QVERIFY(encryptAsset(snapshotFile.fileName(), encrypted, readKey, identity));
        QVERIFY(encryptAsset(snapshotFile.fileName(), encryptedAgain, readKey, identity));
        QVERIFY(read(encrypted).left(49) != read(encryptedAgain).left(49));
        const auto recovered = temp.filePath("recovered.bin");
        QVERIFY(decryptAsset(encrypted, recovered, readKey, identity));
        QCOMPARE(read(recovered), snapshot);

        const auto rejected = temp.filePath("rejected.zip");
        auto wrongRevision = identity;
        ++wrongRevision.revision;
        QVERIFY(!decryptAsset(encrypted, rejected, readKey, wrongRevision));
        QVERIFY(!decryptAsset(encrypted, rejected, QByteArray(32, '\0'), identity));
        QVERIFY(!QFile::exists(rejected));
        auto corrupt = read(encrypted);
        corrupt[49] ^= 1;
        QFile tampered(temp.filePath("tampered.clpk"));
        QVERIFY(tampered.open(QIODevice::WriteOnly));
        QCOMPARE(tampered.write(corrupt), corrupt.size());
        tampered.close();
        QVERIFY(!decryptAsset(tampered.fileName(), rejected, readKey, identity));
        QVERIFY(!QFile::exists(rejected));
    }
};

QTEST_GUILESS_MAIN(PackReleaseCryptoTest)
#include "PackReleaseCrypto_test.moc"
