#pragma once

#include <QJsonObject>
#include <QLocalServer>
#include <QLockFile>
#include <QPointer>
#include <QSet>
#include <QSystemTrayIcon>
#include <functional>

class QMessageBox;
class QWidget;

namespace xsync {

class SessionStore;
class TransferManager;
struct TransferTask;

int runMcpStdio();
QString mcpGuide();

class McpServer final : public QObject {
    Q_OBJECT
public:
    McpServer(SessionStore& sessions, TransferManager& transfers, QWidget* dialogParent,
              std::function<void(bool batch, uint64_t id)> showTransfer);

    ~McpServer() override;
    bool listen();
    void stop();
    bool isListening() const { return server_.isListening(); }
    QString errorString() const { return error_; }

private:
    void dispatch(QLocalSocket* socket, const QJsonObject& request);
    void confirmTransfer(QLocalSocket* socket, const QJsonObject& args);
    void enqueue(QLocalSocket* socket, TransferTask task, const QString& localPath);
    void notify(const QString& key, bool batch, uint64_t id, const QString& name, bool failed);
    void showNotification(const QString& title, const QString& text, QSystemTrayIcon::MessageIcon icon,
                          std::function<void()> onClick);

    SessionStore& sessions_;
    TransferManager& transfers_;
    QPointer<QWidget> dialogParent_;
    std::function<void(bool, uint64_t)> showTransfer_;
    QLockFile lock_;
    QLocalServer server_;
    QString error_;
    QSet<QString> jobs_;
    QSet<QString> pendingNotifications_;
    const QString epoch_;
    QPointer<QMessageBox> pendingApproval_;
};

}  // namespace xsync
