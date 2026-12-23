// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <QWidget>

#include "minecraft/PackSubscription.h"
#include "ui/pages/BasePage.h"

class NewInstanceDialog;
class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;

class SubscribePage : public QWidget, public BasePage {
    Q_OBJECT

   public:
    explicit SubscribePage(NewInstanceDialog* dialog);
    QString id() const override { return "subscribe"; }
    QString displayName() const override { return tr("Subscribe to instance"); }
    QIcon icon() const override;
    void openedImpl() override;

   private:
    void resetPreview();
    void checkInvite();

    NewInstanceDialog* m_dialog;
    QLineEdit* m_code;
    QPushButton* m_check;
    QLabel* m_details;
    QCheckBox* m_trust;
    QPushButton* m_existing;
    QString m_existingId;
    bool m_reconnect = false;
    PackSubscription::Preview m_preview;
    bool m_checking = false;
};
