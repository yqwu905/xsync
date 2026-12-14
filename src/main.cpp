#include "core/SessionStore.h"
#include "core/SshClient.h"
#include "core/TransferManager.h"
#include "core/Types.h"
#include "mcp/McpDialog.h"
#include "mcp/McpServer.h"
#include "ui/MainWindow.h"
#include "ui/ThemeManager.h"
#include "ui/UpdateDialog.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QStatusBar>
#include <QSettings>
#include <QTimer>
#include <QTranslator>
#include <cstring>
#include <cstdio>
#include <optional>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

#ifdef Q_OS_WIN
// Only desktop instances retain a job handle. Windows closes the last handle
// even after a crash, including when a bridge is blocked reading agent stdin.
QString bridgeJobName() {
    const auto executable = QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath();
    const auto identity = QDir::homePath() + '\n' + executable;
    const auto key = QCryptographicHash::hash(identity.toCaseFolded().toUtf8(), QCryptographicHash::Sha256);
    return QStringLiteral("Local\\xsync-mcp-") + QString::fromLatin1(key.toHex());
}

HANDLE createBridgeJob() {
    const auto name = bridgeJobName().toStdWString();
    HANDLE job = CreateJobObjectW(nullptr, name.c_str());
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

bool joinBridgeJob() {
    const auto name = bridgeJobName().toStdWString();
    HANDLE job = OpenJobObjectW(JOB_OBJECT_ASSIGN_PROCESS, FALSE, name.c_str());
    if (!job) return false;
    const bool joined = AssignProcessToJobObject(job, GetCurrentProcess()) != FALSE;
    CloseHandle(job);
    return joined;
}
#endif

class ChineseTranslator final : public QTranslator {
public:
    ChineseTranslator() {
        QFile catalog(QStringLiteral(":/i18n/zh_CN.json"));
        if (catalog.open(QIODevice::ReadOnly)) {
            messages_ = QJsonDocument::fromJson(catalog.readAll()).object();
        }
    }

    bool isEmpty() const override { return messages_.isEmpty(); }

    QString translate(const char* context, const char* text, const char*, int) const override {
        if (std::strcmp(context, "xsync") == 0 || std::strncmp(context, "xsync::", 7) == 0 ||
            std::strcmp(context, "QPlatformTheme") == 0 ||
            std::strcmp(context, "QDialogButtonBox") == 0) {
            return messages_.value(QString::fromUtf8(text)).toString();
        }
        return {};
    }

private:
    QJsonObject messages_;
};

// Built-in one-shot SSH_ASKPASS responder for rsync password authentication.
// Executes BEFORE QApplication initializes (< 1 ms, zero GUI overhead) and
// immediately unlinks the 0600 one-time token file after reading it.
int handleAskpassModeIfActive() {
    if (!qEnvironmentVariableIsSet("XSYNC_ASKPASS_MODE") ||
        qEnvironmentVariable("XSYNC_ASKPASS_MODE") != QLatin1String("1")) {
        return -1;
    }
    const QString tokenPath = qEnvironmentVariable("XSYNC_ASKPASS_TOKEN_FILE");
    if (tokenPath.isEmpty()) return 1;

    QFile f(tokenPath);
    if (!f.open(QIODevice::ReadOnly)) return 1;
    QByteArray secret = f.readAll();
    f.close();
    QFile::remove(tokenPath);

    secret.append('\n');
#ifdef _WIN32
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE && hOut != nullptr) {
        DWORD written = 0;
        WriteFile(hOut, secret.constData(), static_cast<DWORD>(secret.size()), &written, nullptr);
    }
#else
    std::fwrite(secret.constData(), 1, static_cast<size_t>(secret.size()), stdout);
    std::fflush(stdout);
#endif
    // Zero sensitive memory before exit
    secret.fill('\0');
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    // Fast-path askpass mode before creating any Qt GUI objects
    if (int rc = handleAskpassModeIfActive(); rc >= 0) {
        return rc;
    }

    if (argc > 1 && std::strcmp(argv[1], "--mcp") == 0) {
        QCoreApplication app(argc, argv);
        app.setApplicationVersion(QStringLiteral("1.0.11"));
#ifdef Q_OS_WIN
        if (!joinBridgeJob()) {
            std::fputs("Start the matching xsync desktop before connecting the MCP client.\n", stderr);
            return 1;
        }
#endif
        return xsync::runMcpStdio();
    }

    xsync::SshGlobalInit sshInit;

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("xsync"));
    app.setOrganizationName(QStringLiteral("xsync"));
    app.setApplicationVersion(QStringLiteral("1.0.11"));
#ifdef Q_OS_WIN
    HANDLE bridgeJob = createBridgeJob();
#endif
    xsync::ThemeManager::initialize(app);

    qRegisterMetaType<xsync::PathBookmark>("xsync::PathBookmark");
    qRegisterMetaType<xsync::FileEntry>("xsync::FileEntry");
    qRegisterMetaType<std::vector<xsync::FileEntry>>("std::vector<xsync::FileEntry>");
    qRegisterMetaType<xsync::EndpointCapabilities>("xsync::EndpointCapabilities");
    qRegisterMetaType<xsync::EndpointSpec>("xsync::EndpointSpec");
    qRegisterMetaType<xsync::SessionProfile>("xsync::SessionProfile");
    qRegisterMetaType<xsync::TransferTask>("xsync::TransferTask");
    qRegisterMetaType<xsync::TransferBatch>("xsync::TransferBatch");
    qRegisterMetaType<xsync::TransferProtocol>("xsync::TransferProtocol");
    qRegisterMetaType<xsync::TransferStatus>("xsync::TransferStatus");

    // Apply saved theme (Dark by default)
    QSettings settings(QStringLiteral("xsync"), QStringLiteral("xsync"));
    ChineseTranslator chinese;
    if (settings.value(QStringLiteral("ui/language")).toString() == QLatin1String("zh_CN")) {
        app.installTranslator(&chinese);
    }
    const bool dark = settings.value(QStringLiteral("ui/darkTheme"), true).toBool();
    xsync::ThemeManager::applyTheme(dark);

    xsync::SessionStore sessionStore;
    sessionStore.load();

    xsync::TransferManager transferMgr;

    xsync::McpServer mcp(sessionStore, transferMgr, nullptr, [](bool batch, uint64_t id) {
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (auto* window = qobject_cast<xsync::MainWindow*>(widget)) {
                window->showTransfer(batch, id);
                break;
            }
        }
    });
    xsync::UpdateManager updates(transferMgr);
    std::optional<xsync::PreparedUpdate> pendingUpdate;
    QObject::connect(&updates, &xsync::UpdateManager::readyToQuit, &app, [&updates, &pendingUpdate]() {
        QApplication::closeAllWindows();
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (qobject_cast<xsync::MainWindow*>(widget) && widget->isVisible()) return;
        }
        pendingUpdate = updates.takeInstaller();
    });

    xsync::MainWindow::NewWindowFactory factory;
    factory = [&sessionStore, &transferMgr, &factory, &mcp, &updates](const xsync::SessionProfile* initSession) {
        auto* win = new xsync::MainWindow(&sessionStore, &transferMgr, factory, initSession);
        QObject::connect(win, &xsync::MainWindow::mcpSettingsRequested, win,
                         [win, &mcp]() { xsync::showMcpDialog(mcp, win); });
#ifdef Q_OS_WIN
        updates.attachWindow(win);
        QObject::connect(win, &xsync::MainWindow::checkForUpdatesRequested, win,
                         [&updates, win]() {
            updates.checkLatest();
            updates.showDialog(win);
        });
#endif
        win->show();
        return win;
    };

    xsync::MainWindow* firstWindow = factory(nullptr);
#ifdef Q_OS_WIN
    updates.startPeriodicChecks();
#endif
    if (app.arguments().contains(QStringLiteral("--enable-mcp")) && !mcp.listen())
        firstWindow->statusBar()->showMessage(mcp.errorString(), 10000);

    QObject::connect(&transferMgr, &xsync::TransferManager::folderConflictDetected, &app,
        [&transferMgr](uint64_t id, const QString& path, bool canReplace) {
            using Action = xsync::FolderConflictAction;
            auto* parent = QApplication::activeWindow();
            if (!parent) {
                for (auto* widget : QApplication::topLevelWidgets()) {
                    if (qobject_cast<xsync::MainWindow*>(widget) && widget->isVisible()) {
                        parent = widget;
                        break;
                    }
                }
            }
            const auto tr = [](const char* source) { return QCoreApplication::translate("xsync", source); };
            auto* prompt = new QMessageBox(QMessageBox::Question, tr("Folder already exists"), {},
                                           QMessageBox::NoButton, parent);
            prompt->setAttribute(Qt::WA_DeleteOnClose);
            prompt->setTextFormat(Qt::PlainText);
            const auto* batch = transferMgr.findBatch(id);
            const auto destination = batch && batch->destEndpoint.isRemote()
                ? batch->destEndpoint.session.displayAddress() + QStringLiteral(" · ") + path : path;
            prompt->setText(tr("A folder already exists at %1.").arg(destination) + QStringLiteral("\n\n") +
                            tr("Merge keeps destination-only files and may overwrite files with matching names. Replace temporarily keeps the original folder and removes it after the transfer succeeds."));
            auto* merge = prompt->addButton(tr("Merge"), QMessageBox::AcceptRole);
            auto* replace = canReplace ? prompt->addButton(tr("Replace"), QMessageBox::DestructiveRole)
                                       : nullptr;
            auto* skip = prompt->addButton(tr("Skip"), QMessageBox::RejectRole);
            prompt->setDefaultButton(skip);
            prompt->setEscapeButton(skip);
            QObject::connect(prompt, &QMessageBox::finished, &transferMgr, [&transferMgr, prompt, merge, replace, id]() {
                const auto* clicked = prompt->clickedButton();
                const auto choice = clicked == merge ? Action::Merge :
                                    replace && clicked == replace ? Action::Replace : Action::Skip;
                transferMgr.resolveFolderConflict(id, choice);
            });
            QObject::connect(prompt, &QObject::destroyed, &transferMgr, [&transferMgr, id]() {
                transferMgr.resolveFolderConflict(id, Action::Skip);
            });
            QObject::connect(&transferMgr, &xsync::TransferManager::batchUpdated, prompt,
                             [prompt, id](const xsync::TransferBatch& batch) {
                if (batch.id == id && !batch.isScanning) prompt->reject();
            });
            QObject::connect(&transferMgr, &xsync::TransferManager::batchRemoved, prompt,
                             [prompt, id](uint64_t removed) { if (removed == id) prompt->reject(); });
            prompt->open();
            if (parent) QApplication::alert(parent, 5000);
        });

    // Optional headless screenshot helper for automated visual verification
    for (int i = 1; i + 1 < argc; ++i) {
        if (QString::fromLocal8Bit(argv[i]) == QLatin1String("--screenshot")) {
            const QString outPath = QString::fromLocal8Bit(argv[i + 1]);
            QTimer::singleShot(600, firstWindow, [firstWindow, outPath]() {
                firstWindow->grab().save(outPath);
                QApplication::quit();
            });
            break;
        }
    }

    const int rc = app.exec();
    mcp.stop();
#ifdef Q_OS_WIN
    if (bridgeJob) CloseHandle(bridgeJob);
#endif
    if (transferMgr.hasUnfinishedTransfers()) pendingUpdate.reset();
    transferMgr.shutdown();
    if (pendingUpdate && !pendingUpdate->startInstaller()) {
        QMessageBox::warning(nullptr, QCoreApplication::translate("xsync", "Check for Updates"),
            QCoreApplication::translate("xsync", "Could not launch the Windows installer. Reopen xsync to try again."));
    }
    return rc;
}
