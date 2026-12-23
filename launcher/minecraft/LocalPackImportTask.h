// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include "InstanceTask.h"
#include "ManagedPackBundle.h"
#include "PackSubscription.h"

#include <QCryptographicHash>
#include <QNetworkAccessManager>
#include <QSaveFile>

class QNetworkReply;

class LocalPackImportTask : public InstanceTask {
    Q_OBJECT

   public:
    explicit LocalPackImportTask(QString archivePath, QString sourceRoot = {});
    explicit LocalPackImportTask(PackSubscription::Preview subscription);
    struct UpdateSubscription {};
    LocalPackImportTask(UpdateSubscription, QString instanceRoot, QString gameRoot);
    bool abort() override;

   protected:
    void executeTask() override;

   private:
    void downloadNext();
    void requestDownload(const QUrl& url);
    bool readDownload();
    void createInstance();
    void createUpdatedCopy();

    QString m_archivePath;
    QString m_sourceRoot;
    QString m_payloadPath;
    QString m_updateGameRoot;
    ManagedPack::Bundle m_pack;
    PackSubscription::Preview m_subscription;
    qsizetype m_downloadIndex = 0;
    std::unique_ptr<QNetworkAccessManager> m_downloadNetwork;
    QNetworkReply* m_reply = nullptr;
    std::unique_ptr<QSaveFile> m_file;
    QCryptographicHash m_hash{QCryptographicHash::Sha256};
    qint64 m_bytes = 0;
    bool m_stopped = false;
    Task::Ptr m_creation;
};
