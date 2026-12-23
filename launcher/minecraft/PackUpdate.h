// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QJsonObject>

namespace PackUpdate {
bool rememberGameProcess(const QString& instanceRoot, qint64 pid);
void forgetGameProcess(const QString& instanceRoot);
bool gameProcessMayBeRunning(const QString& instanceRoot);

// Call while holding the subscription lock with Minecraft closed.
QString recover(const QString& instanceRoot, const QString& gameRoot);
QJsonObject installedInventory(const QString& instanceRoot);
bool installedUsable(const QString& instanceRoot, const QString& gameRoot);
bool hasPrevious(const QString& instanceRoot);
QString restorePrevious(const QString& instanceRoot, const QString& gameRoot);
QString unsubscribe(const QString& instanceRoot, const QString& gameRoot);
QString install(const QString& instanceRoot, const QString& gameRoot, const QString& payloadPath,
                const QJsonObject& manifest, QJsonObject subscription);
}
