#include "ui/TransferQueueWidget.h"

#include "core/TransferManager.h"
#include "ui/IconCache.h"
#include "ui/ThemeManager.h"

#include <QCoreApplication>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QSet>
#include <QShortcut>
#include <QSpinBox>
#include <QStyle>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

namespace xsync {

namespace {

QColor colorForProtocol(TransferProtocol p) {
    return ThemeManager::protocolColor(p);
}

QColor colorForStatus(TransferStatus st) {
    return ThemeManager::statusColor(st);
}

}  // namespace

// ---------------------------------------------------------------------------
// TransferQueueModel
// ---------------------------------------------------------------------------
TransferQueueModel::TransferQueueModel(TransferManager* manager, QObject* parent)
    : QAbstractItemModel(parent), manager_(manager) {
    if (manager) {
        for (const TransferBatch& b : manager->batches()) {
            batchChildren_.insert(b.id, {});
            topItems_.push_back({true, b.id});
        }
        for (const TransferTask& t : manager->tasks()) {
            if (t.batchId > 0 && batchChildren_.contains(t.batchId)) {
                batchChildren_[t.batchId].push_back(t.id);
            } else if (t.batchId == 0) {
                topItems_.push_back({false, t.id});
            }
        }
        connect(manager, &TransferManager::batchAdded, this, &TransferQueueModel::onBatchAdded);
        connect(manager, &TransferManager::batchUpdated, this, &TransferQueueModel::onBatchUpdated);
        connect(manager, &TransferManager::batchRemoved, this, &TransferQueueModel::onBatchRemoved);
        connect(manager, &TransferManager::taskAdded, this, &TransferQueueModel::onTaskAdded);
        connect(manager, &TransferManager::taskUpdated, this, &TransferQueueModel::onTaskUpdated);
        connect(manager, &TransferManager::taskRemoved, this, &TransferQueueModel::onTaskRemoved);
        connect(manager, &TransferManager::finishedEntriesRemoved, this, &TransferQueueModel::onFinishedEntriesRemoved);
        connect(manager, &QObject::destroyed, this, [this]() {
            beginResetModel();
            topItems_.clear();
            batchChildren_.clear();
            endResetModel();
        });
    }
}

int TransferQueueModel::findTopRow(bool isBatch, uint64_t id) const {
    for (size_t i = 0; i < topItems_.size(); ++i) {
        if (topItems_[i].isBatch == isBatch && topItems_[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int TransferQueueModel::findChildRow(uint64_t batchId, uint64_t taskId) const {
    auto it = batchChildren_.constFind(batchId);
    if (it == batchChildren_.constEnd()) return -1;
    const auto& vec = it.value();
    // IDs are assigned in insertion order and never change on retries.
    const auto pos = std::lower_bound(vec.begin(), vec.end(), taskId);
    return pos != vec.end() && *pos == taskId ? static_cast<int>(pos - vec.begin()) : -1;
}

QModelIndex TransferQueueModel::index(int row, int column, const QModelIndex& parent) const {
    if (row < 0 || column < 0 || column >= ColCount) return {};
    if (!parent.isValid()) {
        if (static_cast<size_t>(row) >= topItems_.size()) return {};
        return createIndex(row, column, static_cast<quintptr>(0));
    }
    if (parent.internalId() != 0) return {};  // Depth capped at 2
    if (parent.row() < 0 || static_cast<size_t>(parent.row()) >= topItems_.size()) return {};
    const TopEntry& te = topItems_[static_cast<size_t>(parent.row())];
    if (!te.isBatch) return {};
    const auto it = batchChildren_.constFind(te.id);
    if (it == batchChildren_.constEnd() || static_cast<size_t>(row) >= it.value().size()) return {};
    return createIndex(row, column, static_cast<quintptr>(te.id));
}

QModelIndex TransferQueueModel::parent(const QModelIndex& child) const {
    if (!child.isValid()) return {};
    const quintptr bid = child.internalId();
    if (bid == 0) return {};
    const int topRow = findTopRow(true, static_cast<uint64_t>(bid));
    if (topRow < 0) return {};
    return createIndex(topRow, 0, static_cast<quintptr>(0));
}

int TransferQueueModel::rowCount(const QModelIndex& parent) const {
    if (parent.column() > 0) return 0;
    if (!parent.isValid()) {
        return static_cast<int>(topItems_.size());
    }
    if (parent.internalId() != 0) return 0;
    if (parent.row() < 0 || static_cast<size_t>(parent.row()) >= topItems_.size()) return 0;
    const TopEntry& te = topItems_[static_cast<size_t>(parent.row())];
    if (!te.isBatch) return 0;
    const auto children = batchChildren_.constFind(te.id);
    return children == batchChildren_.constEnd() ? 0 : static_cast<int>(children->size());
}

int TransferQueueModel::columnCount(const QModelIndex& /*parent*/) const {
    return ColCount;
}

bool TransferQueueModel::isBatchIndex(const QModelIndex& idx) const {
    if (!idx.isValid() || idx.internalId() != 0) return false;
    if (idx.row() < 0 || static_cast<size_t>(idx.row()) >= topItems_.size()) return false;
    return topItems_[static_cast<size_t>(idx.row())].isBatch;
}

uint64_t TransferQueueModel::idForIndex(const QModelIndex& idx) const {
    if (!idx.isValid()) return 0;
    const quintptr bid = idx.internalId();
    if (bid == 0) {
        if (idx.row() < 0 || static_cast<size_t>(idx.row()) >= topItems_.size()) return 0;
        return topItems_[static_cast<size_t>(idx.row())].id;
    }
    const auto it = batchChildren_.constFind(static_cast<uint64_t>(bid));
    if (it == batchChildren_.constEnd() || idx.row() < 0 ||
        static_cast<size_t>(idx.row()) >= it.value().size()) {
        return 0;
    }
    return it.value()[static_cast<size_t>(idx.row())];
}

const TransferBatch* TransferQueueModel::batchForIndex(const QModelIndex& idx) const {
    if (!manager_ || !isBatchIndex(idx)) return nullptr;
    return manager_->findBatch(idForIndex(idx));
}

const TransferTask* TransferQueueModel::taskForIndex(const QModelIndex& idx) const {
    if (!manager_ || !idx.isValid() || isBatchIndex(idx)) return nullptr;
    return manager_->findTask(idForIndex(idx));
}

QVariant TransferQueueModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid()) return {};
    if (role == RoleIsBatch) return isBatchIndex(index);
    if (role == RoleItemId) return QVariant::fromValue<qulonglong>(idForIndex(index));

    if (const TransferBatch* b = batchForIndex(index)) {
        if (role == RoleProgressPercent) return b->progressPercent;
        if (role == RoleStatusInt) return static_cast<int>(b->status);
        if (role == RoleErrorText) return b->errorMessage;

        if (role == Qt::DecorationRole && index.column() == ColItem) {
            return IconCache::folderIcon();
        }
        if (role == Qt::ForegroundRole) {
            if (index.column() == ColProtocol) return colorForProtocol(b->activeProtocol);
            if (index.column() == ColFiles && b->failedFiles > 0) return ThemeManager::errorTextColor();
            if (index.column() == ColStatus) {
                QColor c = colorForStatus(b->status);
                if (c.isValid()) return c;
            }
        }
        if (role == Qt::DisplayRole) {
            switch (index.column()) {
                case ColItem:
                    return b->itemName;
                case ColFiles:
                    if (b->isScanning) return QCoreApplication::translate("xsync", "Scanning...");
                    if (b->wholeDirectory) return QStringLiteral("—");
                    if (b->failedFiles > 0) {
                        return QCoreApplication::translate("xsync", "%1 / %2 (%3 err)")
                            .arg(b->completedFiles).arg(b->totalFiles).arg(b->failedFiles);
                    }
                    return QStringLiteral("%1 / %2").arg(b->completedFiles).arg(b->totalFiles);
                case ColRoute:
                    return QStringLiteral("%1 → %2").arg(b->sourceEndpoint.label(), b->destEndpoint.label());
                case ColProtocol:
                    return !b->protocolSelected ? QStringLiteral("—") : protocolToString(b->activeProtocol);
                case ColProgress:
                    return QStringLiteral("%1%").arg(b->progressPercent);
                case ColSize:
                    if (b->totalBytes > 0) {
                        return QStringLiteral("%1 / %2")
                            .arg(formatBytes(b->transferredBytes), formatBytes(b->totalBytes));
                    }
                    return QStringLiteral("--");
                case ColSpeed:
                    return formatSpeed(b->speedBytesPerSec);
                case ColEta:
                    if (b->status != TransferStatus::Running || b->totalBytes <= b->transferredBytes) {
                        return QStringLiteral("--");
                    }
                    return formatEta(b->totalBytes - b->transferredBytes, b->speedBytesPerSec);
                case ColStatus:
                    return b->statusMessage.isEmpty() ? transferStatusToString(b->status) : b->statusMessage;
                default:
                    return {};
            }
        }
        if (role == Qt::ToolTipRole) {
            QString tip = QCoreApplication::translate("xsync", "Folder: %1\nFrom: %2:%3\nTo: %4:%5\nFiles: %6/%7 completed (%8 failed, %9 paused)")
                              .arg(b->itemName, b->sourceEndpoint.label(), b->sourcePath,
                                   b->destEndpoint.label(), b->destDir)
                              .arg(b->completedFiles).arg(b->totalFiles)
                              .arg(b->failedFiles).arg(b->pausedFiles);
            if (b->wholeDirectory) tip = b->sourcePath + QStringLiteral(" → ") + b->destDir + '\n' + b->statusMessage;
            if (!b->errorMessage.isEmpty()) {
                tip += QCoreApplication::translate("xsync", "\nFirst error: %1").arg(b->errorMessage);
            }
            if (!b->backupPath.isEmpty())
                tip += QStringLiteral("\n") + QCoreApplication::translate("xsync", "Original folder saved as %1").arg(b->backupPath);
            return tip;
        }
        return {};
    }

    if (const TransferTask* t = taskForIndex(index)) {
        if (role == RoleProgressPercent) return t->progressPercent;
        if (role == RoleStatusInt) return static_cast<int>(t->status);
        if (role == RoleErrorText) return t->errorMessage;

        if (role == Qt::DecorationRole && index.column() == ColItem) {
            if (t->isDir) return IconCache::folderIcon();
            FileEntry tmp;
            tmp.name = t->itemName;
            return IconCache::iconForEntry(tmp);
        }
        if (role == Qt::ForegroundRole) {
            if (index.column() == ColProtocol) return colorForProtocol(t->activeProtocol);
            if (index.column() == ColStatus) {
                QColor c = colorForStatus(t->status);
                if (c.isValid()) return c;
            }
        }
        if (role == Qt::DisplayRole) {
            switch (index.column()) {
                case ColItem:
                    return t->relativePath.isEmpty() ? t->itemName : t->relativePath;
                case ColFiles:
                    if (t->isDir) return QStringLiteral("—");
                    return t->status == TransferStatus::Failed ? QCoreApplication::translate("xsync", "1 (err)") : QStringLiteral("1");
                case ColRoute:
                    return QStringLiteral("%1 → %2").arg(t->sourceEndpoint.label(), t->destEndpoint.label());
                case ColProtocol:
                    return t->protocolSelected ? protocolToString(t->activeProtocol) : QStringLiteral("—");
                case ColProgress:
                    return QStringLiteral("%1%").arg(t->progressPercent);
                case ColSize:
                    if (t->totalBytes > 0) {
                        return QStringLiteral("%1 / %2")
                            .arg(formatBytes(t->transferredBytes), formatBytes(t->totalBytes));
                    }
                    return t->transferredBytes > 0 ? formatBytes(t->transferredBytes) : QStringLiteral("0 B");
                case ColSpeed:
                    return formatSpeed(t->speedBytesPerSec);
                case ColEta:
                    if (t->status != TransferStatus::Running || t->totalBytes <= t->transferredBytes) {
                        return QStringLiteral("--");
                    }
                    return formatEta(t->totalBytes - t->transferredBytes, t->speedBytesPerSec);
                case ColStatus:
                    if (t->status == TransferStatus::Failed && !t->errorMessage.isEmpty()) {
                        return QCoreApplication::translate("xsync", "Error: %1").arg(t->errorMessage);
                    }
                    return t->statusMessage.isEmpty() ? transferStatusToString(t->status) : t->statusMessage;
                default:
                    return {};
            }
        }
        if (role == Qt::ToolTipRole) {
            QString tip = QCoreApplication::translate("xsync", "File: %1\nFrom: %2:%3\nTo: %4:%5\nProtocol: %6\nStatus: %7")
                              .arg(t->itemName, t->sourceEndpoint.label(), t->sourcePath,
                                   t->destEndpoint.label(), t->destDir,
                                   protocolToString(t->activeProtocol),
                                   transferStatusToString(t->status));
            if (!t->errorMessage.isEmpty()) {
                tip += QCoreApplication::translate("xsync", "\nError Details: %1").arg(t->errorMessage);
            }
            return tip;
        }
    }

    return {};
}

QVariant TransferQueueModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole) return {};
    switch (section) {
        case ColItem: return QCoreApplication::translate("xsync", "Item / File");
        case ColFiles: return QCoreApplication::translate("xsync", "Files");
        case ColRoute: return QCoreApplication::translate("xsync", "Route");
        case ColProtocol: return QCoreApplication::translate("xsync", "Protocol");
        case ColProgress: return QCoreApplication::translate("xsync", "Progress");
        case ColSize: return QCoreApplication::translate("xsync", "Size");
        case ColSpeed: return QCoreApplication::translate("xsync", "Speed");
        case ColEta: return QStringLiteral("ETA");
        case ColStatus: return QCoreApplication::translate("xsync", "Status / Error");
        default: return {};
    }
}

void TransferQueueModel::onBatchAdded(const TransferBatch& b) {
    const int row = static_cast<int>(topItems_.size());
    beginInsertRows(QModelIndex(), row, row);
    batchChildren_.insert(b.id, {});
    topItems_.push_back({true, b.id});
    endInsertRows();
}

void TransferQueueModel::onBatchUpdated(const TransferBatch& b) {
    const int row = findTopRow(true, b.id);
    if (row < 0) return;
    emit dataChanged(index(row, 0), index(row, ColCount - 1));
}

void TransferQueueModel::onBatchRemoved(uint64_t batchId) {
    const int row = findTopRow(true, batchId);
    if (row < 0) return;
    beginRemoveRows(QModelIndex(), row, row);
    batchChildren_.remove(batchId);
    topItems_.erase(topItems_.begin() + row);
    endRemoveRows();
}

void TransferQueueModel::onFinishedEntriesRemoved(const QSet<uint64_t>& taskIds,
                                                  const QSet<uint64_t>& batchIds) {
    const auto selected = [&](const TopEntry& entry) {
        return entry.isBatch ? batchIds.contains(entry.id) : taskIds.contains(entry.id);
    };
    // Remove contiguous spans of top-level rows. Qt removes every child with
    // its parent and preserves persistent indexes belonging to surviving rows.
    for (int last = static_cast<int>(topItems_.size()) - 1; last >= 0;) {
        if (!selected(topItems_[last])) {
            --last;
            continue;
        }
        int first = last;
        while (first > 0 && selected(topItems_[first - 1])) --first;
        beginRemoveRows({}, first, last);
        for (int row = first; row <= last; ++row) {
            const auto& entry = topItems_[row];
            if (entry.isBatch) batchChildren_.remove(entry.id);
        }
        topItems_.erase(topItems_.begin() + first, topItems_.begin() + last + 1);
        endRemoveRows();
        last = first - 1;
    }
}

void TransferQueueModel::onTaskAdded(const TransferTask& t) {
    if (t.batchId > 0) {
        const int parentRow = findTopRow(true, t.batchId);
        if (parentRow < 0) return;
        const QModelIndex parentIdx = index(parentRow, 0);
        auto& children = batchChildren_[t.batchId];
        const int row = static_cast<int>(children.size());
        beginInsertRows(parentIdx, row, row);
        children.push_back(t.id);
        endInsertRows();
        return;
    }

    const int row = static_cast<int>(topItems_.size());
    beginInsertRows(QModelIndex(), row, row);
    topItems_.push_back({false, t.id});
    endInsertRows();
}

void TransferQueueModel::onTaskUpdated(const TransferTask& t) {
    if (t.batchId > 0) {
        const int parentRow = findTopRow(true, t.batchId);
        const int childRow = findChildRow(t.batchId, t.id);
        if (parentRow >= 0 && childRow >= 0) {
            const QModelIndex pIdx = index(parentRow, 0);
            emit dataChanged(index(childRow, 0, pIdx), index(childRow, ColCount - 1, pIdx));
        }
    } else {
        const int row = findTopRow(false, t.id);
        if (row >= 0) {
            emit dataChanged(index(row, 0), index(row, ColCount - 1));
        }
    }
}

void TransferQueueModel::onTaskRemoved(uint64_t taskId, uint64_t batchId) {
    if (batchId > 0) {
        const int parentRow = findTopRow(true, batchId);
        const int childRow = findChildRow(batchId, taskId);
        if (parentRow < 0 || childRow < 0) return;
        beginRemoveRows(index(parentRow, 0), childRow, childRow);
        auto& children = batchChildren_[batchId];
        children.erase(children.begin() + childRow);
    } else {
        const int row = findTopRow(false, taskId);
        if (row < 0) return;
        beginRemoveRows({}, row, row);
        topItems_.erase(topItems_.begin() + row);
    }
    endRemoveRows();
}

// ---------------------------------------------------------------------------
// TransferQueueFilterProxy
// ---------------------------------------------------------------------------
TransferQueueFilterProxy::TransferQueueFilterProxy(QObject* parent)
    : QSortFilterProxyModel(parent) {
    setRecursiveFilteringEnabled(true);
    setDynamicSortFilter(true);
}

void TransferQueueFilterProxy::setFilterMode(FilterMode mode) {
    if (mode_ == mode) return;
    mode_ = mode;
    invalidateFilter();
}

bool TransferQueueFilterProxy::matchesStatus(TransferStatus st) const {
    switch (mode_) {
        case FilterAll: return true;
        case FilterActive:
            return st == TransferStatus::Queued || st == TransferStatus::Negotiating ||
                   st == TransferStatus::Running || st == TransferStatus::Scanning;
        case FilterPaused:
            return st == TransferStatus::Paused;
        case FilterFailed:
            return st == TransferStatus::Failed;
    }
    return true;
}

bool TransferQueueFilterProxy::filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const {
    if (mode_ == FilterAll) return true;
    const QModelIndex idx = sourceModel()->index(sourceRow, 0, sourceParent);
    if (!idx.isValid()) return false;
    const auto st = static_cast<TransferStatus>(idx.data(TransferQueueModel::RoleStatusInt).toInt());
    return matchesStatus(st);
}

// ---------------------------------------------------------------------------
// ProgressBarDelegate
// ---------------------------------------------------------------------------
QSize ProgressBarDelegate::sizeHint(const QStyleOptionViewItem& option,
                                    const QModelIndex& index) const {
    QSize sz = QStyledItemDelegate::sizeHint(option, index);
    sz.setHeight(std::max(28, sz.height()));
    return sz;
}

void ProgressBarDelegate::paint(QPainter* painter,
                                const QStyleOptionViewItem& option,
                                const QModelIndex& index) const {
    const int pct = qBound(0, index.data(TransferQueueModel::RoleProgressPercent).toInt(), 100);
    const auto st = static_cast<TransferStatus>(index.data(TransferQueueModel::RoleStatusInt).toInt());

    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);
    opt.text.clear();
    opt.icon = QIcon();
    const QStyle* style = opt.widget ? opt.widget->style() : QApplication::style();

    painter->save();
    // Draw item background (alternating rows, hover, active/inactive selection) via QStyle
    style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, painter, opt.widget);

    const ProgressBarColors colors = ThemeManager::progressColors();
    const QRect barRect = option.rect.adjusted(4, 4, -4, -4);
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setPen(colors.border);
    painter->setBrush(colors.track);
    painter->drawRoundedRect(barRect, 4, 4);

    QRect fill;
    if (pct > 0) {
        fill = barRect.adjusted(1, 1, -1, -1);
        fill.setWidth(std::max(3, (fill.width() * pct) / 100));
        QColor barColor = colors.fillRunning;
        if (st == TransferStatus::Failed) barColor = colors.fillFailed;
        else if (st == TransferStatus::Paused) barColor = colors.fillPaused;
        else if (st == TransferStatus::Completed || pct >= 100) barColor = colors.fillCompleted;
        painter->setPen(Qt::NoPen);
        painter->setBrush(barColor);
        painter->drawRoundedRect(fill, 3, 3);
    }

    const QString label = (st == TransferStatus::Scanning)
                              ? QCoreApplication::translate("xsync", "Scan")
                              : (st == TransferStatus::Paused ? QCoreApplication::translate("xsync", "%1% (Paused)").arg(pct)
                                                              : QStringLiteral("%1%").arg(pct));

    // Crisp contrast on both unfilled track and filled bar in Dark AND Light modes
    painter->setPen(colors.textOnTrack);
    painter->drawText(barRect, Qt::AlignCenter, label);
    if (pct > 0 && fill.isValid()) {
        painter->setClipRect(fill);
        painter->setPen(colors.textOnFill);
        painter->drawText(barRect, Qt::AlignCenter, label);
    }
    painter->restore();
}

// ---------------------------------------------------------------------------
// TransferQueueWidget
// ---------------------------------------------------------------------------
TransferQueueWidget::TransferQueueWidget(TransferManager* manager, QWidget* parent)
    : QWidget(parent), manager_(manager) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Granular Xftp-style control bar (uniform 28px tier)
    auto* bar = new QHBoxLayout();
    bar->setContentsMargins(8, 6, 8, 6);
    bar->setSpacing(6);

    pauseSelBtn_ = new QPushButton(QCoreApplication::translate("xsync", "Pause"), this);
    pauseSelBtn_->setMinimumWidth(72);
    pauseSelBtn_->setToolTip(QCoreApplication::translate("xsync", "Pause selected files or folder"));
    connect(pauseSelBtn_, &QPushButton::clicked, this, &TransferQueueWidget::pauseSelected);

    resumeSelBtn_ = new QPushButton(QCoreApplication::translate("xsync", "Resume"), this);
    resumeSelBtn_->setMinimumWidth(72);
    resumeSelBtn_->setToolTip(QCoreApplication::translate("xsync", "Resume selected paused files or folder"));
    connect(resumeSelBtn_, &QPushButton::clicked, this, &TransferQueueWidget::resumeSelected);

    removeSelBtn_ = new QPushButton(QCoreApplication::translate("xsync", "Delete"), this);
    removeSelBtn_->setProperty("variant", QStringLiteral("danger"));
    removeSelBtn_->setMinimumWidth(72);
    removeSelBtn_->setToolTip(QCoreApplication::translate("xsync", "Cancel & remove selected files or folder from queue (Del)"));
    connect(removeSelBtn_, &QPushButton::clicked, this, &TransferQueueWidget::removeSelected);

    auto* divider = new QFrame(this);
    divider->setObjectName(QStringLiteral("toolbarDivider"));
    divider->setFixedSize(1, 18);

    auto* retryBtn = new QPushButton(QCoreApplication::translate("xsync", "Retry Failed"), this);
    retryBtn->setMinimumWidth(88);
    retryBtn->setToolTip(QCoreApplication::translate("xsync", "Retry selected failed items (or all failed items)"));
    connect(retryBtn, &QPushButton::clicked, this, &TransferQueueWidget::retrySelectedOrFailed);

    auto* clearBtn = new QPushButton(QCoreApplication::translate("xsync", "Clear Done"), this);
    clearBtn->setMinimumWidth(84);
    connect(clearBtn, &QPushButton::clicked, this, [this]() {
        if (manager_) manager_->clearFinished();
    });

    pauseAllBtn_ = new QPushButton(QCoreApplication::translate("xsync", "Pause All"), this);
    pauseAllBtn_->setObjectName(QStringLiteral("pauseAllBtn"));
    pauseAllBtn_->setMinimumWidth(108);
    connect(pauseAllBtn_, &QPushButton::clicked, this, [this]() {
        if (!manager_) return;
        manager_->setPaused(!manager_->isPaused());
    });
    const auto syncPauseButton = [this]() {
        if (!manager_) return;
        const bool next = manager_->isPaused();
        if (pauseAllBtn_->property("active").isValid() && pauseAllBtn_->property("active").toBool() == next) return;
        pauseAllBtn_->setText(next ? QCoreApplication::translate("xsync", "Resume All") : QCoreApplication::translate("xsync", "Pause All"));
        pauseAllBtn_->setProperty("active", next);
        pauseAllBtn_->style()->unpolish(pauseAllBtn_);
        pauseAllBtn_->style()->polish(pauseAllBtn_);
        pauseAllBtn_->update();
    };
    if (manager_) connect(manager_, &TransferManager::queueStatsChanged, this, syncPauseButton);
    syncPauseButton();
    pauseSelBtn_->setObjectName(QStringLiteral("pauseSelectedBtn"));
    resumeSelBtn_->setObjectName(QStringLiteral("resumeSelectedBtn"));
    removeSelBtn_->setObjectName(QStringLiteral("removeSelectedBtn"));
    for (auto* button : {pauseSelBtn_, resumeSelBtn_, removeSelBtn_, pauseAllBtn_})
        button->setFocusPolicy(Qt::TabFocus);

    filterCombo_ = new QComboBox(this);
    filterCombo_->setObjectName(QStringLiteral("queueFilterCombo"));
    filterCombo_->addItem(QCoreApplication::translate("xsync", "Show: All"), static_cast<int>(TransferQueueFilterProxy::FilterAll));
    filterCombo_->addItem(QCoreApplication::translate("xsync", "Show: Active"), static_cast<int>(TransferQueueFilterProxy::FilterActive));
    filterCombo_->addItem(QCoreApplication::translate("xsync", "Show: Paused"), static_cast<int>(TransferQueueFilterProxy::FilterPaused));
    filterCombo_->addItem(QCoreApplication::translate("xsync", "Show: Failed Only"), static_cast<int>(TransferQueueFilterProxy::FilterFailed));
    filterCombo_->ensurePolished();
    {
        int maxAdv = 0;
        const QFontMetrics fm(filterCombo_->font());
        for (int i = 0; i < filterCombo_->count(); ++i) {
            maxAdv = std::max(maxAdv, fm.horizontalAdvance(filterCombo_->itemText(i)));
        }
        filterCombo_->setMinimumWidth(std::max(160, maxAdv + 52));
    }
    ThemeManager::polishComboBox(filterCombo_);

    concurSpin_ = new QSpinBox(this);
    concurSpin_->setObjectName(QStringLiteral("queueConcurSpin"));
    concurSpin_->setRange(1, 8);
    concurSpin_->setValue(manager_ ? manager_->maxConcurrent() : 3);
    concurSpin_->setPrefix(QCoreApplication::translate("xsync", "Workers: "));
    concurSpin_->ensurePolished();
    concurSpin_->setMinimumWidth(
        std::max(120, concurSpin_->fontMetrics().horizontalAdvance(QCoreApplication::translate("xsync", "Workers: 8")) + 44));
    connect(concurSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int n) {
        if (manager_) manager_->setMaxConcurrent(n);
    });

    bar->addWidget(pauseSelBtn_);
    bar->addWidget(resumeSelBtn_);
    bar->addWidget(removeSelBtn_);
    bar->addWidget(divider);
    bar->addWidget(retryBtn);
    bar->addWidget(clearBtn);
    bar->addWidget(pauseAllBtn_);
    bar->addStretch(1);
    bar->addWidget(filterCombo_);
    bar->addWidget(concurSpin_);
    root->addLayout(bar);

    model_ = new TransferQueueModel(manager_, this);
    proxy_ = new TransferQueueFilterProxy(this);
    proxy_->setSourceModel(model_);

    connect(filterCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        proxy_->setFilterMode(
            static_cast<TransferQueueFilterProxy::FilterMode>(filterCombo_->currentData().toInt()));
        if (filterCombo_->currentData().toInt() == static_cast<int>(TransferQueueFilterProxy::FilterFailed)) {
            view_->expandAll();
        }
    });

    view_ = new QTreeView(this);
    view_->setModel(proxy_);
    view_->setItemDelegateForColumn(TransferQueueModel::ColProgress, new ProgressBarDelegate(view_));
    view_->setSelectionBehavior(QAbstractItemView::SelectRows);
    view_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    view_->setAlternatingRowColors(true);
    view_->setUniformRowHeights(true);
    view_->setRootIsDecorated(true);
    view_->setContextMenuPolicy(Qt::CustomContextMenu);
    view_->header()->setStretchLastSection(true);
    view_->header()->setHighlightSections(false);
    view_->setColumnWidth(TransferQueueModel::ColItem, 230);
    view_->setColumnWidth(TransferQueueModel::ColFiles, 92);
    view_->setColumnWidth(TransferQueueModel::ColRoute, 155);
    view_->setColumnWidth(TransferQueueModel::ColProtocol, 96);
    view_->setColumnWidth(TransferQueueModel::ColProgress, 124);
    view_->setColumnWidth(TransferQueueModel::ColSize, 124);
    view_->setColumnWidth(TransferQueueModel::ColSpeed, 86);
    view_->setColumnWidth(TransferQueueModel::ColEta, 62);

    connect(view_, &QWidget::customContextMenuRequested, this, &TransferQueueWidget::showContextMenu);
    connect(view_, &QTreeView::doubleClicked, this, &TransferQueueWidget::showErrorDetails);
    connect(view_->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &TransferQueueWidget::updateButtonStates);
    connect(proxy_, &QAbstractItemModel::dataChanged, this, [this](const QModelIndex& first) {
        if (view_->selectionModel()->isSelected(first)) updateButtonStates();
    });
    connect(proxy_, &QAbstractItemModel::rowsRemoved, this, &TransferQueueWidget::updateButtonStates);
    connect(proxy_, &QAbstractItemModel::modelReset, this, &TransferQueueWidget::updateButtonStates);

    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this, [this](bool) {
        if (view_ && view_->viewport()) {
            view_->viewport()->update();
        }
    });

    auto* delSc = new QShortcut(QKeySequence::Delete, view_);
    delSc->setContext(Qt::WidgetWithChildrenShortcut);
    connect(delSc, &QShortcut::activated, this, &TransferQueueWidget::removeSelected);

    root->addWidget(view_, 1);
    updateButtonStates();
}

void TransferQueueWidget::selectTransfer(bool batch, uint64_t id) {
    filterCombo_->setCurrentIndex(filterCombo_->findData(TransferQueueFilterProxy::FilterAll));
    for (int row = 0; row < proxy_->rowCount(); ++row) {
        const auto index = proxy_->index(row, TransferQueueModel::ColItem);
        if (index.data(TransferQueueModel::RoleIsBatch).toBool() != batch ||
            index.data(TransferQueueModel::RoleItemId).toULongLong() != id) continue;
        view_->selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        view_->scrollTo(index);
        break;
    }
}

void TransferQueueWidget::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event && (event->type() == QEvent::StyleChange || event->type() == QEvent::PaletteChange)) {
        if (view_ && view_->viewport()) {
            view_->viewport()->update();
        }
    }
}

void TransferQueueWidget::updateButtonStates() {
    const auto sel = collectSelection();
    bool canPause = false;
    bool canResume = false;
    const auto check = [&](TransferStatus status) {
        canPause |= status == TransferStatus::Queued || status == TransferStatus::Running ||
                    status == TransferStatus::Negotiating || status == TransferStatus::Scanning;
        canResume |= status == TransferStatus::Paused;
    };
    if (manager_) {
        for (const auto id : sel.taskIds) {
            if (const auto* task = manager_->findTask(id)) check(task->status);
            canResume |= manager_->isPausing(id);
        }
        for (const auto id : sel.batchIds) {
            if (const auto* batch = manager_->findBatch(id)) {
                check(batch->status);
                canResume |= batch->pausedFiles > 0 || manager_->isBatchPaused(id);
            }
        }
    }
    pauseSelBtn_->setEnabled(canPause);
    resumeSelBtn_->setEnabled(canResume);
    removeSelBtn_->setEnabled(!sel.taskIds.empty() || !sel.batchIds.empty());
}

TransferQueueWidget::SelectionSet TransferQueueWidget::collectSelection() const {
    SelectionSet sel;
    if (!view_ || !view_->selectionModel()) return sel;

    QSet<uint64_t> seenBatches;
    QSet<uint64_t> seenTasks;
    // Some platforms select only the current cell when focus moves to the
    // toolbar. Use actual selected indexes, never an unselected current row.
    for (const QModelIndex& proxyIdx : view_->selectionModel()->selectedIndexes()) {
        const QModelIndex srcIdx = proxy_->mapToSource(proxyIdx);
        if (!srcIdx.isValid()) continue;
        if (model_->isBatchIndex(srcIdx)) {
            uint64_t bid = model_->idForIndex(srcIdx);
            if (!seenBatches.contains(bid)) {
                seenBatches.insert(bid);
                sel.batchIds.push_back(bid);
            }
        } else {
            uint64_t tid = model_->idForIndex(srcIdx);
            if (!seenTasks.contains(tid)) {
                seenTasks.insert(tid);
                sel.taskIds.push_back(tid);
            }
        }
    }
    return sel;
}

void TransferQueueWidget::pauseSelected() {
    if (!manager_) return;
    const auto sel = collectSelection();
    for (uint64_t bid : sel.batchIds) manager_->pauseBatch(bid);
    for (uint64_t tid : sel.taskIds) manager_->pauseTask(tid);
    updateButtonStates();
}

void TransferQueueWidget::resumeSelected() {
    if (!manager_) return;
    const auto sel = collectSelection();
    for (uint64_t bid : sel.batchIds) manager_->resumeBatch(bid);
    for (uint64_t tid : sel.taskIds) manager_->resumeTask(tid);
    updateButtonStates();
}

void TransferQueueWidget::cancelSelected() {
    if (!manager_) return;
    const auto sel = collectSelection();
    for (uint64_t bid : sel.batchIds) manager_->cancelBatch(bid);
    for (uint64_t tid : sel.taskIds) manager_->cancelTask(tid);
}

void TransferQueueWidget::removeSelected() {
    if (!manager_) return;
    const auto sel = collectSelection();
    // Remove individual tasks first, then batches (safe even if both parent & child selected)
    for (uint64_t tid : sel.taskIds) manager_->removeTask(tid);
    for (uint64_t bid : sel.batchIds) manager_->removeBatch(bid);
}

void TransferQueueWidget::retrySelectedOrFailed() {
    if (!manager_) return;
    const auto sel = collectSelection();
    bool retriedAny = false;
    for (uint64_t bid : sel.batchIds) {
        manager_->retryFailedInBatch(bid);
        retriedAny = true;
    }
    for (uint64_t tid : sel.taskIds) {
        if (const TransferTask* t = manager_->findTask(tid)) {
            if (t->status == TransferStatus::Failed || t->status == TransferStatus::Canceled) {
                manager_->retryTask(tid);
                retriedAny = true;
            }
        }
    }
    if (!retriedAny) {
        manager_->retryAllFailed();
    }
}

void TransferQueueWidget::showErrorDetails(const QModelIndex& proxyIdx) {
    if (!proxyIdx.isValid()) return;
    const QModelIndex srcIdx = proxy_->mapToSource(proxyIdx);
    if (!srcIdx.isValid()) return;

    if (const TransferTask* t = model_->taskForIndex(srcIdx)) {
        if (t->status != TransferStatus::Failed && t->errorMessage.isEmpty()) return;
        const QString detail = QStringLiteral(
                                   "File: %1\n"
                                   "Source: %2:%3\n"
                                   "Destination: %4:%5\n"
                                   "Protocol: %6\n\n"
                                   "Error:\n%7")
                                   .arg(t->relativePath.isEmpty() ? t->itemName : t->relativePath,
                                        t->sourceEndpoint.label(), t->sourcePath,
                                        t->destEndpoint.label(), t->destDir,
                                        protocolToString(t->activeProtocol),
                                        t->errorMessage.isEmpty() ? t->statusMessage : t->errorMessage);
        QMessageBox box(QMessageBox::Warning, QCoreApplication::translate("xsync", "File Transfer Error"), detail,
                        QMessageBox::Ok, this);
        QPushButton* copyBtn = box.addButton(QCoreApplication::translate("xsync", "Copy Error"), QMessageBox::ActionRole);
        box.exec();
        if (box.clickedButton() == copyBtn) {
            QApplication::clipboard()->setText(detail);
        }
    } else if (const TransferBatch* b = model_->batchForIndex(srcIdx)) {
        if (b->failedFiles > 0) {
            view_->expand(proxyIdx);
        } else if (!b->errorMessage.isEmpty()) {
            QMessageBox::warning(this, QCoreApplication::translate("xsync", "Directory Transfer Error"), b->errorMessage);
        }
    }
}

void TransferQueueWidget::showContextMenu(const QPoint& pos) {
    QMenu menu(this);
    const auto sel = collectSelection();
    const bool hasSel = !sel.batchIds.empty() || !sel.taskIds.empty();

    if (hasSel) {
        menu.addAction(QCoreApplication::translate("xsync", "Pause Selected"), this, &TransferQueueWidget::pauseSelected);
        menu.addAction(QCoreApplication::translate("xsync", "Resume Selected"), this, &TransferQueueWidget::resumeSelected);
        menu.addAction(QCoreApplication::translate("xsync", "Retry Failed Selected"), this, &TransferQueueWidget::retrySelectedOrFailed);
        menu.addAction(QCoreApplication::translate("xsync", "Cancel Selected"), this, &TransferQueueWidget::cancelSelected);
        menu.addSeparator();
        menu.addAction(QCoreApplication::translate("xsync", "Remove / Delete from Queue\tDel"), this, &TransferQueueWidget::removeSelected);

        const QModelIndex idx = view_->indexAt(pos);
        if (idx.isValid()) {
            const QString errTxt = idx.data(TransferQueueModel::RoleErrorText).toString();
            if (!errTxt.isEmpty()) {
                menu.addSeparator();
                menu.addAction(QCoreApplication::translate("xsync", "View Error Details..."), this, [this, idx]() {
                    showErrorDetails(idx);
                });
                menu.addAction(QCoreApplication::translate("xsync", "Copy Error Message"), this, [errTxt]() {
                    QApplication::clipboard()->setText(errTxt);
                });
            }
        }
        menu.addSeparator();
    }

    menu.addAction(QCoreApplication::translate("xsync", "Expand All Folders"), view_, &QTreeView::expandAll);
    menu.addAction(QCoreApplication::translate("xsync", "Collapse All Folders"), view_, &QTreeView::collapseAll);
    menu.addSeparator();
    menu.addAction(QCoreApplication::translate("xsync", "Retry All Failed"), this, [this]() {
        if (manager_) manager_->retryAllFailed();
    });
    menu.addAction(QCoreApplication::translate("xsync", "Clear Completed"), this, [this]() {
        if (manager_) manager_->clearFinished();
    });

    menu.exec(view_->viewport()->mapToGlobal(pos));
}

}  // namespace xsync
