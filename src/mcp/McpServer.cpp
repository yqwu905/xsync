#include "mcp/McpServer.h"

#include "core/SessionStore.h"
#include "core/TransferManager.h"
#include "ui/IconCache.h"

#include <QApplication>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QMainWindow>
#include <QMessageBox>
#include <QStatusBar>
#include <QTimer>
#include <QUuid>
#include <QtConcurrentRun>
#include <algorithm>
#include <cstdio>

#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace xsync {
namespace {

constexpr auto guideUri = "xsync://mcp/guide";
constexpr qsizetype maxMessage = 256 * 1024;
constexpr int approvalTimeoutMs = 120000;

QString socketName() {
    const auto user = QCryptographicHash::hash(QDir::homePath().toUtf8(), QCryptographicHash::Sha256);
    return QStringLiteral("xsync-mcp-") + QString::fromLatin1(user.toHex().left(24));
}

QByteArray encode(const QJsonObject& object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
}

QJsonObject error(const QString& message) {
    return {{QStringLiteral("error"), message}};
}

void reply(QLocalSocket* socket, const QJsonObject& object) {
    if (socket->state() != QLocalSocket::ConnectedState) return;
    socket->write(encode(object));
    socket->disconnectFromServer();
}

QJsonObject callDesktop(const QJsonObject& params) {
    QLocalSocket socket;
    socket.connectToServer(socketName());
    if (!socket.waitForConnected(1500))
        return error(QStringLiteral("In the xsync desktop, open Help > Agent / MCP and start the service under the same user account."));
    socket.write(encode(params));
    while (socket.bytesToWrite() && socket.waitForBytesWritten(1500)) {}
    QByteArray response;
    QElapsedTimer timer;
    timer.start();
    constexpr int timeoutMs = approvalTimeoutMs + 15000;
    while (response.size() < maxMessage) {
        response += socket.read(maxMessage - response.size());
        if (response.endsWith('\n')) {
            const auto document = QJsonDocument::fromJson(response);
            if (document.isObject()) return document.object();
            break;
        }
        if (socket.state() != QLocalSocket::ConnectedState ||
            !socket.waitForReadyRead(std::max(1, timeoutMs - int(timer.elapsed()))) ||
            timer.elapsed() >= timeoutMs) break;
    }
    return error(QStringLiteral("No response from the xsync desktop."));
}

QJsonArray toolList() {
    const QJsonObject stringType{{QStringLiteral("type"), QStringLiteral("string")}};
    const auto tool = [](const QString& name, const QString& description,
                         const QJsonObject& properties, const QJsonArray& required) {
        return QJsonObject{{"name", name}, {"description", description},
                           {"inputSchema", QJsonObject{{"type", "object"}, {"properties", properties},
                                                       {"required", required}, {"additionalProperties", false}}}};
    };
    return {
        tool("list_sessions", "List registered SSH sessions by ID, name and group.", {}, {}),
        tool("submit_transfer", "Upload or download a file or directory. Requires approval in the xsync desktop; existing destination files may be replaced.",
             {{"sessionId", stringType}, {"localPath", stringType}, {"remotePath", stringType},
              {"direction", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"upload", "download"}}}},
              {"sourceKind", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"file", "directory"}}}}},
             {"sessionId", "localPath", "remotePath", "direction", "sourceKind"}),
        tool("transfer_status", "Get status and progress for an MCP transfer.", {{"transferId", stringType}}, {"transferId"}),
        tool("cancel_transfer", "Request cancellation of an MCP transfer.", {{"transferId", stringType}}, {"transferId"})
    };
}

QJsonObject mcpResponse(const QJsonObject& request, bool& initialized) {
    const auto id = request.value("id");
    if (!request.contains("id")) return {};
    QJsonObject response{{"jsonrpc", "2.0"}, {"id", id}};
    const auto method = request.value("method").toString();
    const auto params = request.value("params").toObject();
    QJsonObject result;
    if (request.value("jsonrpc") != QLatin1String("2.0") || method.isEmpty()) {
        response["error"] = QJsonObject{{"code", -32600}, {"message", "Invalid request"}};
        return response;
    }
    if (method == QLatin1String("initialize")) {
        static const QStringList versions{"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
        const auto requested = params.value("protocolVersion").toString();
        result = {{"protocolVersion", versions.contains(requested) ? requested : versions[2]},
                  {"capabilities", QJsonObject{{"tools", QJsonObject{}}, {"resources", QJsonObject{}}}},
                  {"instructions", "Discover tools with tools/list and read xsync://mcp/guide for setup and usage. "
                                   "Start the desktop service from Help > Agent / MCP. Each transfer needs desktop approval; "
                                   "poll transfer_status after it is queued."},
                  {"serverInfo", QJsonObject{{"name", "xsync"}, {"version", QCoreApplication::applicationVersion()}}}};
        initialized = true;
    } else if (method == QLatin1String("ping")) {
        // An empty result acknowledges the ping.
    } else if (!initialized) {
        response["error"] = QJsonObject{{"code", -32002}, {"message", "Server not initialized"}};
        return response;
    } else if (method == QLatin1String("resources/list")) {
        result["resources"] = QJsonArray{QJsonObject{{"uri", guideUri}, {"name", "xsync MCP guide"},
                                                    {"mimeType", "text/markdown"}}};
    } else if (method == QLatin1String("resources/templates/list")) {
        result["resourceTemplates"] = QJsonArray{};
    } else if (method == QLatin1String("resources/read")) {
        if (params.value("uri") != QLatin1String(guideUri)) {
            response["error"] = QJsonObject{{"code", -32002}, {"message", "Resource not found"}};
            return response;
        }
        result["contents"] = QJsonArray{QJsonObject{{"uri", guideUri}, {"mimeType", "text/markdown"},
                                                   {"text", mcpGuide()}}};
    } else if (method == QLatin1String("tools/list")) {
        result["tools"] = toolList();
    } else if (method == QLatin1String("tools/call")) {
        const auto answer = callDesktop(params);
        result = {{"content", QJsonArray{QJsonObject{{"type", "text"},
                     {"text", QString::fromUtf8(QJsonDocument(answer).toJson(QJsonDocument::Compact))}}}},
                  {"isError", answer.contains("error")}};
    } else {
        response["error"] = QJsonObject{{"code", -32601}, {"message", "Method not found"}};
        return response;
    }
    response["result"] = result;
    return response;
}

int readInput(char* buffer, int capacity) {
#ifdef Q_OS_WIN
    DWORD size = 0;
    return ReadFile(GetStdHandle(STD_INPUT_HANDLE), buffer, static_cast<DWORD>(capacity), &size, nullptr)
               ? int(size) : 0;
#else
    return int(::read(STDIN_FILENO, buffer, capacity));
#endif
}

bool writeOutput(const QByteArray& data) {
#ifdef Q_OS_WIN
    DWORD written = 0;
    return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), data.constData(), static_cast<DWORD>(data.size()), &written, nullptr)
           && written == data.size();
#else
    return std::fwrite(data.constData(), 1, data.size(), stdout) == size_t(data.size()) && std::fflush(stdout) == 0;
#endif
}

QString keyFor(bool batch, uint64_t id) {
    return (batch ? QStringLiteral("batch:") : QStringLiteral("task:")) + QString::number(id);
}

QMainWindow* desktopWindow(QWidget* preferred) {
    if (auto* active = qobject_cast<QMainWindow*>(QApplication::activeWindow())) return active;
    if (auto* window = qobject_cast<QMainWindow*>(preferred); window && window->isVisible()) return window;
    for (auto* widget : QApplication::topLevelWidgets()) {
        if (auto* window = qobject_cast<QMainWindow*>(widget); window && window->isVisible()) return window;
    }
    return nullptr;
}

void flashApproval(QWidget* window, bool flashing) {
#ifdef Q_OS_WIN
    FLASHWINFO flash{sizeof(FLASHWINFO), reinterpret_cast<HWND>(window->winId()),
                     static_cast<DWORD>(flashing ? FLASHW_TRAY | FLASHW_TIMERNOFG : FLASHW_STOP), 0, 0};
    FlashWindowEx(&flash);
#else
    if (flashing) QApplication::alert(window, 5000);
#endif
}

void focusApproval(QMessageBox* prompt) {
    if (!prompt || !prompt->isVisible()) return;
    if (auto* owner = prompt->parentWidget(); owner && owner->isMinimized()) {
        owner->setWindowState(owner->windowState() & ~Qt::WindowMinimized);
        owner->show();
    }
    prompt->raise();
    prompt->activateWindow();
}

QString statusName(TransferStatus status) {
    switch (status) {
        case TransferStatus::Queued: return "queued";
        case TransferStatus::Negotiating: return "negotiating";
        case TransferStatus::Running: return "running";
        case TransferStatus::Completed: return "completed";
        case TransferStatus::Failed: return "failed";
        case TransferStatus::Canceled: return "canceled";
        case TransferStatus::Paused: return "paused";
        case TransferStatus::Scanning: return "scanning";
    }
    return "unknown";
}

template<class Entry>
QJsonObject progress(const Entry& entry) {
    return {{"status", statusName(entry.status)}, {"progressPercent", entry.progressPercent},
            {"transferredBytes", QString::number(entry.transferredBytes)},
            {"totalBytes", QString::number(entry.totalBytes)}, {"bytesPerSecond", entry.speedBytesPerSec},
            {"message", entry.statusMessage}, {"errorMessage", entry.errorMessage},
            {"protocol", protocolToString(entry.activeProtocol)}};
}

}  // namespace

QString mcpGuide() {
    QFile file(QStringLiteral(":/docs/mcp.md"));
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

int runMcpStdio() {
    bool initialized = false;
    QByteArray input;
    char buffer[4096];
    while (const int count = readInput(buffer, sizeof(buffer))) {
        if (count < 0) return 1;
        input.append(buffer, count);
        qsizetype newline;
        while ((newline = input.indexOf('\n')) >= 0) {
            if (newline > maxMessage) return 1;
            const auto line = input.first(newline).trimmed();
            input.remove(0, newline + 1);
            if (line.isEmpty()) continue;
            const auto document = QJsonDocument::fromJson(line);
            const auto response = document.isObject()
                ? mcpResponse(document.object(), initialized)
                : QJsonObject{{"jsonrpc", "2.0"}, {"id", QJsonValue::Null},
                              {"error", QJsonObject{{"code", -32700}, {"message", "Parse error"}}}};
            if (!response.isEmpty() && !writeOutput(encode(response))) return 1;
        }
        if (input.size() > maxMessage) return 1;
    }
    return 0;
}

McpServer::McpServer(SessionStore& sessions, TransferManager& transfers, QWidget* dialogParent,
                     std::function<void(bool, uint64_t)> showTransfer)
    : sessions_(sessions), transfers_(transfers), dialogParent_(dialogParent),
      showTransfer_(std::move(showTransfer)),
      lock_(QDir::temp().filePath(socketName() + QStringLiteral(".lock"))), epoch_(QUuid::createUuid().toString(QUuid::WithoutBraces) + ':') {
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&server_, &QLocalServer::newConnection, this, [this]() {
        while (auto* socket = server_.nextPendingConnection()) {
            socket->setReadBufferSize(maxMessage + 1);
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            auto* timer = new QTimer(socket);
            timer->setSingleShot(true);
            connect(timer, &QTimer::timeout, socket, &QLocalSocket::abort);
            timer->start(approvalTimeoutMs + 5000);
            const auto read = [this, socket]() {
                if (socket->property("requestReceived").toBool()) return;
                if (!socket->canReadLine()) {
                    if (socket->bytesAvailable() > maxMessage) socket->abort();
                    return;
                }
                socket->setProperty("requestReceived", true);
                const auto request = QJsonDocument::fromJson(socket->readLine(maxMessage + 1));
                if (!request.isObject()) reply(socket, error("Invalid tool request."));
                else dispatch(socket, request.object());
            };
            connect(socket, &QLocalSocket::readyRead, this, read);
            read();
        }
    });

    const auto updated = [this](const auto& entry, bool batch) {
        if (!entry.finishedAt.isValid()) return;
        const auto key = keyFor(batch, entry.id);
        if (!pendingNotifications_.contains(key)) return;
        if (entry.status == TransferStatus::Completed || entry.status == TransferStatus::Failed) {
            notify(key, batch, entry.id, entry.itemName, entry.status == TransferStatus::Failed);
        } else if (entry.status == TransferStatus::Canceled) {
            pendingNotifications_.remove(key);
        }
    };
    connect(&transfers_, &TransferManager::taskUpdated, this, [updated](const TransferTask& task) { updated(task, false); });
    connect(&transfers_, &TransferManager::batchUpdated, this, [updated](const TransferBatch& batch) { updated(batch, true); });
    const auto removed = [this](bool batch, uint64_t id) {
        const auto key = keyFor(batch, id);
        jobs_.remove(key);
        pendingNotifications_.remove(key);
    };
    connect(&transfers_, &TransferManager::taskRemoved, this, [removed](uint64_t id) { removed(false, id); });
    connect(&transfers_, &TransferManager::batchRemoved, this, [removed](uint64_t id) { removed(true, id); });
    connect(&transfers_, &TransferManager::finishedEntriesRemoved, this,
            [removed](const QSet<uint64_t>& taskIds, const QSet<uint64_t>& batchIds) {
        for (uint64_t id : taskIds) removed(false, id);
        for (uint64_t id : batchIds) removed(true, id);
    });
}

McpServer::~McpServer() {
    stop();
}

void McpServer::stop() {
    server_.close();
    for (auto* socket : server_.findChildren<QLocalSocket*>()) {
        socket->abort();
    }
    if (pendingApproval_) pendingApproval_->reject();
    lock_.unlock();
}

bool McpServer::listen() {
    if (server_.isListening()) return true;
    error_.clear();
    lock_.setStaleLockTime(0);
    if (!lock_.tryLock()) {
        error_ = tr("Could not acquire the local MCP server lock.");
        return false;
    }
    const auto name = socketName();
    bool started = server_.listen(name);
#ifndef Q_OS_WIN
    if (!started && server_.serverError() == QAbstractSocket::AddressInUseError &&
        QLocalServer::removeServer(name)) {
        started = server_.listen(name);
    }
#endif
    if (!started) {
        error_ = server_.errorString();
        lock_.unlock();
    } else if (QSystemTrayIcon::isSystemTrayAvailable() && !findChild<QSystemTrayIcon*>()) {
        auto* tray = new QSystemTrayIcon(IconCache::appIcon(), this);
        tray->setToolTip(QStringLiteral("xsync"));
        tray->show();
    }
    return started;
}

void McpServer::dispatch(QLocalSocket* socket, const QJsonObject& request) {
    const auto name = request.value("name").toString();
    const auto args = request.value("arguments").toObject();
    if (name == QLatin1String("list_sessions")) {
        QJsonArray sessions;
        for (const auto& session : sessions_.sessions()) {
            if (session.isValid()) sessions.append(QJsonObject{{"id", session.id}, {"name", session.name}, {"group", session.group}});
        }
        reply(socket, {{"sessions", sessions}});
        return;
    }
    if (name == QLatin1String("submit_transfer")) {
        confirmTransfer(socket, args);
        return;
    }
    if (name != QLatin1String("transfer_status") && name != QLatin1String("cancel_transfer")) {
        reply(socket, error("Unknown tool."));
        return;
    }
    const auto token = args.value("transferId").toString();
    const auto key = token.mid(epoch_.size());
    if (!token.startsWith(epoch_) || !jobs_.contains(key)) {
        reply(socket, error("Unknown transfer ID, or the transfer has left the queue."));
        return;
    }
    const bool batch = key.startsWith(QLatin1String("batch:"));
    const uint64_t id = key.section(':', 1).toULongLong();
    const auto* batchEntry = batch ? transfers_.findBatch(id) : nullptr;
    const auto* fileEntry = batch ? nullptr : transfers_.findTask(id);
    if (!batchEntry && !fileEntry) {
        reply(socket, error("The transfer has left the queue."));
        return;
    }
    auto status = batchEntry ? progress(*batchEntry) : progress(*fileEntry);
    if (const auto* entry = batchEntry) {
        status.insert("totalFiles", entry->totalFiles);
        status.insert("completedFiles", entry->completedFiles);
        status.insert("failedFiles", entry->failedFiles);
        if (!entry->backupPath.isEmpty()) status.insert("backupPath", entry->backupPath);
    }
    if (name == QLatin1String("cancel_transfer")) {
        const auto state = status.value("status").toString();
        if (state == QLatin1String("completed") || state == QLatin1String("failed") || state == QLatin1String("canceled")) {
            reply(socket, {{"transferId", token}, {"cancelRequested", false}, {"status", state}});
            return;
        }
        if (batch) transfers_.cancelBatch(id);
        else transfers_.cancelTask(id);
        reply(socket, {{"transferId", token}, {"cancelRequested", true}});
        return;
    }
    status.insert("transferId", token);
    reply(socket, status);
}

void McpServer::confirmTransfer(QLocalSocket* socket, const QJsonObject& args) {
    const auto profile = sessions_.findById(args.value("sessionId").toString());
    const auto direction = args.value("direction").toString();
    const auto kind = args.value("sourceKind").toString();
    const auto local = QDir::fromNativeSeparators(args.value("localPath").toString());
    const auto remote = args.value("remotePath").toString();
    const bool upload = direction == QLatin1String("upload");
    const auto invalidPath = [](const QString& path) {
        return path.contains(QChar::Null) || path.contains('\n') || path.contains('\r');
    };
    if (!profile || !profile->isValid() || (!upload && direction != QLatin1String("download")) ||
        (kind != QLatin1String("file") && kind != QLatin1String("directory")) ||
        QDir::isRelativePath(local) || !remote.startsWith('/') || remote.contains('\\') ||
        remote != remote.trimmed() || invalidPath(local) || invalidPath(remote)) {
        reply(socket, error("Use a registered session, absolute local and remote paths, a transfer direction and a source kind."));
        return;
    }
    const auto localPath = QDir::cleanPath(local);
    const auto remotePath = normalizeRemotePath(remote);
    TransferTask task;
    task.sourceEndpoint = upload ? EndpointSpec::local() : EndpointSpec::remote(*profile);
    task.destEndpoint = upload ? EndpointSpec::remote(*profile) : EndpointSpec::local();
    task.sourcePath = upload ? localPath : remotePath;
    task.destDir = upload ? remotePath : localPath;
    task.itemName = baseNameAnyPath(task.sourcePath);
    task.isDir = kind == QLatin1String("directory");
    task.folderConflict = FolderConflictAction::Ask;
    task.protocolPreference = profile->protocolPreference;
    if (task.itemName.isEmpty() || task.sourcePath == QLatin1String("/") ||
        (upload && QDir(task.sourcePath).isRoot())) {
        reply(socket, error("Select a named source file or directory."));
        return;
    }
    if (pendingApproval_) {
        reply(socket, error("Another MCP transfer is awaiting desktop approval."));
        return;
    }

    auto* window = desktopWindow(dialogParent_);
    if (!window) {
        reply(socket, error("Open an xsync window to approve the transfer."));
        return;
    }
    auto* prompt = new QMessageBox(QMessageBox::Question, tr("Agent transfer request"), {},
                                  QMessageBox::Yes | QMessageBox::No, window);
    pendingApproval_ = prompt;
    prompt->setAttribute(Qt::WA_DeleteOnClose);
    prompt->setTextFormat(Qt::PlainText);
    prompt->setText(tr("Allow this transfer? Existing destination files may be replaced.") +
                    QStringLiteral("\n\n") + tr("Session: %1\nFrom: %2\nTo directory: %3")
                        .arg(profile->displayAddress(), task.sourcePath, task.destDir));
    prompt->setDefaultButton(QMessageBox::No);
    connect(socket, &QLocalSocket::disconnected, prompt, &QMessageBox::reject);
    connect(prompt, &QMessageBox::finished, socket, [this, socket, task, localPath](int answer) {
        if (answer == QMessageBox::Yes && socket->state() == QLocalSocket::ConnectedState)
            enqueue(socket, task, localPath);
        else
            reply(socket, error("Transfer declined or approval timed out."));
    });
    QPointer<QWidget> owner(window);
    const auto clearAlert = [owner]() {
        if (!owner) return;
        flashApproval(owner, false);
        if (auto* desktop = qobject_cast<QMainWindow*>(owner.data());
            desktop && desktop->statusBar()->currentMessage() == McpServer::tr("Agent transfer awaiting approval")) {
            desktop->statusBar()->clearMessage();
        }
    };
    connect(prompt, &QMessageBox::finished, window, clearAlert);
    QTimer::singleShot(approvalTimeoutMs, prompt, &QMessageBox::reject);
    prompt->open();

    const auto title = tr("Agent transfer awaiting approval");
    window->statusBar()->showMessage(title);
    if (!prompt->isActiveWindow()) flashApproval(window, true);
    showNotification(title, tr("Click to review the request in xsync."), QSystemTrayIcon::Information,
                     [approval = QPointer<QMessageBox>(prompt)]() { focusApproval(approval); });
}

void McpServer::enqueue(QLocalSocket* socket, TransferTask task, const QString& localPath) {
    auto* watcher = new QFutureWatcher<QPair<bool, qint64>>(socket);
    connect(watcher, &QFutureWatcherBase::finished, socket, [this, watcher, socket, task]() mutable {
        const auto [valid, size] = watcher->result();
        watcher->deleteLater();
        if (socket->state() != QLocalSocket::ConnectedState) return;
        if (!valid) {
            reply(socket, error("The local path does not exist or its type does not match the request."));
            return;
        }
        task.totalBytes = uint64_t(size);
        const bool batch = task.isDir;
        const auto key = keyFor(batch, transfers_.enqueueTask(std::move(task)));
        jobs_.insert(key);
        pendingNotifications_.insert(key);
        reply(socket, {{"transferId", epoch_ + key}, {"kind", batch ? "batch" : "file"}});
    });
    watcher->setFuture(QtConcurrent::run([localPath, upload = task.sourceEndpoint.isLocal(), dir = task.isDir]() {
        const QFileInfo file(localPath);
        return qMakePair(upload && !dir ? file.isFile() : file.isDir(),
                         upload && !dir ? qMax(qint64(0), file.size()) : qint64(0));
    }));
}

void McpServer::notify(const QString& key, bool batch, uint64_t id, const QString& name, bool failed) {
    pendingNotifications_.remove(key);
    const auto title = failed ? tr("Agent transfer failed") : tr("Agent transfer completed");
    showNotification(title, name, failed ? QSystemTrayIcon::Warning : QSystemTrayIcon::Information,
                     [this, batch, id]() { showTransfer_(batch, id); });
    if (auto* window = desktopWindow(dialogParent_); window && !pendingApproval_) {
        QApplication::alert(window, 5000);
        window->statusBar()->showMessage(title + QStringLiteral(" - ") + name, 10000);
    }
}

void McpServer::showNotification(const QString& title, const QString& text, QSystemTrayIcon::MessageIcon icon,
                                std::function<void()> onClick) {
    if (auto* tray = findChild<QSystemTrayIcon*>(); tray && tray->isVisible()) {
        QObject::disconnect(tray, &QSystemTrayIcon::messageClicked, this, nullptr);
        connect(tray, &QSystemTrayIcon::messageClicked, this, [this, action = std::move(onClick)]() {
            // Qt reports a tray click without a notification ID. Surface any
            // unresolved approval before navigating to a finished transfer.
            if (pendingApproval_ && pendingApproval_->isVisible()) focusApproval(pendingApproval_);
            else action();
        });
        tray->showMessage(title, text, icon);
    }
}

}  // namespace xsync
