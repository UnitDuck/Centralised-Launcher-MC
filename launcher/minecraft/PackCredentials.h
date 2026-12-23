// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QByteArray>
#include <QString>

namespace PackCredentials {
enum class Status { Ok, Missing, Error };

Status read(const QString& entry, QByteArray& value);
Status write(const QString& entry, const QByteArray& value);
QString recoveryEntry(const QString& packId, qint64 generation);
QByteArray decodeKey(const QString& input);
bool validRepository(const QString& repository);
bool validToken(const QString& token);
}
