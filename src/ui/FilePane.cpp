#include "ui/FilePane.h"

#include "core/FileSystemBackend.h"
#include "core/ProtocolNegotiator.h"
#include "core/SessionStore.h"
#include "core/SshClient.h"
#include "core/TransferManager.h"
#include "ui/BookmarkManagerDialog.h"
#include "ui/FileListModel.h"
#include "ui/IconCache.h"
#include "ui/PathBreadcrumbBar.h"
#include "ui/ThemeManager.h"

#include <QCoreApplication>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QProcess>
#include <QTemporaryDir>
#include <QtConcurrentRun>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QResizeEvent>
#include <QRegularExpression>
#include <QShortcut>
#include <QSet>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shlobj.h>
#endif

namespace xsync {

namespace {

struct MoveResult {
    QStringList directories;
    int failed = 0;
    QString firstError;
};

template<class Rename>
MoveResult moveEntries(const std::vector<FileEntry>& entries, const QString& destination, bool local, Rename rename) {
    MoveResult result;
    QSet<QString> changed;
    for (const auto& entry : entries) {
        if (entry.isParentLink) continue;
        const bool validSource = local ? QDir::isAbsolutePath(entry.fullPath)
                                       : entry.fullPath.startsWith('/') && entry.fullPath == entry.fullPath.trimmed() &&
                                         !entry.fullPath.contains('\\');
        const QString source = local ? QDir::cleanPath(entry.fullPath) : normalizeRemotePath(entry.fullPath);
        const QString name = local ? QFileInfo(source).fileName() : source.section('/', -1);
        const QString target = local ? QDir(destination).filePath(name) : joinRemotePath(destination, name);
        if (validSource && source == target) continue;
        QString error;
        if (!validSource || name.isEmpty()) {
            error = QCoreApplication::translate("xsync", "Invalid path for a direct move.");
        } else if (rename(source, target, error)) {
            changed.insert(destination);
            changed.insert(local ? QDir::cleanPath(QFileInfo(source).absolutePath()) : parentRemotePath(source));
            continue;
        }
        if (++result.failed == 1) result.firstError = QStringLiteral("%1: %2").arg(entry.fullPath, error);
    }
    result.directories = changed.values();
    return result;
}

class ElidedLabel final : public QLabel {
public:
    explicit ElidedLabel(const QString& fullText, QWidget* parent = nullptr)
        : QLabel(parent), fullText_(fullText) {
        setToolTip(fullText_);
        QLabel::setText(fullText_);
    }

    QSize sizeHint() const override {
        const QMargins m = contentsMargins();
        const int w = fontMetrics().horizontalAdvance(fullText_) + m.left() + m.right() + 2;
        const int h = fontMetrics().height() + m.top() + m.bottom();
        return QSize(w, h);
    }

    QSize minimumSizeHint() const override {
        QSize sz = sizeHint();
        sz.setWidth(std::min(sz.width(), 60));
        return sz;
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QLabel::resizeEvent(event);
        updateElidedText();
    }

    void changeEvent(QEvent* event) override {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
            updateElidedText();
        }
    }

private:
    void updateElidedText() {
        const int avail = contentsRect().width();
        if (avail <= 0) {
            if (QLabel::text() != fullText_) QLabel::setText(fullText_);
            return;
        }
        const QString elided = fontMetrics().elidedText(fullText_, Qt::ElideRight, avail);
        if (QLabel::text() != elided) {
            QLabel::setText(elided);
        }
    }

    QString fullText_;
};

}  // namespace

FilePane::FilePane(const EndpointSpec& endpoint,
                   TransferManager* transferMgr,
                   SessionStore* sessionStore,
                   const QString& initialPath,
                   QWidget* parent)
    : QWidget(parent),
      paneId_(QUuid::createUuid().toString(QUuid::WithoutBraces)),
      endpoint_(endpoint),
      transferMgr_(transferMgr),
      sessionStore_(sessionStore),
      initialPath_(initialPath) {
    setupUi();

    if (sessionStore_) {
        connect(sessionStore_, &SessionStore::bookmarksChanged, this, [this](const QString& key) {
            if (key == endpoint_.cacheKey()) {
                updateBookmarkButtonState();
            }
        });
    }

    if (endpoint_.isLocal()) {
        connected_ = true;
        capabilities_ = ProtocolNegotiator::probeLocal();
        if (transferMgr_) transferMgr_->cacheCapabilities(endpoint_, capabilities_);
        capBadgeLabel_->setText(capabilities_.summaryBadge());
        homePath_ = LocalFileSystem::defaultHomePath();
        const QString startDir = initialPath.isEmpty() ? homePath_ : LocalFileSystem::normalizePath(initialPath);
        initialPath_ = startDir;
        updateHeaderUi(QCoreApplication::translate("xsync", "Ready"));
        navigateTo(startDir, false);
    } else {
        homePath_ = endpoint_.session.defaultRemotePath.trimmed();
        if (!initialPath.isEmpty()) homePath_ = initialPath;
        updateHeaderUi(QCoreApplication::translate("xsync", "Connecting..."));
        startRemoteWorker();
        reconnect();
    }
}

FilePane::~FilePane() {
    if (localListingCancel_) localListingCancel_->store(true);
    stopRemoteWorker();
}

void FilePane::setupUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // 1. Header bar (fixed 36px height so Local and Remote panes align to the exact pixel)
    auto* headerFrame = new QFrame(this);
    headerFrame->setObjectName(QStringLiteral("paneHeader"));
    headerFrame->setFixedHeight(36);
    headerFrame->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    auto* headerLayout = new QHBoxLayout(headerFrame);
    headerLayout->setContentsMargins(8, 4, 8, 4);
    headerLayout->setSpacing(6);

    hostIconLabel_ = new QLabel(headerFrame);
    hostIconLabel_->setFixedSize(16, 16);
    hostIconLabel_->setPixmap(
        (endpoint_.isLocal() ? IconCache::computerIcon() : IconCache::serverIcon()).pixmap(16, 16));

    const QString fullTitle = endpoint_.isLocal()
                                  ? QCoreApplication::translate("xsync", "Local Computer")
                                  : QStringLiteral("%1 (%2)").arg(endpoint_.session.displayTitle(),
                                                                  endpoint_.session.displayAddress());
    hostTitleLabel_ = new ElidedLabel(fullTitle, headerFrame);
    hostTitleLabel_->setObjectName(QStringLiteral("hostTitleLabel"));
    hostTitleLabel_->setMinimumWidth(60);
    hostTitleLabel_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    QFont tf = hostTitleLabel_->font();
    tf.setBold(true);
    hostTitleLabel_->setFont(tf);

    capBadgeLabel_ = new QLabel(QStringLiteral("Probing..."), headerFrame);
    capBadgeLabel_->setObjectName(QStringLiteral("capBadge"));
    capBadgeLabel_->setToolTip(QCoreApplication::translate("xsync", "Detected transfer protocols on this endpoint"));

    statusLabel_ = new QLabel(headerFrame);
    ThemeManager::setStatus(statusLabel_, "muted");

    reconnectBtn_ = new QToolButton(headerFrame);
    reconnectBtn_->setObjectName(QStringLiteral("reconnectBtn"));
    reconnectBtn_->setProperty("btnSize", QStringLiteral("compact"));
    reconnectBtn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    reconnectBtn_->setIcon(IconCache::refreshIcon());
    reconnectBtn_->setIconSize(QSize(13, 13));
    reconnectBtn_->setText(QCoreApplication::translate("xsync", "Reconnect"));
    reconnectBtn_->setVisible(endpoint_.isRemote());
    connect(reconnectBtn_, &QToolButton::clicked, this, &FilePane::reconnect);

    headerLayout->addWidget(hostIconLabel_);
    headerLayout->addWidget(hostTitleLabel_);
    headerLayout->addWidget(capBadgeLabel_);
    headerLayout->addStretch(1);
    headerLayout->addWidget(statusLabel_);
    headerLayout->addWidget(reconnectBtn_);
    root->addWidget(headerFrame);

    // 2. Path navigation + per-host bookmarks + quick filter bar (fixed 38px height)
    auto* navBar = new QWidget(this);
    navBar->setObjectName(QStringLiteral("paneNavBar"));
    navBar->setFixedHeight(38);
    auto* navLayout = new QHBoxLayout(navBar);
    navLayout->setContentsMargins(6, 5, 6, 5);
    navLayout->setSpacing(4);

    auto configureIconBtn = [](QToolButton* btn, const QString& objName, const QIcon& icon, const QString& tip) {
        btn->setObjectName(objName);
        btn->setProperty("btnSize", QStringLiteral("icon"));
        btn->setProperty("variant", QStringLiteral("subtle"));
        btn->setIcon(icon);
        btn->setIconSize(QSize(16, 16));
        btn->setToolTip(tip);
    };

    backBtn_ = new QToolButton(navBar);
    configureIconBtn(backBtn_, QStringLiteral("backBtn"), IconCache::arrowLeftIcon(),
                     QCoreApplication::translate("xsync", "Back (Alt+Left)"));
    backBtn_->setEnabled(false);
    connect(backBtn_, &QToolButton::clicked, this, &FilePane::goBack);

    upBtn_ = new QToolButton(navBar);
    configureIconBtn(upBtn_, QStringLiteral("upBtn"), IconCache::arrowUpIcon(),
                     QCoreApplication::translate("xsync", "Parent Directory (Backspace)"));
    connect(upBtn_, &QToolButton::clicked, this, &FilePane::goUp);

    homeBtn_ = new QToolButton(navBar);
    configureIconBtn(homeBtn_, QStringLiteral("homeBtn"), IconCache::homeIcon(),
                     QCoreApplication::translate("xsync", "Home Directory"));
    connect(homeBtn_, &QToolButton::clicked, this, &FilePane::goHome);

    pathBar_ = new PathBreadcrumbBar(navBar);
    pathBar_->setPlaceholderText(QCoreApplication::translate("xsync", "Enter path and press Enter..."));
    connect(pathBar_, &PathBreadcrumbBar::pathActivated, this, [this](const QString& target) {
        navigateTo(target, true);
    });
    connect(pathBar_, &PathBreadcrumbBar::pathSubmitted, this, [this](const QString& target) {
        navigateTo(target, true);
        focusFileList();
    });
    connect(pathBar_, &PathBreadcrumbBar::editCanceled, this, [this]() {
        focusFileList();
    });
    connect(pathBar_, &PathBreadcrumbBar::activated, this, [this]() {
        emit paneActivated(this);
    });

    auto* focusPathSc = new QShortcut(QKeySequence(QStringLiteral("Ctrl+L")), this);
    focusPathSc->setContext(Qt::WidgetWithChildrenShortcut);
    connect(focusPathSc, &QShortcut::activated, this, &FilePane::focusPathBar);

    auto* altFocusPathSc = new QShortcut(QKeySequence(QStringLiteral("Alt+D")), this);
    altFocusPathSc->setContext(Qt::WidgetWithChildrenShortcut);
    connect(altFocusPathSc, &QShortcut::activated, this, &FilePane::focusPathBar);

    starBtn_ = new QToolButton(navBar);
    configureIconBtn(starBtn_, QStringLiteral("starBtn"), IconCache::starOutlineIcon(),
                     QCoreApplication::translate("xsync", "Bookmark current path for this host (Ctrl+D)"));
    connect(starBtn_, &QToolButton::clicked, this, &FilePane::toggleBookmarkCurrentPath);

    bookmarksBtn_ = new QToolButton(navBar);
    bookmarksBtn_->setObjectName(QStringLiteral("bookmarksBtn"));
    bookmarksBtn_->setProperty("btnSize", QStringLiteral("iconDropdown"));
    bookmarksBtn_->setProperty("variant", QStringLiteral("subtle"));
    bookmarksBtn_->setProperty("hasMenu", true);
    bookmarksBtn_->setIcon(IconCache::bookmarksIcon());
    bookmarksBtn_->setIconSize(QSize(15, 15));
    bookmarksBtn_->setToolTip(QCoreApplication::translate("xsync", "Open saved path bookmarks for this host"));
    bookmarksMenu_ = new QMenu(bookmarksBtn_);
    connect(bookmarksMenu_, &QMenu::aboutToShow, this, &FilePane::populateBookmarksMenu);
    bookmarksBtn_->setMenu(bookmarksMenu_);
    bookmarksBtn_->setPopupMode(QToolButton::InstantPopup);

    filterEdit_ = new QLineEdit(navBar);
    filterEdit_->setPlaceholderText(QCoreApplication::translate("xsync", "Filter..."));
    filterEdit_->setMaximumWidth(135);
    filterEdit_->setClearButtonEnabled(true);

    refreshBtn_ = new QToolButton(navBar);
    configureIconBtn(refreshBtn_, QStringLiteral("refreshBtn"), IconCache::refreshIcon(),
                     QCoreApplication::translate("xsync", "Refresh (F5)"));
    connect(refreshBtn_, &QToolButton::clicked, this, &FilePane::refresh);

    navLayout->addWidget(backBtn_);
    navLayout->addWidget(upBtn_);
    navLayout->addWidget(homeBtn_);
    navLayout->addWidget(pathBar_, 1);
    navLayout->addWidget(starBtn_);
    navLayout->addWidget(bookmarksBtn_);
    navLayout->addWidget(filterEdit_);
    navLayout->addWidget(refreshBtn_);
    root->addWidget(navBar);

    // 3. File table view + virtual flat model
    model_ = new FileListModel(this);
    proxy_ = new FileSortFilterProxyModel(this);
    proxy_->setSourceModel(model_);

    tableView_ = new FileTableView(this);
    tableView_->setModel(proxy_);
    tableView_->sortByColumn(FileListModel::ColName, Qt::AscendingOrder);
    tableView_->setColumnWidth(FileListModel::ColName, 195);
    tableView_->setColumnWidth(FileListModel::ColSize, 82);
    tableView_->setColumnWidth(FileListModel::ColModified, 146);
    tableView_->setColumnWidth(FileListModel::ColPermissions, 108);
    tableView_->setContextMenuPolicy(Qt::CustomContextMenu);
    tableView_->installEventFilter(this);

    connect(filterEdit_, &QLineEdit::textChanged, proxy_, &FileSortFilterProxyModel::setNameFilter);
    connect(tableView_, &QTableView::doubleClicked, this, &FilePane::onRowDoubleClicked);
    connect(tableView_, &QWidget::customContextMenuRequested, this, &FilePane::showContextMenu);
    connect(tableView_, &FileTableView::deleteKeyPressed, this, &FilePane::deleteSelected);
    connect(tableView_, &FileTableView::renameKeyPressed, this, &FilePane::renameSelected);
    connect(tableView_, &FileTableView::backspaceKeyPressed, this, &FilePane::goUp);

    connect(tableView_, &FileTableView::externalLocalFilesDropped, this,
            [this](const QStringList& paths, const QString& targetDir) {
                emit externalFilesDroppedToPane(this, paths, targetDir);
            });
    connect(tableView_, &FileTableView::internalEntriesDropped, this,
            [this](const XsyncMimePayload& payload, const QString& targetDir) {
                emit internalEntriesDroppedToPane(this, payload, targetDir);
            });
    connect(tableView_->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &FilePane::updateFooterSummary);

    root->addWidget(tableView_, 1);

    // 4. Compact pane footer (24px height, top hairline border via #paneFooter)
    footerLabel_ = new QLabel(QCoreApplication::translate("xsync", "0 items"), this);
    footerLabel_->setObjectName(QStringLiteral("paneFooter"));
    footerLabel_->setFixedHeight(24);
    root->addWidget(footerLabel_);
}

bool FilePane::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::FocusIn && watched == tableView_) {
        emit paneActivated(this);
    }
    return QWidget::eventFilter(watched, event);
}

void FilePane::startRemoteWorker() {
    stopWorker_.store(false, std::memory_order_relaxed);
    cancelOp_.store(false, std::memory_order_relaxed);
    workerThread_ = std::thread([this]() {
        SshClient client;
        while (!stopWorker_.load(std::memory_order_relaxed)) {
            std::function<void(SshClient&)> op;
            {
                std::unique_lock<std::mutex> lock(queueMutex_);
                queueCv_.wait_for(lock, std::chrono::seconds(20), [this]() {
                    return stopWorker_.load(std::memory_order_relaxed) || !opQueue_.empty();
                });
                if (stopWorker_.load(std::memory_order_relaxed)) break;
                if (!opQueue_.empty()) {
                    op = std::move(opQueue_.front());
                    opQueue_.pop_front();
                }
            }
            if (op) {
                op(client);
            } else if (client.isConnected()) {
                client.sendKeepAlive();
            }
        }
        client.disconnect();
    });
}

void FilePane::stopRemoteWorker() {
    cancelOp_.store(true, std::memory_order_relaxed);
    stopWorker_.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        opQueue_.clear();
    }
    queueCv_.notify_all();
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
}

void FilePane::postRemoteOp(std::function<void(SshClient&)> op) {
    if (stopWorker_.load(std::memory_order_relaxed)) return;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        // Bound pending browse ops so fast clicking never queues up unbounded work
        if (opQueue_.size() > 16) {
            opQueue_.pop_front();
        }
        opQueue_.push_back(std::move(op));
    }
    queueCv_.notify_one();
}

void FilePane::updateHeaderUi(const QString& statusText, bool isError) {
    statusLabel_->setText(statusText);
    statusLabel_->setToolTip(QString());
    if (isError) {
        ThemeManager::setStatus(statusLabel_, "error");
    } else if (connected_) {
        ThemeManager::setStatus(statusLabel_, "ok");
    } else {
        ThemeManager::setStatus(statusLabel_, "warn");
    }
}

void FilePane::updateFooterSummary() {
    const auto sel = selectedEntries();
    const int totalRows = std::max(0, proxy_->rowCount() - (model_->entryCount() > 0 && model_->entryAt(0)->isParentLink ? 1 : 0));
    QString text;
    if (sel.empty()) {
        text = QCoreApplication::translate("xsync", "%1 items").arg(totalRows);
    } else {
        uint64_t totalSelBytes = 0;
        for (const FileEntry& e : sel) {
            if (!e.isDir) totalSelBytes += e.size;
        }
        text = QCoreApplication::translate("xsync", "%1 items  |  Selected: %2 (%3)")
                   .arg(totalRows)
                   .arg(sel.size())
                   .arg(formatBytes(totalSelBytes));
    }
    footerLabel_->setText(text);
    emit selectionSummaryChanged(text);
}

void FilePane::applyDirectoryEntries(const QString& path, std::vector<FileEntry> entries) {
    currentPath_ = path;
    pathBar_->setPath(currentPath_);
    tableView_->setContextInfo(endpoint_, currentPath_);
    if (backBtn_) {
        backBtn_->setEnabled(!history_.empty());
    }

    bool includeUp = false;
    QString parent;
    if (endpoint_.isLocal()) {
        parent = LocalFileSystem::parentPath(currentPath_);
        includeUp = (parent != currentPath_);
    } else {
        parent = parentRemotePath(currentPath_);
        includeUp = (currentPath_ != QLatin1String("/"));
    }

    model_->setEntries(std::move(entries), includeUp, parent);
    updateBookmarkButtonState();
    updateFooterSummary();
    emit tabTitleChanged(endpoint_.label());
}

void FilePane::updateBookmarkButtonState() {
    if (!starBtn_) return;
    const bool bookmarked = sessionStore_ && !currentPath_.isEmpty() &&
                            sessionStore_->hasBookmark(endpoint_, currentPath_);
    starBtn_->setIcon(bookmarked ? IconCache::starFilledIcon() : IconCache::starOutlineIcon());
    starBtn_->setObjectName(bookmarked ? QStringLiteral("starBtnActive") : QStringLiteral("starBtn"));
    starBtn_->setProperty("active", bookmarked);
    starBtn_->setToolTip(bookmarked
                             ? QCoreApplication::translate("xsync", "Current path is bookmarked (click to remove)")
                             : QCoreApplication::translate("xsync", "Bookmark current path for this host (Ctrl+D)"));
    starBtn_->style()->unpolish(starBtn_);
    starBtn_->style()->polish(starBtn_);
    starBtn_->update();
}

void FilePane::bookmarkPath(const QString& path, const QString& suggestedName) {
    if (!sessionStore_ || path.trimmed().isEmpty()) return;
    QString defaultLabel = suggestedName.trimmed();
    if (defaultLabel.isEmpty()) {
        defaultLabel = baseNameAnyPath(path);
        if (defaultLabel.isEmpty()) defaultLabel = path;
    }

    bool ok = false;
    const QString label = QInputDialog::getText(
        this,
        QCoreApplication::translate("xsync", "Bookmark Path (%1)").arg(endpoint_.label()),
        QCoreApplication::translate("xsync", "Bookmark name for:\n%1").arg(path),
        QLineEdit::Normal,
        defaultLabel,
        &ok);
    if (!ok) return;

    PathBookmark bm;
    bm.name = label.trimmed().isEmpty() ? defaultLabel : label.trimmed();
    bm.path = path;
    sessionStore_->addBookmark(endpoint_, bm);
    updateBookmarkButtonState();
    emit logMessage(QCoreApplication::translate("xsync", "Bookmarked [%1] %2 → %3")
                        .arg(endpoint_.label(), bm.name, bm.path));
}

void FilePane::toggleBookmarkCurrentPath() {
    if (!sessionStore_ || currentPath_.isEmpty()) return;
    if (sessionStore_->hasBookmark(endpoint_, currentPath_)) {
        sessionStore_->removeBookmark(endpoint_, currentPath_);
        updateBookmarkButtonState();
        emit logMessage(QCoreApplication::translate("xsync", "Removed bookmark [%1] %2")
                            .arg(endpoint_.label(), currentPath_));
    } else {
        bookmarkPath(currentPath_);
    }
}

void FilePane::populateBookmarksMenu() {
    if (!bookmarksMenu_) return;
    bookmarksMenu_->clear();
    if (sessionStore_) {
        const auto bms = sessionStore_->bookmarksFor(endpoint_);
        if (bms.empty()) {
            QAction* empty = bookmarksMenu_->addAction(
                QCoreApplication::translate("xsync", "(No bookmarks for %1 yet)").arg(endpoint_.label()));
            empty->setEnabled(false);
        } else {
            for (const PathBookmark& bm : bms) {
                QAction* a = bookmarksMenu_->addAction(
                    IconCache::folderIcon(),
                    QStringLiteral("%1   (%2)").arg(bm.displayName(), bm.path));
                a->setToolTip(bm.path);
                connect(a, &QAction::triggered, this, [this, p = bm.path]() {
                    navigateTo(p, true);
                });
            }
        }
    }
    bookmarksMenu_->addSeparator();
    QAction* addCur = bookmarksMenu_->addAction(
        IconCache::starFilledIcon(), QCoreApplication::translate("xsync", "Bookmark Current Path...\tCtrl+D"));
    addCur->setEnabled(sessionStore_ != nullptr && !currentPath_.isEmpty());
    connect(addCur, &QAction::triggered, this, [this]() { bookmarkPath(currentPath_); });

    QAction* mgr = bookmarksMenu_->addAction(QCoreApplication::translate("xsync", "Manage Bookmarks..."));
    mgr->setEnabled(sessionStore_ != nullptr);
    connect(mgr, &QAction::triggered, this, &FilePane::openBookmarkManager);
}

void FilePane::showBookmarksMenu() {
    if (bookmarksBtn_) {
        bookmarksBtn_->showMenu();
    }
}

void FilePane::openBookmarkManager() {
    if (!sessionStore_) return;
    BookmarkManagerDialog dlg(sessionStore_, endpoint_, currentPath_, this);
    if (dlg.exec() == QDialog::Accepted && !dlg.chosenPath().isEmpty()) {
        navigateTo(dlg.chosenPath(), true);
    }
    updateBookmarkButtonState();
}

void FilePane::reconnect() {
    if (endpoint_.isLocal()) {
        refresh();
        return;
    }

    connected_ = false;
    busy_ = true;
    updateHeaderUi(QCoreApplication::translate("xsync", "Connecting..."));
    emit logMessage(QCoreApplication::translate("xsync", "Connecting to %1...").arg(endpoint_.session.displayAddress()));

    const SessionProfile prof = endpoint_.session;
    const QString desiredStart = currentPath_.isEmpty() ? homePath_ : currentPath_;

    postRemoteOp([this, prof, desiredStart](SshClient& client) {
        QString err;
        bool ok = client.connectToHost(prof, err, &cancelOp_);
        if (!ok) {
            QMetaObject::invokeMethod(
                this,
                [this, err]() {
                    busy_ = false;
                    connected_ = false;
                    updateHeaderUi(QCoreApplication::translate("xsync", "Disconnected"), true);
                    emit logMessage(QCoreApplication::translate("xsync", "Connection failed (%1): %2")
                                        .arg(endpoint_.session.displayAddress(), err));
                },
                Qt::QueuedConnection);
            return;
        }

        EndpointCapabilities caps = ProtocolNegotiator::probeRemote(client, &cancelOp_);
        QString startDir = desiredStart;
        if (startDir.isEmpty()) {
            QString hErr;
            startDir = client.resolveHomeDirectory(hErr, &cancelOp_);
        }
        startDir = normalizeRemotePath(startDir);

        std::vector<FileEntry> entries;
        QString listErr;
        bool listed = client.listDirectory(startDir, entries, listErr, &cancelOp_);
        if (!listed && startDir != QLatin1String("/")) {
            startDir = QStringLiteral("/");
            listed = client.listDirectory(startDir, entries, listErr, &cancelOp_);
        }

        QMetaObject::invokeMethod(
            this,
            [this, caps, startDir, listed, listErr, entries = std::move(entries)]() mutable {
                busy_ = false;
                connected_ = true;
                capabilities_ = caps;
                if (transferMgr_) transferMgr_->cacheCapabilities(endpoint_, caps);
                capBadgeLabel_->setText(caps.summaryBadge());
                if (homePath_.isEmpty()) homePath_ = startDir;
                updateHeaderUi(QCoreApplication::translate("xsync", "Connected"));
                emit logMessage(QCoreApplication::translate("xsync", "Connected to %1 [%2]")
                                    .arg(endpoint_.session.displayAddress(), caps.summaryBadge()));
                if (listed) {
                    applyDirectoryEntries(startDir, std::move(entries));
                } else {
                    emit logMessage(QCoreApplication::translate("xsync", "Directory listing failed: %1").arg(listErr));
                }
            },
            Qt::QueuedConnection);
    });
}

void FilePane::navigateTo(const QString& path, bool recordHistory) {
    if (path.trimmed().isEmpty()) return;

    if (endpoint_.isLocal()) {
        const QString norm = LocalFileSystem::normalizePath(path);
        if (!QDir::isAbsolutePath(norm)) {
            navigateTo(LocalFileSystem::joinPath(currentPath_.isEmpty() ? homePath_ : currentPath_, norm),
                       recordHistory);
            return;
        }

        if (localListingCancel_) localListingCancel_->store(true);
        const auto canceled = std::make_shared<std::atomic<bool>>(false);
        localListingCancel_ = canceled;
        updateHeaderUi(tr("Loading..."));
        using Listing = std::pair<std::vector<FileEntry>, QString>;
        auto* watcher = new QFutureWatcher<Listing>(this);
        connect(watcher, &QFutureWatcher<Listing>::finished, this,
                [this, watcher, canceled, norm, recordHistory]() {
            watcher->deleteLater();
            if (canceled->load()) return;
            localListingCancel_.reset();
            auto [entries, error] = watcher->future().takeResult();
            if (!error.isEmpty()) {
                updateHeaderUi(tr("Error"), true);
                pathBar_->setPath(currentPath_);
                statusLabel_->setToolTip(error);
                emit logMessage(tr("Navigation failed: %1").arg(error));
                return;
            }
            if (recordHistory && !currentPath_.isEmpty() && currentPath_ != norm) {
                if (history_.size() >= 64) history_.erase(history_.begin());
                history_.push_back(currentPath_);
            }
            updateHeaderUi(tr("Ready"));
            applyDirectoryEntries(norm, std::move(entries));
        });
        watcher->setFuture(QtConcurrent::run([norm, canceled]() {
            Listing result;
            if (!canceled->load())
                LocalFileSystem::listDirectory(norm, result.first, result.second, canceled.get());
            return result;
        }));
        return;
    }

    // Remote navigation
    const QString norm = normalizeRemotePath(path);
    if (!connected_) {
        currentPath_ = norm;
        reconnect();
        return;
    }

    const QString prevPath = currentPath_;
    busy_ = true;
    updateHeaderUi(QCoreApplication::translate("xsync", "Loading..."));

    postRemoteOp([this, norm, prevPath, recordHistory](SshClient& client) {
        std::vector<FileEntry> entries;
        QString err;
        bool ok = client.listDirectory(norm, entries, err, &cancelOp_);
        QMetaObject::invokeMethod(
            this,
            [this, norm, prevPath, recordHistory, ok, err, entries = std::move(entries)]() mutable {
                busy_ = false;
                if (!ok) {
                    updateHeaderUi(QCoreApplication::translate("xsync", "Error"), true);
                    pathBar_->setPath(currentPath_);
                    emit logMessage(QCoreApplication::translate("xsync", "Failed to list %1: %2").arg(norm, err));
                    return;
                }
                if (recordHistory && !prevPath.isEmpty() && prevPath != norm) {
                    if (history_.size() > 64) history_.erase(history_.begin());
                    history_.push_back(prevPath);
                }
                updateHeaderUi(QCoreApplication::translate("xsync", "Connected"));
                applyDirectoryEntries(norm, std::move(entries));
            },
            Qt::QueuedConnection);
    });
}

void FilePane::goUp() {
    if (currentPath_.isEmpty()) return;
    const QString parent = endpoint_.isLocal() ? LocalFileSystem::parentPath(currentPath_)
                                               : parentRemotePath(currentPath_);
    if (parent != currentPath_) {
        navigateTo(parent, true);
    }
}

void FilePane::goBack() {
    if (history_.empty()) return;
    QString prev = history_.back();
    history_.pop_back();
    navigateTo(prev, false);
}

void FilePane::goHome() {
    if (!homePath_.isEmpty()) {
        navigateTo(homePath_, true);
    } else if (endpoint_.isLocal()) {
        navigateTo(LocalFileSystem::defaultHomePath(), true);
    } else {
        navigateTo(QStringLiteral("/"), true);
    }
}

void FilePane::requestTransferRefresh() {
    if (transferRefreshPending_) return;
    transferRefreshPending_ = true;
    QTimer::singleShot(250, this, [this]() {
        transferRefreshPending_ = false;
        // Avoid canceling navigation or stacking directory scans on slow SMB/SSH links.
        if (localListingCancel_ || busy_) requestTransferRefresh();
        else refresh();
    });
}

void FilePane::refresh() {
    if (!currentPath_.isEmpty()) {
        navigateTo(currentPath_, false);
    } else if (endpoint_.isRemote()) {
        reconnect();
    }
}

void FilePane::setShowHidden(bool show) {
    proxy_->setShowHidden(show);
    updateFooterSummary();
}

void FilePane::focusFileList() {
    tableView_->setFocus();
}

void FilePane::focusPathBar() {
    if (pathBar_) {
        pathBar_->enterEditMode();
    }
}

std::vector<FileEntry> FilePane::selectedEntries() const {
    return tableView_->selectedEntries();
}

void FilePane::copySelection(bool isCut) {
    tableView_->copySelectionToClipboard(isCut);
}

void FilePane::pasteClipboard() {
    tableView_->pasteFromClipboard();
}

void FilePane::moveEntriesHere(const std::vector<FileEntry>& entries, const QString& targetDir) {
    if (endpoint_.isLocal()) {
        auto* watcher = new QFutureWatcher<MoveResult>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher]() {
            const auto result = watcher->result();
            watcher->deleteLater();
            showMoveResult(result.directories, result.failed, result.firstError);
        });
        watcher->setFuture(QtConcurrent::run([entries, destination = QDir::cleanPath(targetDir)]() {
            return moveEntries(entries, destination, true, LocalFileSystem::renamePath);
        }));
        return;
    }

    if (!targetDir.startsWith('/') || targetDir != targetDir.trimmed() || targetDir.contains('\\')) {
        showMoveResult({}, int(entries.size()), QCoreApplication::translate("xsync", "Invalid path for a direct move."));
        return;
    }
    postRemoteOp([this, entries, destination = normalizeRemotePath(targetDir)](SshClient& client) {
        const auto result = moveEntries(entries, destination, false,
            [this, &client](const QString& source, const QString& target, QString& error) {
                return client.renamePath(source, target, error, &cancelOp_, false);
            });
        QMetaObject::invokeMethod(this, [this, result]() {
            showMoveResult(result.directories, result.failed, result.firstError);
        }, Qt::QueuedConnection);
    });
}

void FilePane::showMoveResult(const QStringList& directories, int failed, const QString& firstError) {
    if (!directories.isEmpty()) emit directoriesChanged(directories);
    if (failed > 0) {
        QMessageBox::warning(this, tr("Move failed"),
            tr("Could not move %1 item(s).\n%2").arg(failed).arg(firstError));
    }
}

void FilePane::onRowDoubleClicked(const QModelIndex& proxyIdx) {
    if (!proxyIdx.isValid()) return;
    const QModelIndex srcIdx = proxy_->mapToSource(proxyIdx);
    const FileEntry* e = model_->entryAt(srcIdx.row());
    if (!e) return;

    if (e->isParentLink) {
        goUp();
    } else if (e->isDir) {
        navigateTo(e->fullPath, true);
    } else {
        // Xftp behavior: double-clicking a file transfers it to the opposite pane!
        emit transferToOppositeRequested(this, {*e});
    }
}

void FilePane::createNewFolder() {
    if (currentPath_.isEmpty()) return;
    bool ok = false;
    const QString name = QInputDialog::getText(
        this, QCoreApplication::translate("xsync", "New Folder"), QCoreApplication::translate("xsync", "Folder name:"), QLineEdit::Normal, {}, &ok);
    if (!ok || name.trimmed().isEmpty()) return;

    if (endpoint_.isLocal()) {
        QString err;
        const QString full = LocalFileSystem::joinPath(currentPath_, name.trimmed());
        if (!LocalFileSystem::mkdir(full, err)) {
            QMessageBox::warning(this, QCoreApplication::translate("xsync", "Error"), err);
        } else {
            refresh();
        }
        return;
    }

    const QString full = joinRemotePath(currentPath_, name.trimmed());
    postRemoteOp([this, full](SshClient& client) {
        QString err;
        bool okMk = client.mkdir(full, 0755, err, &cancelOp_);
        QMetaObject::invokeMethod(
            this,
            [this, okMk, err]() {
                if (!okMk) QMessageBox::warning(this, QCoreApplication::translate("xsync", "Error"), err);
                else refresh();
            },
            Qt::QueuedConnection);
    });
}

void FilePane::renameSelected() {
    const auto sel = selectedEntries();
    if (sel.size() != 1) return;
    const FileEntry& target = sel.front();

    bool ok = false;
    const QString newName = QInputDialog::getText(
        this, QCoreApplication::translate("xsync", "Rename"), QCoreApplication::translate("xsync", "New name:"),
        QLineEdit::Normal, target.name, &ok);
    if (!ok || newName.trimmed().isEmpty() || newName.trimmed() == target.name) return;

    if (endpoint_.isLocal()) {
        QString err;
        const QString dst = LocalFileSystem::joinPath(currentPath_, newName.trimmed());
        if (!LocalFileSystem::renamePath(target.fullPath, dst, err)) {
            QMessageBox::warning(this, QCoreApplication::translate("xsync", "Rename Error"), err);
        } else {
            refresh();
        }
        return;
    }

    const QString oldP = target.fullPath;
    const QString newP = joinRemotePath(currentPath_, newName.trimmed());
    postRemoteOp([this, oldP, newP](SshClient& client) {
        QString err;
        bool okRen = client.renamePath(oldP, newP, err, &cancelOp_);
        QMetaObject::invokeMethod(
            this,
            [this, okRen, err]() {
                if (!okRen) QMessageBox::warning(this, QCoreApplication::translate("xsync", "Rename Error"), err);
                else refresh();
            },
            Qt::QueuedConnection);
    });
}

void FilePane::deleteSelected() {
    const auto sel = selectedEntries();
    if (sel.empty()) return;

    const QString prompt = sel.size() == 1
                               ? QCoreApplication::translate("xsync", "Delete '%1'?").arg(sel.front().name)
                               : QCoreApplication::translate("xsync", "Delete %1 selected items?").arg(sel.size());
    if (QMessageBox::question(this, QCoreApplication::translate("xsync", "Confirm Delete"), prompt,
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    if (endpoint_.isLocal()) {
        QString err;
        for (const FileEntry& e : sel) {
            if (!LocalFileSystem::removePath(e.fullPath, err)) {
                QMessageBox::warning(this, QCoreApplication::translate("xsync", "Delete Error"), err);
                break;
            }
        }
        refresh();
        return;
    }

    postRemoteOp([this, sel](SshClient& client) {
        QString err;
        bool okAll = true;
        for (const FileEntry& e : sel) {
            bool ok = (e.isDir && !e.isSymlink)
                          ? client.removeDirRecursive(e.fullPath, err, &cancelOp_)
                          : client.removeFile(e.fullPath, err, &cancelOp_);
            if (!ok) {
                okAll = false;
                break;
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, okAll, err]() {
                if (!okAll) QMessageBox::warning(this, QCoreApplication::translate("xsync", "Delete Error"), err);
                refresh();
            },
            Qt::QueuedConnection);
    });
}

void FilePane::chmodSelected() {
    if (endpoint_.isLocal()) return;
    const auto sel = selectedEntries();
    if (sel.empty()) return;

    const QString curOctal = QString::number(sel.front().permissions & 07777, 8).rightJustified(3, QLatin1Char('0'));
    bool ok = false;
    const QString modeStr = QInputDialog::getText(
        this, QCoreApplication::translate("xsync", "Change Permissions (chmod)"),
        QCoreApplication::translate("xsync", "Octal mode (e.g. 755 or 644):"), QLineEdit::Normal, curOctal, &ok);
    if (!ok || modeStr.trimmed().isEmpty()) return;

    bool parsed = false;
    uint32_t mode = modeStr.trimmed().toUInt(&parsed, 8);
    if (!parsed) {
        QMessageBox::warning(this, QCoreApplication::translate("xsync", "Invalid Mode"), QCoreApplication::translate("xsync", "Please enter a valid octal mode."));
        return;
    }

    postRemoteOp([this, sel, mode](SshClient& client) {
        QString err;
        bool okAll = true;
        for (const FileEntry& e : sel) {
            if (!client.chmodPath(e.fullPath, mode, err, &cancelOp_)) {
                okAll = false;
                break;
            }
        }
        QMetaObject::invokeMethod(
            this,
            [this, okAll, err]() {
                if (!okAll) QMessageBox::warning(this, QCoreApplication::translate("xsync", "chmod Error"), err);
                refresh();
            },
            Qt::QueuedConnection);
    });
}

void FilePane::openFile(const FileEntry& entry, bool chooseApplication) {
    if (endpoint_.isLocal()) {
        launchFile(entry.fullPath, chooseApplication);
        return;
    }
    if (!connected_) return;

    // Keep successful copies available until the app exits, even if their tabs close.
    static QTemporaryDir previewRoot(QDir::tempPath() + QStringLiteral("/xsync-preview-XXXXXX"));
    QString name = QFileInfo(entry.name).fileName();
    if (name.isEmpty() || name != entry.name || name == QLatin1String(".") || name == QLatin1String("..")) {
        emit logMessage(tr("Could not create a temporary copy for %1.").arg(entry.name));
        return;
    }
#ifdef Q_OS_WIN
    // Keep the extension for file associations and avoid device names or alternate streams.
    static const QRegularExpression invalid(QStringLiteral(R"([<>:"/\\|?*\x00-\x1f])"));
    name.replace(invalid, QStringLiteral("_"));
    while (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' '))) name.chop(1);
    name.prepend(QStringLiteral("preview-"));
#endif
    const QString folder = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!previewRoot.isValid() || !QDir(previewRoot.path()).mkdir(folder)) {
        emit logMessage(tr("Could not create a temporary copy for %1.").arg(entry.name));
        return;
    }

    const QString directory = previewRoot.filePath(folder);
    const QString path = QDir(directory).filePath(name);
    auto downloadDir = std::shared_ptr<QString>(new QString(directory), [](QString* value) {
        if (!value->isEmpty()) QDir(*value).removeRecursively();
        delete value;
    });
    updateHeaderUi(tr("Downloading temporary copy..."));
    const bool useSftp = capabilities_.hasSftp;
    postRemoteOp([this, entry, path, chooseApplication, downloadDir, useSftp](SshClient& client) {
        QString error;
        const bool ok = useSftp
            ? client.downloadFileSftp(entry.fullPath, path, {}, &cancelOp_, error)
            : client.downloadFileScp(entry.fullPath, path, {}, &cancelOp_, error);
        QMetaObject::invokeMethod(this, [this, path, chooseApplication, downloadDir, ok, error]() {
            updateHeaderUi(ok ? tr("Connected") : tr("Error"), !ok);
            if (ok) {
                downloadDir->clear();
                launchFile(path, chooseApplication);
            } else {
                emit logMessage(tr("Could not download temporary copy: %1").arg(error));
            }
        }, Qt::QueuedConnection);
    });
}

void FilePane::launchFile(const QString& path, bool chooseApplication) {
    bool opened = false;
    if (!chooseApplication) {
        opened = QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    } else {
#ifdef Q_OS_WIN
        const QString native = QDir::toNativeSeparators(path);
        OPENASINFO info{};
        info.pcszFile = reinterpret_cast<LPCWSTR>(native.utf16());
        info.oaifInFlags = OAIF_EXEC;
        const HRESULT result = SHOpenWithDialog(reinterpret_cast<HWND>(winId()), &info);
        opened = SUCCEEDED(result) || result == HRESULT_FROM_WIN32(ERROR_CANCELLED);
#else
        #ifdef Q_OS_MACOS
        const QString program = QFileDialog::getOpenFileName(this, tr("Choose an application"),
                                                              QStringLiteral("/Applications"));
#else
        const QString program = QFileDialog::getOpenFileName(this, tr("Choose an application"),
                                                              QStringLiteral("/usr/bin"));
#endif
        if (program.isEmpty()) return;
#ifdef Q_OS_MACOS
        opened = QProcess::startDetached(QStringLiteral("/usr/bin/open"),
                                         {QStringLiteral("-a"), program, path});
#else
        opened = QProcess::startDetached(program, {path});
#endif
#endif
    }
    if (!opened) emit logMessage(tr("Could not open %1.").arg(path));
}

void FilePane::showContextMenu(const QPoint& pos) {
    QMenu menu(this);
    const auto sel = selectedEntries();
    const auto* clicked = model_->entryAt(proxy_->mapToSource(tableView_->indexAt(pos)).row());
    if (clicked && !clicked->isDir && !clicked->isParentLink) {
        menu.addAction(tr("Open"), this, [this, entry = *clicked]() { openFile(entry, false); });
        menu.addAction(tr("Open With..."), this, [this, entry = *clicked]() { openFile(entry, true); });
        menu.addSeparator();
    }

    if (!sel.empty()) {
        QAction* actTransfer = menu.addAction(QCoreApplication::translate("xsync", "Transfer to Opposite Pane"));
        connect(actTransfer, &QAction::triggered, this, [this, sel]() {
            emit transferToOppositeRequested(this, sel);
        });
        menu.addSeparator();

        QAction* actCopy = menu.addAction(QCoreApplication::translate("xsync", "Copy\tCtrl+C"));
        connect(actCopy, &QAction::triggered, this, [this]() { copySelection(false); });
        QAction* actCut = menu.addAction(QCoreApplication::translate("xsync", "Cut\tCtrl+X"));
        connect(actCut, &QAction::triggered, this, [this]() { copySelection(true); });
    }

    QAction* actPaste = menu.addAction(QCoreApplication::translate("xsync", "Paste\tCtrl+V"));
    connect(actPaste, &QAction::triggered, this, &FilePane::pasteClipboard);
    menu.addSeparator();

    QAction* actNewFolder = menu.addAction(QCoreApplication::translate("xsync", "New Folder..."));
    connect(actNewFolder, &QAction::triggered, this, &FilePane::createNewFolder);

    if (sel.size() == 1) {
        QAction* actRename = menu.addAction(QCoreApplication::translate("xsync", "Rename\tF2"));
        connect(actRename, &QAction::triggered, this, &FilePane::renameSelected);
    }
    if (!sel.empty()) {
        QAction* actDel = menu.addAction(QCoreApplication::translate("xsync", "Delete\tDel"));
        connect(actDel, &QAction::triggered, this, &FilePane::deleteSelected);
        if (endpoint_.isRemote()) {
            QAction* actChmod = menu.addAction(QCoreApplication::translate("xsync", "Permissions (chmod)..."));
            connect(actChmod, &QAction::triggered, this, &FilePane::chmodSelected);
        }
        menu.addSeparator();
        if (sel.size() == 1 && sel.front().isDir && sessionStore_) {
            QAction* actBmDir = menu.addAction(
                IconCache::starFilledIcon(), QCoreApplication::translate("xsync", "Bookmark This Folder..."));
            connect(actBmDir, &QAction::triggered, this, [this, entry = sel.front()]() {
                bookmarkPath(entry.fullPath, entry.name);
            });
        }
        QAction* actCopyPath = menu.addAction(QCoreApplication::translate("xsync", "Copy Path"));
        connect(actCopyPath, &QAction::triggered, this, [sel]() {
            QStringList ps;
            for (const FileEntry& e : sel) ps << e.fullPath;
            QApplication::clipboard()->setText(ps.join(QLatin1Char('\n')));
        });
    }

    if (endpoint_.isLocal()) {
        menu.addSeparator();
        QAction* actOpenOs = menu.addAction(QCoreApplication::translate("xsync", "Open in System Explorer"));
        connect(actOpenOs, &QAction::triggered, this, [this]() {
            QDesktopServices::openUrl(QUrl::fromLocalFile(currentPath_));
        });
    }

    menu.addSeparator();
    QAction* actRefresh = menu.addAction(QCoreApplication::translate("xsync", "Refresh\tF5"));
    connect(actRefresh, &QAction::triggered, this, &FilePane::refresh);

    menu.exec(tableView_->viewport()->mapToGlobal(pos));
}

}  // namespace xsync
