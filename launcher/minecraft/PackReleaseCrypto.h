// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QByteArray>
#include <QString>

namespace PackReleaseCrypto {
struct Identity {
    QString packId;
    qint64 generation;
    qint64 revision;
};

QByteArray randomKey();
QByteArray publicKey(const QByteArray& seed);
QByteArray signRecord(const QByteArray& payload, const QByteArray& seed);
bool verifyRecord(const QByteArray& payload, const QByteArray& signature, const QByteArray& publicKey);

// Destinations must be fresh paths inside private staging. Publish only the encrypted output.
bool encryptAsset(const QString& snapshot, const QString& destination, const QByteArray& readKey, const Identity& identity);
bool decryptAsset(const QString& asset, const QString& destination, const QByteArray& readKey, const Identity& identity);
}
