// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QJsonObject>
#include <memory>

class QNetworkAccessManager;
class QTemporaryDir;

namespace PackPublisher {
struct Request {
    QString repository;
    QString packId;
    qint64 generation = 1;
    QString instanceRoot;
    QString gameRoot;
    QJsonObject manifest;
    bool rotateInvite = false;
    QString backupSnapshot = {};
    qint64 workingToRestore = 0;
};

struct Result {
    QString error;
    QString invite;
    qint64 revision = 0;
    QString payloadSha256;
};

QJsonObject readBinding(const QString& instanceRoot);
struct Backup {
    QString error;
    QString snapshot;
    std::shared_ptr<QTemporaryDir> staging;
};

qint64 workingRevision(const QString& instanceRoot);
QString markWorking(const QString& instanceRoot, qint64 expectedRevision);
QString markWorkingWithNetwork(QNetworkAccessManager& network, const QString& instanceRoot, qint64 expectedRevision,
                               const QByteArray& keys);
Backup openWorking(const QString& instanceRoot);
Backup openWorkingWithKeys(const QString& instanceRoot, const QByteArray& signingSeed, const QByteArray& readKey);
Result restoreWorking(const QString& instanceRoot, qint64 expectedRevision);
Result publish(Request request);

// The HTTP workflow accepts an injected manager so tests can exercise GitHub responses locally.
Result publishRevision(QNetworkAccessManager& network,
                       const Request& request,
                       const QByteArray& token,
                       const QByteArray& keys,
                       qint64 previousRevision,
                       const QString& previousPayloadSha256,
                       bool recovering = false,
                       const QByteArray& replacementKey = {});
}
