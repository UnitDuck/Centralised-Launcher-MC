// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QJsonObject>
#include <QWidget>

#include "ui/pages/BasePage.h"

class MinecraftInstance;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSpinBox;
class QTableWidget;
namespace PackPublisher { struct Result; }

class PackExportPreviewPage : public QWidget, public BasePage {
    Q_OBJECT

   public:
    explicit PackExportPreviewPage(MinecraftInstance* instance);
    QString displayName() const override { return tr("Export Preview"); }
    QIcon icon() const override { return QIcon::fromTheme("export"); }
    QString id() const override { return "pack-export-preview"; }
    void openedImpl() override;

   private:
    void choosePreviousManifest();
    void refreshPreview();
    void saveSnapshot();
    void publishUpdate();
    void showPackHistory();
    void showPublishResult(const PackPublisher::Result& result);
    void setSnapshotReady(bool ready);

    MinecraftInstance* m_instance;
    QComboBox* m_savedServers;
    QLineEdit* m_serverName;
    QLineEdit* m_serverAddress;
    QComboBox* m_loginMode;
    QSpinBox* m_ram;
    QListWidget* m_configs;
    QLabel* m_versions;
    QLabel* m_status;
    QPushButton* m_previousButton;
    QPushButton* m_refresh;
    QPushButton* m_snapshotButton;
    QPushButton* m_publishButton = nullptr;
    QTableWidget* m_files;
    QJsonObject m_previous;
    QJsonObject m_snapshot;
    bool m_initialized = false;
    bool m_loading = false;
    bool m_refreshPending = false;
    bool m_publishing = false;
};
