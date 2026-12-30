#include "ui/MainWindow.h"

#include "core/MemoryStats.h"
#include "core/ProtocolNegotiator.h"
#include "core/SessionStore.h"
#include "core/TransferManager.h"
#include "ui/FilePane.h"
#include "ui/IconCache.h"
#include "ui/PaneTabWidget.h"
#include "ui/SessionEditDialog.h"
#include "ui/ThemeManager.h"
#include "ui/TransferQueueWidget.h"

#include <QCoreApplication>
#include <QApplication>
#include <QActionGroup>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QFileInfo>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QSet>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>
#include <QVBoxLayout>
#include <algorithm>
#include <libssh2.h>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shobjidl.h>
#include <wrl/client.h>
#endif

namespace xsync {

#ifdef Q_OS_WIN
struct MainWindow::TaskbarProgress {
    explicit TaskbarProgress(HWND hwnd) : window(hwnd) {
        if (FAILED(com) && com != RPC_E_CHANGED_MODE) return;
        if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(list.GetAddressOf())))) return;
        if (FAILED(list->HrInit())) list.Reset();
    }

    ~TaskbarProgress() {
        list.Reset();
        if (SUCCEEDED(com)) CoUninitialize();
    }

    void update(const TransferManager::QueueStats& stats) {
        if (!list) return;
        using Progress = TransferManager::QueueStats::Progress;
        TBPFLAG state = TBPF_NOPROGRESS;
        switch (stats.progress) {
            case Progress::Idle: break;
            case Progress::Indeterminate: state = TBPF_INDETERMINATE; break;
            case Progress::Normal: state = TBPF_NORMAL; break;
            case Progress::Paused: state = TBPF_PAUSED; break;
        }
        if (state != lastState) {
            if (FAILED(list->SetProgressState(window, state))) return;
            lastState = state;
        }
        if (state == TBPF_NORMAL || state == TBPF_PAUSED) {
            constexpr ULONGLONG scale = 10000;
            list->SetProgressValue(window, static_cast<ULONGLONG>(stats.fraction * scale), scale);
        }
    }

    const HWND window;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Microsoft::WRL::ComPtr<ITaskbarList3> list;
    TBPFLAG lastState = TBPF_NOPROGRESS;
};

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
    // Explorer sends this when the window gets its button and again after a shell restart.
    static const UINT buttonCreated = RegisterWindowMessageW(L"TaskbarButtonCreated");
    const auto* msg = static_cast<const MSG*>(message);
    if (buttonCreated && msg->message == buttonCreated && transferMgr_) {
        taskbar_ = std::make_unique<TaskbarProgress>(msg->hwnd);
        taskbar_->update(transferMgr_->queueStats());
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}
#endif

MainWindow::MainWindow(SessionStore* sessionStore,
                       TransferManager* transferMgr,
                       NewWindowFactory windowFactory,
                       const SessionProfile* initialRightSession,
                       QWidget* parent)
    : QMainWindow(parent),
      sessionStore_(sessionStore),
      transferMgr_(transferMgr),
      windowFactory_(std::move(windowFactory)) {
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(QCoreApplication::translate("xsync", "xsync — Lightweight rsync / SFTP / SCP Client"));
    setWindowIcon(IconCache::appIcon());
    resize(1340, 840);

    setupMenus();
    setupToolbar();
    setupQuickConnectBar();
    setupCentralWorkspace();
    setupStatusBar();
    ThemeManager::polishTree(this);

    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this, [this](bool dark) {
        if (darkThemeAct_) {
            QSignalBlocker blocker(darkThemeAct_);
            darkThemeAct_->setChecked(dark);
        }
    });

    // Wire shared TransferManager signals
    if (transferMgr_) {
        connect(transferMgr_, &TransferManager::logMessage, this, &MainWindow::appendLog);
        // Many short files can finish in one frame. Coalesce status scans and
        // directory reloads without postponing them until the queue is idle.
        auto* statsTimer = new QTimer(this);
        statsTimer->setSingleShot(true);
        connect(statsTimer, &QTimer::timeout, this, &MainWindow::updateStatusStats);
        connect(transferMgr_, &TransferManager::queueStatsChanged, this, [statsTimer]() {
            if (!statsTimer->isActive()) statsTimer->start(100);
        });
        connect(transferMgr_, &TransferManager::paneRefreshRequested, this, [this](const QString& paneId) {
            if (FilePane* lp = leftTabs_->findPaneById(paneId)) lp->requestTransferRefresh();
            if (FilePane* rp = rightTabs_->findPaneById(paneId)) rp->requestTransferRefresh();
        });
    }

    // Open initial panes
    FilePane* leftPane = leftTabs_->openLocalTab();
    lastActivePane_ = leftPane;
    if (initialRightSession && initialRightSession->isValid()) {
        rightTabs_->openRemoteTab(*initialRightSession);
    } else {
        rightTabs_->openLocalTab();
    }

    const EndpointCapabilities localCaps = ProtocolNegotiator::probeLocal();
    appendLog(tr("xsync ready | Local capabilities: %1 | Strategy: whole folders or individual files | Drag&Drop & Ctrl+C/V enabled")
                  .arg(localCaps.summaryBadge()));

    auto* ramTimer = new QTimer(this);
    connect(ramTimer, &QTimer::timeout, this, &MainWindow::updateRamStatus);
    ramTimer->start(2000);
    updateRamStatus();
    updateStatusStats();
}

void MainWindow::showTransfer(bool batch, uint64_t id) {
    for (auto* tabs : findChildren<QTabWidget*>()) {
        if (tabs->indexOf(queueWidget_) < 0) continue;
        tabs->setCurrentWidget(queueWidget_);
        break;
    }
    queueWidget_->selectTransfer(batch, id);
    setWindowState(windowState() & ~Qt::WindowMinimized);
    show();
    raise();
    activateWindow();
}

MainWindow::~MainWindow() = default;

void MainWindow::closeEvent(QCloseEvent* event) {
    QMainWindow::closeEvent(event);
    if (!event->isAccepted()) return;
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget != this && widget->isVisible() && qobject_cast<MainWindow*>(widget)) return;
    }
    saveWorkspace();
}

void MainWindow::saveWorkspace() const {
    if (!sessionStore_) return;
    const QDir directory = QFileInfo(sessionStore_->storagePath()).absoluteDir();
    QSettings settings(directory.filePath(QStringLiteral("workspace.ini")), QSettings::IniFormat);
    QJsonObject workspace;
    workspace.insert(QStringLiteral("activeSide"), rightTabs_->indexOf(lastActivePane_) >= 0 ? 1 : 0);
    for (PaneTabWidget* side : {leftTabs_, rightTabs_}) {
        QJsonArray tabs;
        int current = 0;
        for (int i = 0; i < side->count(); ++i) {
            auto* pane = qobject_cast<FilePane*>(side->widget(i));
            if (!pane) continue;
            const auto& endpoint = pane->endpoint();
            QString id;
            if (endpoint.isRemote()) {
                id = endpoint.session.id;
                if (id.isEmpty() || !sessionStore_->findById(id)) continue;
            }
            if (side->currentIndex() == i) current = tabs.size();
            tabs.append(QJsonObject{{QStringLiteral("session"), id},
                                    {QStringLiteral("path"), pane->workspacePath()}});
        }
        const QString key = side == leftTabs_ ? QStringLiteral("left") : QStringLiteral("right");
        workspace.insert(key, QJsonObject{{QStringLiteral("tabs"), tabs}, {QStringLiteral("current"), current}});
    }
    settings.setValue(QStringLiteral("workspace"), QJsonDocument(workspace).toJson(QJsonDocument::Compact));
    settings.sync();
}

void MainWindow::restoreWorkspace() {
    if (!sessionStore_) return;
    const QDir directory = QFileInfo(sessionStore_->storagePath()).absoluteDir();
    const QSettings settings(directory.filePath(QStringLiteral("workspace.ini")), QSettings::IniFormat);
    const auto workspace = QJsonDocument::fromJson(settings.value(QStringLiteral("workspace")).toByteArray()).object();
    bool restored = false;
    for (PaneTabWidget* side : {leftTabs_, rightTabs_}) {
        const QString key = side == leftTabs_ ? QStringLiteral("left") : QStringLiteral("right");
        const auto savedSide = workspace.value(key).toObject();
        const auto tabs = savedSide.value(QStringLiteral("tabs")).toArray();
        const int current = savedSide.value(QStringLiteral("current")).toInt();
        FilePane* selected = nullptr;
        QSet<FilePane*> matched;
        for (int i = 0; i < tabs.size(); ++i) {
            const auto tab = tabs[i].toObject();
            if (tab.isEmpty()) continue;
            const QString id = tab.value(QStringLiteral("session")).toString();
            const QString path = tab.value(QStringLiteral("path")).toString();
            FilePane* match = nullptr;
            for (int j = 0; j < side->count(); ++j) {
                auto* pane = qobject_cast<FilePane*>(side->widget(j));
                if (pane && !matched.contains(pane) && pane->endpoint().session.id == id &&
                    pane->workspacePath() == path) {
                    match = pane;
                    break;
                }
            }
            if (!match && id.isEmpty()) {
                match = side->openLocalTab(path);
            } else if (!match) {
                const auto profile = sessionStore_->findById(id);
                if (profile && profile->isValid()) match = side->openRemoteTab(*profile, path);
            }
            if (match) {
                matched.insert(match);
                restored = true;
                if (!selected || i == current) selected = match;
            }
        }
        if (selected) side->setCurrentWidget(selected);
    }
    if (restored) {
        auto* side = workspace.value(QStringLiteral("activeSide")).toInt() == 1 ? rightTabs_ : leftTabs_;
        if (auto* pane = side->currentFilePane()) pane->focusFileList();
    } else {
        statusBar()->showMessage(tr("No saved workspace to restore."), 3000);
    }
}

void MainWindow::setupMenus() {
    auto* fileMenu = menuBar()->addMenu(QCoreApplication::translate("xsync", "&File"));
    fileMenu->addAction(QCoreApplication::translate("xsync", "Session Manager..."), QKeySequence(QStringLiteral("Ctrl+O")),
                        this, [this]() { openSessionManager(); });
    fileMenu->addAction(QCoreApplication::translate("xsync", "Register New Host..."), QKeySequence(QStringLiteral("Ctrl+Shift+H")),
                        this, [this]() {
                            if (!sessionStore_) return;
                            SessionEditDialog dlg(SessionProfile::createNew(), sessionStore_->groups(), this);
                            if (dlg.exec() == QDialog::Accepted) {
                                sessionStore_->upsertSession(dlg.profile());
                            }
                        });
    fileMenu->addAction(tr("Restore Last Workspace"), this, &MainWindow::restoreWorkspace);
    fileMenu->addSeparator();
    fileMenu->addAction(QCoreApplication::translate("xsync", "New Window"), QKeySequence::New, this, [this]() {
        if (windowFactory_) windowFactory_(nullptr);
    });
    fileMenu->addAction(QCoreApplication::translate("xsync", "New Local Tab (Active Side)"), QKeySequence::AddTab, this, [this]() {
        PaneTabWidget* target = (lastActivePane_ && rightTabs_->indexOf(lastActivePane_) >= 0)
                                    ? rightTabs_
                                    : leftTabs_;
        target->openLocalTab();
    });
    fileMenu->addSeparator();
    fileMenu->addAction(QCoreApplication::translate("xsync", "Close Window"), QKeySequence::Close, this, &QWidget::close);
    fileMenu->addAction(QCoreApplication::translate("xsync", "Quit All Windows"), QKeySequence::Quit, qApp, &QApplication::closeAllWindows);

    auto* editMenu = menuBar()->addMenu(QCoreApplication::translate("xsync", "&Edit"));
    editMenu->addAction(QCoreApplication::translate("xsync", "Copy Selected"), this, [this]() {
        if (FilePane* p = activePane()) p->copySelection(false);
    });
    editMenu->addAction(QCoreApplication::translate("xsync", "Cut Selected"), this, [this]() {
        if (FilePane* p = activePane()) p->copySelection(true);
    });
    editMenu->addAction(QCoreApplication::translate("xsync", "Paste into Active Pane"), this, [this]() {
        if (FilePane* p = activePane()) p->pasteClipboard();
    });
    editMenu->addSeparator();
    editMenu->addAction(QCoreApplication::translate("xsync", "New Folder..."), QKeySequence(QStringLiteral("Ctrl+Shift+N")),
                        this, [this]() {
                            if (FilePane* p = activePane()) p->createNewFolder();
                        });
    editMenu->addAction(QCoreApplication::translate("xsync", "Rename"), this, [this]() {
        if (FilePane* p = activePane()) p->renameSelected();
    });
    editMenu->addAction(QCoreApplication::translate("xsync", "Delete"), this, [this]() {
        if (FilePane* p = activePane()) p->deleteSelected();
    });

    auto* transferMenu = menuBar()->addMenu(QCoreApplication::translate("xsync", "&Transfer"));
    transferMenu->addAction(QCoreApplication::translate("xsync", "Transfer Selected to Opposite Pane"),
                            QKeySequence(QStringLiteral("Ctrl+Return")),
                            this, &MainWindow::onTransferSelectedClicked);
    transferMenu->addAction(QCoreApplication::translate("xsync", "Retry All Failed"), this, [this]() {
        if (transferMgr_) transferMgr_->retryAllFailed();
    });
    transferMenu->addAction(QCoreApplication::translate("xsync", "Clear Completed History"), this, [this]() {
        if (transferMgr_) transferMgr_->clearFinished();
    });

    auto* compression = transferMenu->addAction(QCoreApplication::translate("xsync", "Compress rsync transfers"));
    compression->setCheckable(true);
    compression->setChecked(QSettings(QStringLiteral("xsync"), QStringLiteral("xsync"))
                                .value(QStringLiteral("transfer/rsyncCompression"), false).toBool());
    connect(compression, &QAction::toggled, this, [](bool checked) {
        QSettings(QStringLiteral("xsync"), QStringLiteral("xsync"))
            .setValue(QStringLiteral("transfer/rsyncCompression"), checked);
    });

    auto* bmMenu = menuBar()->addMenu(QCoreApplication::translate("xsync", "&Bookmarks"));
    bmMenu->addAction(QCoreApplication::translate("xsync", "Bookmark Current Path..."), QKeySequence(QStringLiteral("Ctrl+D")),
                      this, [this]() {
                          if (FilePane* p = activePane()) p->bookmarkPath(p->currentPath());
                      });
    bmMenu->addAction(QCoreApplication::translate("xsync", "Show Host Bookmarks"), this, [this]() {
        if (FilePane* p = activePane()) p->showBookmarksMenu();
    });
    bmMenu->addAction(QCoreApplication::translate("xsync", "Manage Host Bookmarks..."), this, [this]() {
        if (FilePane* p = activePane()) p->openBookmarkManager();
    });

    auto* viewMenu = menuBar()->addMenu(QCoreApplication::translate("xsync", "&View"));
    viewMenu->addAction(QCoreApplication::translate("xsync", "Refresh Active Pane"), QKeySequence::Refresh, this, [this]() {
        if (FilePane* p = activePane()) p->refresh();
    });
    showHiddenAct_ = viewMenu->addAction(QCoreApplication::translate("xsync", "Show Hidden Files"));
    showHiddenAct_->setCheckable(true);
    showHiddenAct_->setChecked(true);
    showHiddenAct_->setShortcut(QKeySequence(QStringLiteral("Ctrl+H")));
    connect(showHiddenAct_, &QAction::toggled, this, [this](bool show) {
        for (int i = 0; i < leftTabs_->count(); ++i) {
            if (auto* p = qobject_cast<FilePane*>(leftTabs_->widget(i))) p->setShowHidden(show);
        }
        for (int i = 0; i < rightTabs_->count(); ++i) {
            if (auto* p = qobject_cast<FilePane*>(rightTabs_->widget(i))) p->setShowHidden(show);
        }
    });

    viewMenu->addSeparator();
    darkThemeAct_ = viewMenu->addAction(QCoreApplication::translate("xsync", "Dark Theme"));
    darkThemeAct_->setCheckable(true);
    darkThemeAct_->setChecked(ThemeManager::isDark());
    connect(darkThemeAct_, &QAction::toggled, this, &MainWindow::applyTheme);

    auto* languages = viewMenu->addMenu(tr("Language"));
    auto* languageGroup = new QActionGroup(languages);
    QSettings localeSettings(QStringLiteral("xsync"), QStringLiteral("xsync"));
    const auto locale = localeSettings.value(QStringLiteral("ui/language"), QStringLiteral("en")).toString();
    for (const auto& choice : {qMakePair(QStringLiteral("en"), QStringLiteral("English")),
                               qMakePair(QStringLiteral("zh_CN"), QStringLiteral("简体中文"))}) {
        auto* action = languages->addAction(choice.second);
        action->setCheckable(true);
        action->setChecked(choice.first == locale);
        languageGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, language = choice.first]() {
            QSettings settings(QStringLiteral("xsync"), QStringLiteral("xsync"));
            const auto previous = settings.value(QStringLiteral("ui/language"), QStringLiteral("en")).toString();
            if (previous == language) return;
            settings.setValue(QStringLiteral("ui/language"), language);
            QMessageBox::information(this, tr("Language"), tr("Restart xsync to apply the language change."));
        });
    }

    viewMenu->addSeparator();
    viewMenu->addAction(QCoreApplication::translate("xsync", "Trim Process Memory / Release Caches"),
                        this, &MainWindow::onTrimMemory);

    auto* helpMenu = menuBar()->addMenu(QCoreApplication::translate("xsync", "&Help"));
    helpMenu->addAction(QCoreApplication::translate("xsync", "Agent / MCP"), this, &MainWindow::mcpSettingsRequested);
#ifdef Q_OS_WIN
    helpMenu->addAction(QCoreApplication::translate("xsync", "Check for Updates"), this, &MainWindow::checkForUpdatesRequested);
#endif
    helpMenu->addAction(QCoreApplication::translate("xsync", "About xsync..."), this, &MainWindow::showAboutDialog);
}

void MainWindow::setupToolbar() {
    auto* tb = addToolBar(QCoreApplication::translate("xsync", "Main"));
    tb->setMovable(false);
    tb->setIconSize(QSize(16, 16));
    tb->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);

    QAction* actSessions = tb->addAction(IconCache::serverIcon(), QCoreApplication::translate("xsync", "Sessions"));
    actSessions->setToolTip(QCoreApplication::translate("xsync", "Open Session Manager (Ctrl+O)"));
    connect(actSessions, &QAction::triggered, this, [this]() { openSessionManager(); });

    QAction* actNewWin = tb->addAction(IconCache::newWindowIcon(), QCoreApplication::translate("xsync", "New Window"));
    actNewWin->setToolTip(QCoreApplication::translate("xsync", "Open an independent xsync window for multi-window transfers (Ctrl+N)"));
    connect(actNewWin, &QAction::triggered, this, [this]() {
        if (windowFactory_) windowFactory_(nullptr);
    });

    tb->addSeparator();

    QAction* actTransfer = tb->addAction(IconCache::transferIcon(), QCoreApplication::translate("xsync", "Transfer"));
    actTransfer->setToolTip(QCoreApplication::translate("xsync", "Transfer selected items to the opposite pane (Ctrl+Enter)"));
    connect(actTransfer, &QAction::triggered, this, &MainWindow::onTransferSelectedClicked);

    QAction* actRefresh = tb->addAction(IconCache::refreshIcon(), QCoreApplication::translate("xsync", "Refresh"));
    actRefresh->setToolTip(QCoreApplication::translate("xsync", "Refresh active pane (F5)"));
    connect(actRefresh, &QAction::triggered, this, [this]() {
        if (FilePane* p = activePane()) p->refresh();
    });

    tb->addSeparator();

    auto fitComboWidth = [](QComboBox* combo, int floorWidth) {
        combo->ensurePolished();
        const QFontMetrics fm(combo->font());
        int maxAdv = 0;
        for (int i = 0; i < combo->count(); ++i) {
            maxAdv = std::max(maxAdv, fm.horizontalAdvance(combo->itemText(i)));
        }
        // 38px chrome (2px border + 14px padding + 22px drop-down) + 14px breathing room
        combo->setMinimumWidth(std::max(floorWidth, maxAdv + 52));
    };

    auto* protoLbl = new QLabel(QCoreApplication::translate("xsync", "Protocol:"), tb);
    protoLbl->setObjectName(QStringLiteral("toolbarLabel"));
    tb->addWidget(protoLbl);

    protoPrefCombo_ = new QComboBox(tb);
    protoPrefCombo_->setObjectName(QStringLiteral("protoPrefCombo"));
    protoPrefCombo_->addItem(protocolPreferenceToString(ProtocolPreference::Auto),
                             static_cast<int>(ProtocolPreference::Auto));
    protoPrefCombo_->addItem(protocolPreferenceToString(ProtocolPreference::Rsync),
                             static_cast<int>(ProtocolPreference::Rsync));
    protoPrefCombo_->addItem(protocolPreferenceToString(ProtocolPreference::Sftp),
                             static_cast<int>(ProtocolPreference::Sftp));
    protoPrefCombo_->addItem(protocolPreferenceToString(ProtocolPreference::Scp),
                             static_cast<int>(ProtocolPreference::Scp));
    fitComboWidth(protoPrefCombo_, 220);
    protoPrefCombo_->setToolTip(QCoreApplication::translate("xsync", "Default protocol negotiation priority"));
    tb->addWidget(protoPrefCombo_);

    auto* r2rLbl = new QLabel(QCoreApplication::translate("xsync", "R2R:"), tb);
    r2rLbl->setObjectName(QStringLiteral("toolbarLabel"));
    r2rLbl->setToolTip(QCoreApplication::translate("xsync", "Routing strategy for Remote-to-Remote transfers"));
    tb->addWidget(r2rLbl);

    r2rPolicyCombo_ = new QComboBox(tb);
    r2rPolicyCombo_->setObjectName(QStringLiteral("r2rPolicyCombo"));
    r2rPolicyCombo_->addItem(r2rPolicyToString(RemoteToRemotePolicy::DirectThenRelay),
                             static_cast<int>(RemoteToRemotePolicy::DirectThenRelay));
    r2rPolicyCombo_->addItem(r2rPolicyToString(RemoteToRemotePolicy::RelayOnly),
                             static_cast<int>(RemoteToRemotePolicy::RelayOnly));
    r2rPolicyCombo_->addItem(r2rPolicyToString(RemoteToRemotePolicy::DirectOnly),
                             static_cast<int>(RemoteToRemotePolicy::DirectOnly));
    fitComboWidth(r2rPolicyCombo_, 182);
    r2rPolicyCombo_->setToolTip(QCoreApplication::translate("xsync", "Routing strategy for Remote-to-Remote transfers"));
    tb->addWidget(r2rPolicyCombo_);
}

void MainWindow::setupQuickConnectBar() {
    auto* qcBar = addToolBar(QCoreApplication::translate("xsync", "Quick Connect"));
    qcBar->setMovable(false);
    insertToolBarBreak(qcBar);

    auto* titleLbl = new QLabel(QCoreApplication::translate("xsync", "Quick Connect"), qcBar);
    titleLbl->setObjectName(QStringLiteral("toolbarTitle"));
    qcBar->addWidget(titleLbl);

    auto* qcDivider = new QFrame(qcBar);
    qcDivider->setObjectName(QStringLiteral("toolbarDivider"));
    qcDivider->setFixedSize(1, 18);
    qcBar->addWidget(qcDivider);

    auto* hostLbl = new QLabel(QCoreApplication::translate("xsync", "Host:"), qcBar);
    hostLbl->setObjectName(QStringLiteral("toolbarLabel"));
    qcBar->addWidget(hostLbl);
    qcHostEdit_ = new QLineEdit(qcBar);
    qcHostEdit_->setPlaceholderText(tr("192.168.1.10 / host"));
    qcHostEdit_->setMinimumWidth(115);
    qcHostEdit_->setMaximumWidth(190);
    qcBar->addWidget(qcHostEdit_);

    auto* portLbl = new QLabel(QCoreApplication::translate("xsync", "Port:"), qcBar);
    portLbl->setObjectName(QStringLiteral("toolbarLabel"));
    qcBar->addWidget(portLbl);
    qcPortSpin_ = new QSpinBox(qcBar);
    qcPortSpin_->setObjectName(QStringLiteral("qcPortSpin"));
    qcPortSpin_->setRange(1, 65535);
    qcPortSpin_->setValue(22);
    qcPortSpin_->ensurePolished();
    qcPortSpin_->setFixedWidth(
        std::max(86, qcPortSpin_->fontMetrics().horizontalAdvance(QStringLiteral("65535")) + 44));
    qcBar->addWidget(qcPortSpin_);

    auto* userLbl = new QLabel(QCoreApplication::translate("xsync", "User:"), qcBar);
    userLbl->setObjectName(QStringLiteral("toolbarLabel"));
    qcBar->addWidget(userLbl);
    qcUserEdit_ = new QLineEdit(qcBar);
    qcUserEdit_->setPlaceholderText(QStringLiteral("root"));
    qcUserEdit_->setMinimumWidth(72);
    qcUserEdit_->setMaximumWidth(120);
    qcBar->addWidget(qcUserEdit_);

    auto* passLbl = new QLabel(QCoreApplication::translate("xsync", "Pass:"), qcBar);
    passLbl->setObjectName(QStringLiteral("toolbarLabel"));
    qcBar->addWidget(passLbl);
    qcPassEdit_ = new QLineEdit(qcBar);
    qcPassEdit_->setEchoMode(QLineEdit::Password);
    qcPassEdit_->setPlaceholderText(QCoreApplication::translate("xsync", "Empty = SSH Agent"));
    qcPassEdit_->setMinimumWidth(90);
    qcPassEdit_->setMaximumWidth(140);
    qcBar->addWidget(qcPassEdit_);

    auto* leftBtn = new QPushButton(QCoreApplication::translate("xsync", "Open Left"), qcBar);
    auto* rightBtn = new QPushButton(QCoreApplication::translate("xsync", "Open Right"), qcBar);
    rightBtn->setObjectName(QStringLiteral("primaryBtn"));
    rightBtn->setProperty("variant", QStringLiteral("primary"));
    auto* saveBtn = new QPushButton(QCoreApplication::translate("xsync", "Save Host"), qcBar);

    connect(leftBtn, &QPushButton::clicked, this, [this]() { openQuickConnect(false); });
    connect(rightBtn, &QPushButton::clicked, this, [this]() { openQuickConnect(true); });
    connect(qcPassEdit_, &QLineEdit::returnPressed, this, [this]() { openQuickConnect(true); });
    connect(saveBtn, &QPushButton::clicked, this, &MainWindow::saveQuickConnectHost);

    qcBar->addWidget(leftBtn);
    qcBar->addWidget(rightBtn);
    qcBar->addWidget(saveBtn);

    auto fitQuickBtnWidth = [](QPushButton* btn, int floorWidth) {
        btn->ensurePolished();
        const int adv = btn->fontMetrics().horizontalAdvance(btn->text());
        btn->setMinimumWidth(std::max(floorWidth, adv + 26));
    };
    fitQuickBtnWidth(leftBtn, 84);
    fitQuickBtnWidth(rightBtn, 104);
    fitQuickBtnWidth(saveBtn, 86);
}

void MainWindow::setupCentralWorkspace() {
    auto* central = new QWidget(this);
    auto* mainLay = new QVBoxLayout(central);
    mainLay->setContentsMargins(6, 6, 6, 4);
    mainLay->setSpacing(4);

    auto* vertSplit = new QSplitter(Qt::Vertical, central);
    vertSplit->setHandleWidth(5);

    // Top: Dual-pane multi-tab workspace
    auto* paneSplit = new QSplitter(Qt::Horizontal, vertSplit);
    paneSplit->setHandleWidth(5);
    leftTabs_ = new PaneTabWidget(QCoreApplication::translate("xsync", "Left"), sessionStore_, transferMgr_, paneSplit);
    rightTabs_ = new PaneTabWidget(QCoreApplication::translate("xsync", "Right"), sessionStore_, transferMgr_, paneSplit);
    leftTabs_->setTabTransferPeer(rightTabs_);
    rightTabs_->setTabTransferPeer(leftTabs_);

    connect(leftTabs_, &PaneTabWidget::paneCreated, this, &MainWindow::wirePane);
    connect(rightTabs_, &PaneTabWidget::paneCreated, this, &MainWindow::wirePane);
    connect(leftTabs_, &PaneTabWidget::openSessionManagerRequested, this, &MainWindow::openSessionManager);
    connect(rightTabs_, &PaneTabWidget::openSessionManagerRequested, this, &MainWindow::openSessionManager);

    paneSplit->addWidget(leftTabs_);
    paneSplit->addWidget(rightTabs_);
    paneSplit->setStretchFactor(0, 1);
    paneSplit->setStretchFactor(1, 1);
    paneSplit->setSizes({670, 670});

    // Bottom: Transfer Queue + Bounded Activity Log
    auto* bottomTabs = new QTabWidget(vertSplit);
    bottomTabs->setDocumentMode(true);
    queueWidget_ = new TransferQueueWidget(transferMgr_, bottomTabs);
    logView_ = new QPlainTextEdit(bottomTabs);
    logView_->setReadOnly(true);
    // Strict upper bound on log lines -> physically prevents memory growth over months of use
    logView_->setMaximumBlockCount(kMaxLogLines);

    bottomTabs->addTab(queueWidget_, QCoreApplication::translate("xsync", "Transfer Queue"));
    bottomTabs->addTab(logView_, QCoreApplication::translate("xsync", "Activity Log"));

    vertSplit->addWidget(paneSplit);
    vertSplit->addWidget(bottomTabs);
    vertSplit->setSizes({560, 200});

    mainLay->addWidget(vertSplit);
    setCentralWidget(central);
}

void MainWindow::setupStatusBar() {
    selectionStatusLabel_ = new QLabel(QCoreApplication::translate("xsync", "Ready — Drag & Drop or Ctrl+C / Ctrl+V supported"), this);
    transferStatusLabel_ = new QLabel(QCoreApplication::translate("xsync", "Idle"), this);

    ramStatusLabel_ = new QLabel(QCoreApplication::translate("xsync", "RAM: -- MB"), this);
    ramStatusLabel_->setObjectName(QStringLiteral("ramBadge"));
    ramStatusLabel_->setToolTip(QCoreApplication::translate("xsync", "Live process resident memory (click View -> Trim Memory to compact)"));

    statusBar()->addWidget(selectionStatusLabel_, 1);
    statusBar()->addPermanentWidget(transferStatusLabel_);
    statusBar()->addPermanentWidget(ramStatusLabel_);
}

void MainWindow::wirePane(FilePane* pane) {
    if (!pane) return;
    pane->setShowHidden(showHiddenAct_ ? showHiddenAct_->isChecked() : true);

    connect(pane, &FilePane::paneActivated, this, [this](FilePane* p) {
        lastActivePane_ = p;
    });
    connect(pane, &FilePane::selectionSummaryChanged, this, [this](const QString& s) {
        selectionStatusLabel_->setText(s);
    });
    connect(pane, &FilePane::logMessage, this, &MainWindow::appendLog);

    connect(pane, &FilePane::transferToOppositeRequested, this,
            [this](FilePane* srcPane, const std::vector<FileEntry>& entries) {
                FilePane* dstPane = oppositePane(srcPane);
                if (!dstPane) return;
                if (!dstPane->isConnected()) {
                    QMessageBox::warning(this, QCoreApplication::translate("xsync", "Not Connected"),
                                         QCoreApplication::translate("xsync", "Target remote pane is not connected yet."));
                    return;
                }
                enqueueEntriesTransfer(srcPane->endpoint(), entries, false, dstPane, dstPane->currentPath());
            });

    connect(pane, &FilePane::externalFilesDroppedToPane, this,
            [this](FilePane* dstPane, const QStringList& localPaths, const QString& targetDir) {
                enqueueLocalPathsTransfer(localPaths, dstPane, targetDir);
            });

    connect(pane, &FilePane::directoriesChanged, this, [pane](const QStringList& paths) {
        for (auto* widget : QApplication::topLevelWidgets()) {
            auto* window = qobject_cast<MainWindow*>(widget);
            if (!window) continue;
            for (auto* other : window->findChildren<FilePane*>()) {
                if (pane->endpoint().sharesFileNamespace(other->endpoint()) && paths.contains(other->currentPath()))
                    other->refresh();
            }
        }
    });

    connect(pane, &FilePane::internalEntriesDroppedToPane, this,
            [this](FilePane* dstPane, const XsyncMimePayload& payload, const QString& targetDir) {
                enqueueEntriesTransfer(payload.sourceEndpoint, payload.entries, payload.isCut,
                                       dstPane, targetDir);
            });
}

FilePane* MainWindow::activePane() const {
    if (lastActivePane_ &&
        (leftTabs_->indexOf(lastActivePane_) >= 0 || rightTabs_->indexOf(lastActivePane_) >= 0)) {
        return lastActivePane_;
    }
    return leftTabs_->currentFilePane();
}

FilePane* MainWindow::oppositePane(FilePane* pane) const {
    if (!pane) return rightTabs_->currentFilePane();
    if (leftTabs_->indexOf(pane) >= 0) return rightTabs_->currentFilePane();
    return leftTabs_->currentFilePane();
}

void MainWindow::enqueueEntriesTransfer(const EndpointSpec& srcEp,
                                        const std::vector<FileEntry>& entries,
                                        bool isCut,
                                        FilePane* destPane,
                                        const QString& targetDir) {
    if (!transferMgr_ || !destPane || entries.empty()) return;
    if (!destPane->isConnected()) {
        QMessageBox::warning(this, QCoreApplication::translate("xsync", "Target Not Connected"),
                             QCoreApplication::translate("xsync", "Cannot transfer into a disconnected remote pane."));
        return;
    }

    const QString dstDir = targetDir.isEmpty() ? destPane->currentPath() : targetDir;
    if (dstDir.isEmpty()) return;
    if (isCut && srcEp.sharesFileNamespace(destPane->endpoint())) {
        destPane->moveEntriesHere(entries, dstDir);
        return;
    }

    const auto globalProto = static_cast<ProtocolPreference>(protoPrefCombo_->currentData().toInt());
    const auto globalR2R = static_cast<RemoteToRemotePolicy>(r2rPolicyCombo_->currentData().toInt());

    for (const FileEntry& e : entries) {
        TransferTask task;
        task.sourceEndpoint = srcEp;
        task.destEndpoint = destPane->endpoint();
        task.sourcePath = e.fullPath;
        task.destDir = dstDir;
        task.itemName = e.name;
        task.isDir = e.isDir;
        task.folderConflict = FolderConflictAction::Ask;
        task.totalBytes = e.size;
        task.deleteSourceAfter = isCut;
        task.targetPaneId = destPane->paneId();

        // Respect per-session preference if global selector is Auto, otherwise use toolbar selection
        task.protocolPreference = globalProto;
        if (globalProto == ProtocolPreference::Auto) {
            if (task.destEndpoint.isRemote() &&
                task.destEndpoint.session.protocolPreference != ProtocolPreference::Auto) {
                task.protocolPreference = task.destEndpoint.session.protocolPreference;
            } else if (task.sourceEndpoint.isRemote() &&
                       task.sourceEndpoint.session.protocolPreference != ProtocolPreference::Auto) {
                task.protocolPreference = task.sourceEndpoint.session.protocolPreference;
            }
        }
        task.r2rPolicy = globalR2R;

        transferMgr_->enqueueTask(std::move(task));
    }
}

void MainWindow::enqueueLocalPathsTransfer(const QStringList& localPaths,
                                           FilePane* destPane,
                                           const QString& targetDir) {
    if (localPaths.isEmpty() || !destPane) return;
    std::vector<FileEntry> entries;
    entries.reserve(static_cast<size_t>(localPaths.size()));
    for (const QString& p : localPaths) {
        QFileInfo fi(p);
        if (!fi.exists()) continue;
        FileEntry e;
        e.name = fi.fileName();
        e.fullPath = fi.absoluteFilePath();
        e.isDir = fi.isDir();
        e.size = e.isDir ? 0 : static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
        entries.push_back(std::move(e));
    }
    enqueueEntriesTransfer(EndpointSpec::local(), entries, false, destPane, targetDir);
}

void MainWindow::openSessionManager(PaneTabWidget* preferredSide) {
    if (!sessionStore_) return;
    SessionManagerDialog dlg(sessionStore_, this);
    connect(&dlg, &SessionManagerDialog::openSessionRequested, this,
            [this, preferredSide](const SessionProfile& profile, SessionManagerDialog::OpenTarget target) {
                if (target == SessionManagerDialog::OpenTarget::NewWindow) {
                    if (windowFactory_) windowFactory_(&profile);
                } else if (target == SessionManagerDialog::OpenTarget::LeftPane) {
                    leftTabs_->openRemoteTab(profile);
                } else if (target == SessionManagerDialog::OpenTarget::RightPane) {
                    rightTabs_->openRemoteTab(profile);
                } else {
                    PaneTabWidget* side = preferredSide
                                              ? preferredSide
                                              : ((lastActivePane_ && leftTabs_->indexOf(lastActivePane_) >= 0)
                                                     ? leftTabs_
                                                     : rightTabs_);
                    side->openRemoteTab(profile);
                }
            });
    dlg.exec();
}

void MainWindow::openQuickConnect(bool openInRight) {
    SessionProfile p = SessionProfile::createNew();
    p.host = qcHostEdit_->text().trimmed();
    p.port = static_cast<uint16_t>(qcPortSpin_->value());
    p.username = qcUserEdit_->text().trimmed();
    p.password = qcPassEdit_->text();
    p.authType = p.password.isEmpty() ? AuthType::SshAgent : AuthType::Password;
    p.name = p.host;
    if (!p.isValid()) {
        QMessageBox::warning(this, QCoreApplication::translate("xsync", "Quick Connect"),
                             QCoreApplication::translate("xsync", "Please enter Host and Username."));
        return;
    }
    if (openInRight) rightTabs_->openRemoteTab(p);
    else leftTabs_->openRemoteTab(p);
}

void MainWindow::saveQuickConnectHost() {
    if (!sessionStore_) return;
    SessionProfile p = SessionProfile::createNew();
    p.host = qcHostEdit_->text().trimmed();
    p.port = static_cast<uint16_t>(qcPortSpin_->value());
    p.username = qcUserEdit_->text().trimmed();
    p.password = qcPassEdit_->text();
    p.authType = p.password.isEmpty() ? AuthType::SshAgent : AuthType::Password;
    p.name = p.host;

    SessionEditDialog dlg(p, sessionStore_->groups(), this);
    if (dlg.exec() == QDialog::Accepted) {
        sessionStore_->upsertSession(dlg.profile());
        appendLog(QCoreApplication::translate("xsync", "Saved remote host '%1'").arg(dlg.profile().displayTitle()));
    }
}

void MainWindow::onTransferSelectedClicked() {
    FilePane* src = activePane();
    if (!src) return;
    const auto sel = src->selectedEntries();
    if (sel.empty()) {
        statusBar()->showMessage(QCoreApplication::translate("xsync", "Select one or more files/folders first."), 3000);
        return;
    }
    FilePane* dst = oppositePane(src);
    if (!dst) return;
    enqueueEntriesTransfer(src->endpoint(), sel, false, dst, dst->currentPath());
}

void MainWindow::onTrimMemory() {
    if (transferMgr_) {
        transferMgr_->clearFinished();
    }
    MemoryStats::trimProcessMemory();
    updateRamStatus();
    updateStatusStats();
    appendLog(QCoreApplication::translate("xsync", "Trimmed process caches; current RSS: %1 MB")
                  .arg(MemoryStats::currentRssMegabytes(), 0, 'f', 1));
}

void MainWindow::appendLog(const QString& message) {
    if (!logView_) return;
    const QString ts = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    logView_->appendPlainText(QStringLiteral("[%1] %2").arg(ts, message));
}

void MainWindow::applyTheme(bool dark) {
    QSettings settings(QStringLiteral("xsync"), QStringLiteral("xsync"));
    settings.setValue(QStringLiteral("ui/darkTheme"), dark);
    ThemeManager::applyTheme(dark);
}

void MainWindow::updateStatusStats() {
    if (transferMgr_) {
        const auto stats = transferMgr_->queueStats();
#ifdef Q_OS_WIN
        if (taskbar_) taskbar_->update(stats);
#endif
        if (stats.active > 0 || stats.queued > 0 || stats.failed > 0) {
            QString text = QCoreApplication::translate("xsync", "Active: %1 | Queued: %2 | Speed: %3")
                               .arg(stats.active)
                               .arg(stats.queued)
                               .arg(formatSpeed(stats.speedBytesPerSec));
            if (stats.failed > 0) text += QCoreApplication::translate("xsync", " | Failed: %1").arg(stats.failed);
            transferStatusLabel_->setText(text);
        } else {
            transferStatusLabel_->setText(QCoreApplication::translate("xsync", "Queue Idle"));
        }
    }
}

void MainWindow::updateRamStatus() {
    ramStatusLabel_->setText(
        QCoreApplication::translate("xsync", "RAM: %1 MB").arg(MemoryStats::currentRssMegabytes(), 0, 'f', 1));
}

void MainWindow::showAboutDialog() {
    const EndpointCapabilities local = ProtocolNegotiator::probeLocal();
    QMessageBox::about(
        this,
        QCoreApplication::translate("xsync", "About xsync"),
        tr(
            "<h3>xsync 1.0.14</h3>"
            "<p>Lightweight, leak-free native C++17 / Qt6 alternative to Xftp.</p>"
            "<ul>"
            "<li><b>Protocols:</b> Uses <b>SFTP</b> for small files and prefers <b>rsync</b> for large files when available.</li>"
            "<li><b>Remote ↔ Remote:</b> Direct server-to-server rsync/scp with automatic fallback to a streaming relay using a 4–256 KiB buffer and no temporary files</li>"
            "<li><b>Productivity:</b> Multi-window, multi-tab panes, Explorer Drag & Drop, Ctrl+C / Ctrl+V</li>"
            "<li><b>Engine:</b> Qt %1 + libssh2 %2 + OpenSSL</li>"
            "<li><b>Local Capabilities:</b> %3</li>"
            "<li><b>Current Process RAM:</b> %4 MB</li>"
            "</ul>")
            .arg(QString::fromLatin1(qVersion()),
                 QString::fromLatin1(LIBSSH2_VERSION),
                 local.summaryBadge())
            .arg(MemoryStats::currentRssMegabytes(), 0, 'f', 1));
}

}  // namespace xsync
