#pragma once

#include "core/ReleaseUpdate.h"

#include <QCryptographicHash>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <memory>
#include <optional>

class QDialog;
class QMainWindow;
class QNetworkAccessManager;
class QNetworkReply;
class QSaveFile;

namespace xsync {

class TransferManager;

struct PreparedUpdate {
    std::unique_ptr<QTemporaryDir> directory;
    QString filePath;
    QStringList arguments;
    QByteArray expectedDigest;

    bool startInstaller();
};

class UpdateManager final : public QObject {
    Q_OBJECT
public:
    explicit UpdateManager(TransferManager& transfers);
    UpdateManager(TransferManager& transfers, QString installMode,
                  std::unique_ptr<QNetworkAccessManager> network);
    ~UpdateManager() override;

    void startPeriodicChecks();
    void attachWindow(QMainWindow* window);
    void showDialog(QWidget* parent);
    void checkLatest();
    std::optional<PreparedUpdate> takeInstaller();

signals:
    void changed();
    void readyToQuit();

private:
    bool canInstall() const;
    void downloadInstaller();
    void consumeDownload(QNetworkReply* reply);
    void downloadFailed(const QString& reason);
    void requestInstall();
    void installWhenIdle();

    TransferManager& transfers_;
    const QString installMode_;
    std::unique_ptr<QNetworkAccessManager> network_;
    QPointer<QNetworkReply> reply_;
    QPointer<QDialog> dialog_;
    std::optional<StableRelease> release_;
    std::optional<PreparedUpdate> installer_;
    std::unique_ptr<QTemporaryDir> downloadDirectory_;
    std::unique_ptr<QSaveFile> downloadFile_;
    QCryptographicHash hash_{QCryptographicHash::Sha256};
    QTimer checkTimer_;
    QTimer idleTimer_;
    qint64 downloaded_ = 0;
    bool checking_ = false;
    bool waitingToInstall_ = false;
    QString error_;
    QString writeError_;
};

}  // namespace xsync
