// SPDX-License-Identifier: GPL-3.0-only

#include "SubscribePage.h"

#include <QCheckBox>
#include <QCryptographicHash>
#include <QFutureWatcher>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include "Application.h"
#include "InstanceList.h"
#include "minecraft/LocalPackImportTask.h"
#include "ui/dialogs/NewInstanceDialog.h"

QIcon SubscribePage::icon() const
{
    return APPLICATION->logo();
}

SubscribePage::SubscribePage(NewInstanceDialog* dialog) : QWidget(dialog), m_dialog(dialog)
{
    auto* layout = new QVBoxLayout(this);
    auto* label = new QLabel(tr("&Invite code"), this);
    m_code = new QLineEdit(this);
    m_code->setMaxLength(2048);
    m_code->setEchoMode(QLineEdit::Password);
    m_code->setPlaceholderText(tr("Paste the invite from your server admin"));
    label->setBuddy(m_code);
    layout->addWidget(label);
    layout->addWidget(m_code);
    m_check = new QPushButton(tr("Check invite"), this);
    m_check->setAutoDefault(false);
    layout->addWidget(m_check);
    m_details = new QLabel(this);
    m_details->setWordWrap(true);
    m_details->setTextFormat(Qt::PlainText);
    m_details->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    layout->addWidget(m_details);
    m_trust = new QCheckBox(tr("I trust this publisher to provide mods that will run on my computer."), this);
    m_trust->hide();
    layout->addWidget(m_trust);
    m_existing = new QPushButton(tr("Select existing instance"), this);
    m_existing->setAutoDefault(false);
    m_existing->hide();
    layout->addWidget(m_existing);
    layout->addStretch();

    connect(m_code, &QLineEdit::textChanged, this, [this] {
        if (isOpened)
            resetPreview();
    });
    connect(m_check, &QPushButton::clicked, this, &SubscribePage::checkInvite);
    connect(m_code, &QLineEdit::returnPressed, this, [this] {
        if (m_check->isEnabled())
            checkInvite();
    });
    connect(m_trust, &QCheckBox::toggled, this, [this](bool trusted) {
        if (!isOpened)
            return;
        const auto name = m_preview.manifest.value("name").toString();
        m_dialog->setSuggestedPack(name, trusted && m_preview.staging ? new LocalPackImportTask(m_preview) : nullptr);
    });
    connect(m_existing, &QPushButton::clicked, this, [this] {
        const auto id = m_existingId;
        auto* instance = APPLICATION->instances()->getInstanceById(id);
        if (!instance || (m_reconnect && !PackSubscription::reconnect(m_preview, instance->instanceRoot()))) {
            m_details->setText(tr("Could not reconnect the instance. Check the invite again and retry."));
            m_existing->hide();
            return;
        }
        m_dialog->reject();
        emit APPLICATION->instances()->instanceSelectRequest(id);
    });
}

void SubscribePage::openedImpl()
{
    resetPreview();
    m_code->setFocus();
}

void SubscribePage::resetPreview()
{
    m_dialog->setInviteVerified(false);
    m_preview = {};
    m_existingId.clear();
    m_reconnect = false;
    m_trust->setChecked(false);
    m_trust->hide();
    m_existing->hide();
    m_details->clear();
    m_check->setEnabled(!m_checking && !m_code->text().isEmpty());
    m_dialog->setSuggestedPack();
}

void SubscribePage::checkInvite()
{
    if (m_checking || !isOpened)
        return;
    const auto code = m_code->text();
    m_code->clear();
    resetPreview();
    m_checking = true;
    m_check->setEnabled(false);
    m_code->setEnabled(false);
    m_details->setText(tr("Checking the signed release and downloading the encrypted pack…"));

    auto* watcher = new QFutureWatcher<PackSubscription::Preview>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const auto result = watcher->result();
        watcher->deleteLater();
        m_checking = false;
        m_code->setEnabled(true);
        if (!isOpened)
            return;
        if (!result.error.isEmpty()) {
            m_details->setText(result.error);
            m_code->setFocus();
            return;
        }
        if (auto* existing = PackSubscription::existingInstance(*APPLICATION->instances(), result.state)) {
            const auto current = PackSubscription::readState(existing->instanceRoot());
            const auto connection = PackSubscription::connection(current, result.state);
            if (connection == PackSubscription::Connection::Conflict) {
                m_details->setText(tr("The release conflicts with this instance's saved subscription or is older than its saved revision."));
                return;
            }
            m_existingId = existing->id();
            m_reconnect = connection == PackSubscription::Connection::Replacement;
            if (m_reconnect)
                m_preview = result;
            m_existing->setText(m_reconnect ? tr("Reconnect existing instance") : tr("Select existing instance"));
            m_details->setText(m_reconnect ? tr("A replacement invite was verified for %1. Reconnect to keep this instance subscribed.")
                                                 .arg(existing->name())
                                           : tr("Already subscribed as %1.").arg(existing->name()));
            m_existing->show();
            return;
        }

        m_preview = result;
        const auto& manifest = m_preview.manifest;
        const auto server = manifest.value("server").toObject();
        const auto mode = server.value("loginMode").toString();
        const auto login = mode == "username" ? tr("Username only") : (mode == "microsoft" ? tr("Microsoft") : tr("Ely.by"));
        const auto key = QByteArray::fromBase64(m_preview.state.value("publicKey").toString().toLatin1(), QByteArray::Base64UrlEncoding);
        const auto fingerprint = QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex(' ');
        m_details->setText(tr("%1\nMinecraft %2 · Fabric %3 · Revision %4\nServer %5 (%6) · %7\nPublisher %8/%9\nSHA-256 key fingerprint\n%10")
                               .arg(manifest.value("name").toString(), manifest.value("minecraft").toString(),
                                    manifest.value("fabricLoader").toString())
                               .arg(manifest.value("revision").toInteger())
                               .arg(server.value("name").toString(), server.value("address").toString(), login,
                                    m_preview.state.value("owner").toString(), m_preview.state.value("repo").toString(),
                                    QString::fromLatin1(fingerprint)));
        m_trust->show();
        m_dialog->setSuggestedPack(manifest.value("name").toString());
        m_dialog->setInviteVerified(true);
    });
    watcher->setFuture(QtConcurrent::run(PackSubscription::preview, code));
}
