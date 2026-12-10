#include "ui/UpdateDialog.h"

#include "core/TransferManager.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QStatusBar>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>
#include <chrono>
#include <utility>

namespace xsync {
namespace {

constexpr auto releasesUrl = "https://github.com/yqwu905/xsync/releases/";
constexpr auto latestUrl = "https://api.github.com/repos/yqwu905/xsync/releases/latest";
constexpr qsizetype maxReleaseBytes = 1024 * 1024;

QString text(const char* source) {
    return QCoreApplication::translate("xsync", source);
}

QString registeredInstallMode() {
#ifdef Q_OS_WIN
    const auto executable = QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath();
    if (executable.isEmpty()) return {};
    const auto uninstallKey = QStringLiteral(
        "\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{7B6F5C42-9E12-4F4A-A3B9-98C47E19F510}_is1");
    for (const auto& hive : {QStringLiteral("HKEY_CURRENT_USER"), QStringLiteral("HKEY_LOCAL_MACHINE")}) {
        const QSettings install(hive + uninstallKey, QSettings::Registry64Format);
        const auto location = install.value(QStringLiteral("InstallLocation")).toString();
        if (location.isEmpty()) continue;
        const auto registeredExe = QFileInfo(QDir(location).filePath(QStringLiteral("xsync.exe"))).canonicalFilePath();
        if (registeredExe.compare(executable, Qt::CaseInsensitive) == 0) {
            return hive == QLatin1String("HKEY_CURRENT_USER") ? QStringLiteral("/CURRENTUSER")
                                                             : QStringLiteral("/ALLUSERS");
        }
    }
#endif
    return {};
}

QNetworkRequest requestFor(const QUrl& url) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QStringLiteral("xsync/%1").arg(QCoreApplication::applicationVersion()));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setMaximumRedirectsAllowed(5);
    request.setTransferTimeout(30000);
    return request;
}

}  // namespace

UpdateManager::UpdateManager(TransferManager& transfers)
    : UpdateManager(transfers, registeredInstallMode(), std::make_unique<QNetworkAccessManager>()) {}

UpdateManager::UpdateManager(TransferManager& transfers, QString installMode,
                             std::unique_ptr<QNetworkAccessManager> network)
    : transfers_(transfers), installMode_(std::move(installMode)), network_(std::move(network)) {
    checkTimer_.setInterval(std::chrono::hours(6));
    connect(&checkTimer_, &QTimer::timeout, this, &UpdateManager::checkLatest);
    idleTimer_.setInterval(500);
    connect(&idleTimer_, &QTimer::timeout, this, &UpdateManager::installWhenIdle);
}

UpdateManager::~UpdateManager() {
    if (reply_) {
        reply_->disconnect(this);
        reply_->abort();
    }
}

void UpdateManager::startPeriodicChecks() {
    QTimer::singleShot(std::chrono::seconds(5), this, &UpdateManager::checkLatest);
    checkTimer_.start();
}

void UpdateManager::attachWindow(QMainWindow* window) {
    auto* button = new QPushButton(window);
    window->statusBar()->addPermanentWidget(button);
    const auto refresh = [this, button]() {
        button->setVisible(release_.has_value());
        if (!release_) return;
        if (waitingToInstall_) {
            button->setText(text("Update waiting for transfers"));
        } else if (installer_) {
            button->setText(text("Install xsync %1").arg(release_->tag));
        } else if (downloadFile_) {
            button->setText(text("Downloading update… %1%").arg(downloaded_ * 100 / release_->installer.size));
        } else {
            button->setText(text("Update available (%1)").arg(release_->tag));
        }
    };
    connect(this, &UpdateManager::changed, button, refresh);
    connect(button, &QPushButton::clicked, window, [this, window]() {
        if (installer_ && !waitingToInstall_) {
            requestInstall();
            if (transfers_.hasUnfinishedTransfers()) showDialog(window);
        } else {
            showDialog(window);
        }
    });
    refresh();
}

void UpdateManager::showDialog(QWidget* parent) {
    if (dialog_) {
        dialog_->show();
        dialog_->raise();
        dialog_->activateWindow();
        return;
    }

    auto* dialog = new QDialog(parent);
    dialog_ = dialog;
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(text("Check for Updates"));
    dialog->resize(520, 340);

    auto* layout = new QVBoxLayout(dialog);
    auto* status = new QLabel(dialog);
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(status);
    auto* notes = new QTextEdit(dialog);
    notes->setReadOnly(true);
    layout->addWidget(notes, 1);
    auto* progress = new QProgressBar(dialog);
    progress->setRange(0, 100);
    layout->addWidget(progress);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    auto* action = buttons->addButton(text("Install Update"), QDialogButtonBox::ActionRole);
    auto* releasePage = buttons->addButton(text("Open Release Page"), QDialogButtonBox::ActionRole);
    layout->addWidget(buttons);

    connect(dialog, &QDialog::finished, this, [this]() { dialog_.clear(); });
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(releasePage, &QPushButton::clicked, dialog, [this]() {
        const auto url = release_ ? QString::fromLatin1(releasesUrl) + "tag/" + release_->tag
                                  : QString::fromLatin1(releasesUrl) + "latest";
        QDesktopServices::openUrl(QUrl(url));
    });
    connect(action, &QPushButton::clicked, dialog, [this]() {
        if (waitingToInstall_) {
            waitingToInstall_ = false;
            idleTimer_.stop();
            emit changed();
        } else if (installer_) {
            requestInstall();
        } else if (canInstall()) {
            downloadInstaller();
        } else if (release_ && installMode_.isEmpty() && release_->portable.url.isValid()) {
            QDesktopServices::openUrl(release_->portable.url);
        }
    });

    auto refresh = [this, status, notes, progress, action, shownNotes = QString{}]() mutable {
        const bool downloading = bool(downloadFile_);
        progress->setVisible(downloading);
        if (downloading) progress->setValue(int(downloaded_ * 100 / release_->installer.size));
        const auto releaseNotes = release_ ? release_->notes : QString{};
        if (shownNotes != releaseNotes) {
            shownNotes = releaseNotes;
            notes->setPlainText(shownNotes);
        }
        notes->setVisible(!shownNotes.isEmpty());
        const bool portable = release_ && installMode_.isEmpty() && release_->portable.url.isValid();
        action->setVisible(!downloading && (canInstall() || portable));
        action->setEnabled(!checking_ || installer_ || portable);
        if (waitingToInstall_) action->setText(text("Cancel Scheduled Installation"));
        else if (installer_) action->setText(text("Install Update"));
        else if (canInstall()) action->setText(text("Retry Download"));
        else if (portable) action->setText(text("Download Portable ZIP"));

        if (waitingToInstall_) {
            status->setText(text("The installer is verified. xsync will close and start it when all transfers finish. "
                                 "Resume or cancel any unfinished transfers to continue."));
        } else if (installer_) {
            status->setText(text("xsync %1 is ready to install. xsync will close to run the installer.").arg(release_->tag));
        } else if (downloading) {
            status->setText(text("Downloading and checking the Windows installer…"));
        } else if (checking_) {
            status->setText(text("Checking GitHub for the latest stable release…"));
        } else if (!error_.isEmpty()) {
            status->setText(error_);
        } else if (release_) {
            auto available = text("xsync %1 is available. You are running %2.")
                                 .arg(release_->tag, QCoreApplication::applicationVersion());
            if (!portable) available += '\n' + text("Open the release page to download this update.");
            status->setText(available);
        } else {
            status->setText(text("You are up to date (%1).").arg(QCoreApplication::applicationVersion()));
        }
    };
    if (!release_) checkLatest();
    refresh();
    connect(this, &UpdateManager::changed, dialog, std::move(refresh));
    dialog->show();
}

bool UpdateManager::canInstall() const {
    return release_ && !installMode_.isEmpty() && release_->installer.url.isValid() &&
           release_->installer.sha256.size() == 32;
}

void UpdateManager::checkLatest() {
    if (reply_ || waitingToInstall_) return;
    checking_ = true;
    auto request = requestFor(QUrl(QLatin1String(latestUrl)));
    request.setRawHeader("Accept", "application/vnd.github+json");
    auto* reply = network_->get(request);
    reply_ = reply;
    reply->setReadBufferSize(maxReleaseBytes + 1);
    connect(reply, &QNetworkReply::readyRead, this, [reply]() {
        if (reply->bytesAvailable() > maxReleaseBytes) reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply_.clear();
        checking_ = false;
        reply->deleteLater();
        if (waitingToInstall_) {
            emit changed();
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            error_ = text("Could not check for updates. %1").arg(reply->errorString());
            emit changed();
            return;
        }

        auto latest = parseStableRelease(QJsonDocument::fromJson(reply->readAll()).object());
        if (!latest) {
            error_ = text("GitHub did not return a valid stable xsync release.");
            emit changed();
            return;
        }

        error_.clear();
        const auto current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
        if (QVersionNumber::compare(latest->version, current) <= 0) {
            release_.reset();
            installer_.reset();
        } else {
            if (!release_ || latest->tag != release_->tag || latest->installer.sha256 != release_->installer.sha256 ||
                latest->installer.size != release_->installer.size || latest->installer.url != release_->installer.url) {
                installer_.reset();
            }
            release_ = std::move(latest);
            if (canInstall() && !installer_) {
                downloadInstaller();
                return;
            }
        }
        emit changed();
    });
    emit changed();
}

void UpdateManager::downloadInstaller() {
    if (reply_) return;
    auto directory = std::make_unique<QTemporaryDir>(QDir::temp().filePath(QStringLiteral("xsync-update-XXXXXX")));
    if (!directory->isValid()) {
        downloadFailed(text("Could not create the update download directory."));
        return;
    }
    const auto path = directory->filePath(QStringLiteral("xsync-windows-x64-setup.exe"));
    auto file = std::make_unique<QSaveFile>(path);
    if (!file->open(QIODevice::WriteOnly)) {
        downloadFailed(text("Could not open the update download file. %1").arg(file->errorString()));
        return;
    }
    downloadDirectory_ = std::move(directory);
    downloadFile_ = std::move(file);
    downloaded_ = 0;
    hash_.reset();
    error_.clear();
    writeError_.clear();

    auto* reply = network_->get(requestFor(release_->installer.url));
    reply_ = reply;
    reply->setReadBufferSize(256 * 1024);
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() { consumeDownload(reply); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, path]() {
        reply_.clear();
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError && writeError_.isEmpty()) consumeDownload(reply);
        if (!writeError_.isEmpty()) {
            downloadFailed(writeError_);
        } else if (reply->error() != QNetworkReply::NoError) {
            downloadFailed(reply->errorString());
        } else if (downloaded_ != release_->installer.size || hash_.result() != release_->installer.sha256) {
            downloadFailed(text("The installer size or SHA-256 checksum did not match the release."));
        } else if (!downloadFile_->commit()) {
            downloadFailed(downloadFile_->errorString());
        } else {
            downloadFile_.reset();
            installer_.emplace(PreparedUpdate{std::move(downloadDirectory_), path, {installMode_},
                                               release_->installer.sha256});
            emit changed();
        }
    });
    emit changed();
}

void UpdateManager::consumeDownload(QNetworkReply* reply) {
    if (!writeError_.isEmpty()) return;
    const auto data = reply->readAll();
    if (data.isEmpty()) return;
    if (downloaded_ + data.size() > release_->installer.size) {
        writeError_ = text("The installer exceeded the declared size.");
        if (!reply->isFinished()) reply->abort();
        return;
    }
    if (downloadFile_->write(data) != data.size()) {
        writeError_ = downloadFile_->errorString();
        if (!reply->isFinished()) reply->abort();
        return;
    }
    hash_.addData(data);
    const auto size = release_->installer.size;
    const auto previousProgress = downloaded_ * 100 / size;
    downloaded_ += data.size();
    if (downloaded_ * 100 / size != previousProgress) emit changed();
}

void UpdateManager::downloadFailed(const QString& reason) {
    downloadFile_.reset();
    downloadDirectory_.reset();
    error_ = text("Could not prepare the update. %1").arg(reason);
    emit changed();
}

void UpdateManager::requestInstall() {
    waitingToInstall_ = true;
    idleTimer_.start();
    emit changed();
    QTimer::singleShot(0, this, &UpdateManager::installWhenIdle);
}

void UpdateManager::installWhenIdle() {
    if (!waitingToInstall_ || transfers_.hasUnfinishedTransfers()) return;
    idleTimer_.stop();
    waitingToInstall_ = false;
    emit readyToQuit();
    emit changed();
}

std::optional<PreparedUpdate> UpdateManager::takeInstaller() {
    return std::exchange(installer_, std::nullopt);
}

bool PreparedUpdate::startInstaller() {
    QFile file(filePath);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) || hash.result() != expectedDigest) return false;
    file.close();
    if (!QProcess::startDetached(filePath, arguments, directory->path())) return false;
    // The installer still uses this file after xsync exits. Leave it in the OS temp area.
    directory->setAutoRemove(false);
    return true;
}

}  // namespace xsync
