// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QJsonObject>
#include <memory>

class QNetworkAccessManager;
class QTemporaryDir;
class BaseInstance;
class InstanceList;

namespace PackSubscription {
struct Preview {
    QString error;
    QString snapshot;
    QJsonObject manifest;
    QJsonObject state;
    QByteArray readKey;
    std::shared_ptr<QTemporaryDir> staging;
};

Preview preview(const QString& code);
Preview previewWithNetwork(QNetworkAccessManager& network, const QString& code);
Preview checkUpdate(const QString& instanceRoot);
Preview checkUpdateWithNetwork(QNetworkAccessManager& network, const QString& instanceRoot, const QByteArray& readKey);
QJsonObject readState(const QString& instanceRoot);
enum class Connection { Conflict, Existing, Replacement };
Connection connection(const QJsonObject& current, const QJsonObject& reviewed);
bool reconnect(const Preview& preview, const QString& instanceRoot);
bool installState(const Preview& preview, const QJsonObject& localPack, const QString& instanceRoot);
BaseInstance* existingInstance(const InstanceList& instances, const QJsonObject& subscription);
}
