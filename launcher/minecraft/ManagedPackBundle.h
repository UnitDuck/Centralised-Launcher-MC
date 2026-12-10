// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QList>
#include <QJsonObject>
#include <QString>
#include <QUrl>

class BaseInstance;

namespace ManagedPack {
inline constexpr qint64 MaxBundleSize = 512LL * 1024 * 1024;
inline constexpr qint64 MaxExpandedSize = 2 * MaxBundleSize;
inline constexpr qsizetype MaxFiles = 1024;

struct File {
    QString path;
    qint64 size;
    QByteArray sha256;
    QUrl url;
};

struct Bundle {
    QString minecraft;
    QString fabricLoader;
    QJsonObject manifest;
    QList<File> downloads;
    QString error;
};

bool validPath(const QString& path);
bool validServer(const QString& address);
bool isVisualPackPath(const QString& path);
bool supportedDownload(const QUrl& url, const QString& path);
bool supportedDownloadRedirect(const QUrl& source, const QUrl& target, const QString& path);
QJsonObject parseProtocolObject(const QByteArray& bytes);
Bundle prepareBundle(const QString& archivePath, const QString& payloadPath);
QString buildSnapshot(const QString& gameRoot, const QJsonObject& manifest, const QString& destination);
QString rebuildSnapshot(const QString& snapshot, const QString& destination, const QString& packId, qint64 generation, qint64 revision);
bool writeLocalState(const QString& instanceRoot, const QJsonObject& manifest, const QJsonObject& seededServer);
QJsonObject readLocalState(const QString& instanceRoot);
QStringList extraMods(const QString& gameRoot, const QJsonObject& state);
QPair<int, int> effectiveRam(BaseInstance* instance);
bool holdExtraMods(const QString& instanceRoot, const QString& gameRoot, const QStringList& mods);
QString prepareUpdatedCopy(const QString& sourceRoot, const QString& stagingRoot, const QString& payloadPath, const QJsonObject& manifest);
}  // namespace ManagedPack
