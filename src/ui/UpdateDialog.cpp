#include "ui/UpdateDialog.h"

#include "core/ReleaseUpdate.h"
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
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>

namespace xsync {
namespace {

constexpr auto releasesUrl = "https://github.com/yqwu905/xsync/releases/";
constexpr auto latestUrl = "https://api.github.com/repos/yqwu905/xsync/releases/latest";
constexpr qsizetype maxReleaseBytes = 1024 * 1024;

QString text(const char* source) {
    return QCoreApplication::translate("xsync", source);
}

QString installMode() {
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

class UpdateDialog final : public QDialog {
public:
    UpdateDialog(TransferManager& transfers, QWidget* parent)
        : QDialog(parent), transfers_(transfers), installMode_(installMode()) {
        setWindowTitle(text("Check for Updates"));
        resize(520, 340);

        auto* layout = new QVBoxLayout(this);
        status_ = new QLabel(this);
        status_->setTextFormat(Qt::PlainText);
        status_->setWordWrap(true);
        layout->addWidget(status_);
        notes_ = new QTextEdit(this);
        notes_->setReadOnly(true);
        notes_->hide();
        layout->addWidget(notes_, 1);
        progress_ = new QProgressBar(this);
        progress_->setRange(0, 100);
        progress_->hide();
        layout->addWidget(progress_);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
        action_ = buttons->addButton(text("Download and Install"), QDialogButtonBox::ActionRole);
        action_->hide();
        auto* releasePage = buttons->addButton(text("Open Release Page"), QDialogButtonBox::ActionRole);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(releasePage, &QPushButton::clicked, this, [this]() {
            const auto url = release_ ? QString::fromLatin1(releasesUrl) + "tag/" + release_->tag
                                      : QString::fromLatin1(releasesUrl) + "latest";
            QDesktopServices::openUrl(QUrl(url));
        });
        connect(action_, &QPushButton::clicked, this, [this]() {
            if (canInstall()) downloadInstaller();
            else if (release_ && release_->portable.url.isValid())
                QDesktopServices::openUrl(release_->portable.url);
        });

        idleTimer_.setInterval(500);
        connect(&idleTimer_, &QTimer::timeout, this, &UpdateDialog::installWhenIdle);
        checkLatest();
    }

    ~UpdateDialog() override {
        if (reply_) {
            reply_->disconnect(this);
            reply_->abort();
        }
    }

    std::optional<PreparedUpdate> takeInstaller() { return std::move(installer_); }

private:
    bool canInstall() const {
        return release_ && !installMode_.isEmpty() && release_->installer.url.isValid() &&
               release_->installer.sha256.size() == 32;
    }

    void checkLatest() {
        status_->setText(text("Checking GitHub for the latest stable release…"));
        auto request = requestFor(QUrl(QLatin1String(latestUrl)));
        request.setRawHeader("Accept", "application/vnd.github+json");
        auto* reply = network_.get(request);
        reply_ = reply;
        reply->setReadBufferSize(maxReleaseBytes + 1);
        connect(reply, &QNetworkReply::readyRead, this, [reply]() {
            if (reply->bytesAvailable() > maxReleaseBytes) reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            reply_.clear();
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                status_->setText(text("Could not check for updates. %1").arg(reply->errorString()));
                return;
            }
            release_ = parseStableRelease(QJsonDocument::fromJson(reply->readAll()).object());
            if (!release_) {
                status_->setText(text("GitHub did not return a valid stable xsync release."));
                return;
            }
            const auto current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
            if (QVersionNumber::compare(release_->version, current) <= 0) {
                status_->setText(text("You are up to date (%1).").arg(QCoreApplication::applicationVersion()));
                return;
            }

            status_->setText(text("xsync %1 is available. You are running %2.")
                                 .arg(release_->tag, QCoreApplication::applicationVersion()));
            notes_->setPlainText(release_->notes);
            notes_->setVisible(!release_->notes.isEmpty());
            if (canInstall()) {
                action_->setText(text("Download and Install"));
                action_->show();
            } else if (installMode_.isEmpty() && release_->portable.url.isValid()) {
                action_->setText(text("Download Portable ZIP"));
                action_->show();
            } else {
                status_->setText(status_->text() + '\n' + text("Open the release page to download this update."));
            }
        });
    }

    void downloadInstaller() {
        auto directory = std::make_unique<QTemporaryDir>(QDir::temp().filePath(QStringLiteral("xsync-update-XXXXXX")));
        if (!directory->isValid()) {
            status_->setText(text("Could not create the update download directory."));
            return;
        }
        const auto path = directory->filePath(QStringLiteral("xsync-windows-x64-setup.exe"));
        auto file = std::make_unique<QSaveFile>(path);
        if (!file->open(QIODevice::WriteOnly)) {
            status_->setText(text("Could not open the update download file. %1").arg(file->errorString()));
            return;
        }
        downloadDirectory_ = std::move(directory);
        downloadFile_ = std::move(file);
        downloaded_ = 0;
        hash_.reset();
        writeError_.clear();
        action_->setEnabled(false);
        progress_->setValue(0);
        progress_->show();
        status_->setText(text("Downloading and checking the Windows installer…"));

        auto* reply = network_.get(requestFor(release_->installer.url));
        reply_ = reply;
        reply->setReadBufferSize(256 * 1024);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
            consumeDownload(reply);
        });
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
                installWhenIdle();
            }
        });
    }

    void consumeDownload(QNetworkReply* reply) {
        if (!writeError_.isEmpty()) return;
        const auto data = reply->readAll();
        if (downloaded_ + data.size() > release_->installer.size) {
            writeError_ = text("The installer exceeded the declared size.");
            reply->abort();
            return;
        }
        if (downloadFile_->write(data) != data.size()) {
            writeError_ = downloadFile_->errorString();
            reply->abort();
            return;
        }
        hash_.addData(data);
        downloaded_ += data.size();
        progress_->setValue(int(downloaded_ * 100 / release_->installer.size));
    }

    void downloadFailed(const QString& reason) {
        downloadFile_.reset();
        downloadDirectory_.reset();
        progress_->hide();
        action_->setEnabled(true);
        status_->setText(text("Could not prepare the update. %1").arg(reason));
    }

    void installWhenIdle() {
        if (transfers_.hasUnfinishedTransfers()) {
            status_->setText(text("The installer is verified. xsync will close and start it when all transfers finish. "
                                  "Resume or cancel any unfinished transfers to continue."));
            if (!idleTimer_.isActive()) idleTimer_.start();
            return;
        }
        idleTimer_.stop();
        accept();
    }

    TransferManager& transfers_;
    const QString installMode_;
    QNetworkAccessManager network_;
    QPointer<QNetworkReply> reply_;
    std::optional<StableRelease> release_;
    std::unique_ptr<QTemporaryDir> downloadDirectory_;
    std::unique_ptr<QSaveFile> downloadFile_;
    QCryptographicHash hash_{QCryptographicHash::Sha256};
    qint64 downloaded_ = 0;
    QString writeError_;
    std::optional<PreparedUpdate> installer_;
    QTimer idleTimer_;
    QLabel* status_ = nullptr;
    QTextEdit* notes_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QPushButton* action_ = nullptr;
};

}  // namespace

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

QDialog* showUpdateDialog(TransferManager& transfers, QWidget* parent,
                          std::function<void(PreparedUpdate)> onReady) {
    auto* dialog = new UpdateDialog(transfers, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    QObject::connect(dialog, &QDialog::accepted, dialog, [dialog, ready = std::move(onReady)]() {
        if (auto installer = dialog->takeInstaller()) ready(std::move(*installer));
    });
    dialog->show();
    return dialog;
}

}  // namespace xsync
