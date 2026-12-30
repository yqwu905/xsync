#include "core/TransferManager.h"

#include "core/FileSystemBackend.h"
#include "core/ProtocolNegotiator.h"
#include "core/SshClient.h"
#include "core/TransferWorker.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QMetaMethod>
#include <QMetaObject>
#include <QUuid>
#include <algorithm>
#include <chrono>

namespace xsync {

namespace {

struct ScannedFile {
    QString sourcePath;
    QString relativePath;
    QString itemName;
    QString relParentDir;
    uint64_t size = 0;
};

struct ScanOutcome {
    bool ok = false;
    QString error;
    QString backupPath;
    bool skipped = false;
    std::vector<QString> subdirs;
    std::vector<ScannedFile> files;
};

bool scanRemoteDirTree(SshClient& client,
                       const QString& rootRemote,
                       const QString& relPrefix,
                       ScanOutcome& out,
                       const std::atomic<bool>& cancelFlag) {
    if (cancelFlag.load(std::memory_order_relaxed)) {
        out.error = QStringLiteral("Canceled");
        return false;
    }
    std::vector<FileEntry> entries;
    QString err;
    if (!client.listDirectory(rootRemote, entries, err, &cancelFlag)) {
        out.error = err;
        return false;
    }
    for (const FileEntry& e : entries) {
        if (cancelFlag.load(std::memory_order_relaxed)) {
            out.error = QStringLiteral("Canceled");
            return false;
        }
        const QString rel = relPrefix.isEmpty() ? e.name : (relPrefix + QLatin1Char('/') + e.name);
        if (e.isDir && !e.isSymlink) {
            out.subdirs.push_back(rel);
            if (!scanRemoteDirTree(client, e.fullPath, rel, out, cancelFlag)) {
                return false;
            }
        } else {
            ScannedFile sf;
            sf.sourcePath = e.fullPath;
            sf.relativePath = rel;
            sf.itemName = e.name;
            sf.relParentDir = relPrefix;
            sf.size = e.size;
            out.files.push_back(std::move(sf));
        }
    }
    return true;
}

}  // namespace

TransferManager::TransferManager(QObject* parent) : QObject(parent) {}

TransferManager::~TransferManager() {
    shutdown();
}

void TransferManager::shutdown() {
    shuttingDown_.store(true, std::memory_order_release);

    for (auto it = runningControls_.begin(); it != runningControls_.end(); ++it) {
        if (it.value().cancelFlag) it.value().cancelFlag->store(true, std::memory_order_relaxed);
    }
    for (auto& sw : scanWorkers_) {
        if (sw.cancelFlag) sw.cancelFlag->store(true, std::memory_order_relaxed);
    }
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        readyQueue_.clear();
    }
    workCv_.notify_all();

    for (auto& w : workerThreads_) {
        if (w.thread.joinable()) w.thread.join();
    }
    workerThreads_.clear();

    for (auto& sw : scanWorkers_) {
        if (sw.thread.joinable()) sw.thread.join();
    }
    scanWorkers_.clear();
    runningControls_.clear();
}

bool TransferManager::isTaskTerminal(TransferStatus st) {
    return st == TransferStatus::Completed || st == TransferStatus::Failed || st == TransferStatus::Canceled;
}

bool TransferManager::isBatchTerminal(const TransferBatch& b) {
    if (b.isScanning || b.isCleaningBackup) return false;
    return isTaskTerminal(b.status);
}

// Both vectors are appended in increasing ID order. Erasing entries preserves that order.
int TransferManager::indexOfTask(uint64_t taskId) const {
    const auto it = std::lower_bound(tasks_.begin(), tasks_.end(), taskId,
                                     [](const TransferTask& task, uint64_t id) { return task.id < id; });
    return it != tasks_.end() && it->id == taskId ? static_cast<int>(it - tasks_.begin()) : -1;
}

int TransferManager::indexOfBatch(uint64_t batchId) const {
    const auto it = std::lower_bound(batches_.begin(), batches_.end(), batchId,
                                     [](const TransferBatch& batch, uint64_t id) { return batch.id < id; });
    return it != batches_.end() && it->id == batchId ? static_cast<int>(it - batches_.begin()) : -1;
}

const TransferBatch* TransferManager::findBatch(uint64_t batchId) const {
    int idx = indexOfBatch(batchId);
    return idx >= 0 ? &batches_[static_cast<size_t>(idx)] : nullptr;
}

const TransferTask* TransferManager::findTask(uint64_t taskId) const {
    int idx = indexOfTask(taskId);
    return idx >= 0 ? &tasks_[static_cast<size_t>(idx)] : nullptr;
}

std::vector<TransferTask> TransferManager::tasksInBatch(uint64_t batchId) const {
    std::vector<TransferTask> out;
    for (const TransferTask& t : tasks_) {
        if (t.batchId == batchId) out.push_back(t);
    }
    return out;
}

void TransferManager::cleanupExitedWorkers() {
    for (auto it = workerThreads_.begin(); it != workerThreads_.end();) {
        if (it->exited && it->exited->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) it->thread.join();
            it = workerThreads_.erase(it);
        } else {
            ++it;
        }
    }
}

void TransferManager::cleanupFinishedScanners() {
    for (auto it = scanWorkers_.begin(); it != scanWorkers_.end();) {
        if (it->doneFlag && it->doneFlag->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) it->thread.join();
            it = scanWorkers_.erase(it);
        } else {
            ++it;
        }
    }
}

// Keep successful files in the progress total even if their history rows are
// cleared or evicted. A new enqueue or retry after the queue drains starts fresh.
void TransferManager::resetProgressIfIdle() {
    if (completedBytes_ > 0 && !hasUnfinishedTransfers()) completedBytes_ = 0;
}

uint64_t TransferManager::enqueueTask(TransferTask task) {
    resetProgressIfIdle();
    if (task.itemName.isEmpty()) {
        task.itemName = baseNameAnyPath(task.sourcePath);
    }
    // Bookmarks belong to the session editor. Copying them into every file job
    // makes the queue grow with the product of file count and bookmark count.
    task.sourceEndpoint.session.bookmarks = std::vector<PathBookmark>{};
    task.destEndpoint.session.bookmarks = std::vector<PathBookmark>{};
    if (task.isDir) {
        return enqueueDirectoryBatch(std::move(task));
    }

    task.id = nextTaskId_++;
    task.batchId = 0;
    task.status = TransferStatus::Queued;
    task.progressPercent = 0;
    task.transferredBytes = 0;
    task.speedBytesPerSec = 0.0;
    task.errorMessage.clear();
    task.createdAt = QDateTime::currentDateTime();
    task.statusMessage = QCoreApplication::translate("xsync", "Queued");

    tasks_.push_back(task);
    emit taskAdded(task);
    emit queueStatsChanged();
    scheduleNext();
    return task.id;
}

uint64_t TransferManager::enqueueDirectoryBatch(TransferTask dirTask) {
    TransferBatch batch;
    batch.id = nextBatchId_++;
    batch.sourceEndpoint = dirTask.sourceEndpoint;
    batch.destEndpoint = dirTask.destEndpoint;
    batch.sourcePath = dirTask.sourcePath;
    batch.destDir = dirTask.destDir;
    batch.itemName = dirTask.itemName.isEmpty() ? baseNameAnyPath(dirTask.sourcePath) : dirTask.itemName;
    batch.deleteSourceAfter = dirTask.deleteSourceAfter;
    // Keep one recursive job so rsync can compare the entire tree in one session.
    const bool canUseRsync = dirTask.protocolPreference == ProtocolPreference::Auto ||
                             dirTask.protocolPreference == ProtocolPreference::Rsync;
    batch.wholeDirectory = canUseRsync &&
        (batch.sourceEndpoint.isLocal() != batch.destEndpoint.isLocal() ||
         (batch.sourceEndpoint.isRemote() && batch.destEndpoint.isRemote() &&
          dirTask.r2rPolicy != RemoteToRemotePolicy::RelayOnly &&
          batch.itemName == baseNameAnyPath(batch.sourcePath)));
    batch.isScanning = true;
    batch.status = TransferStatus::Scanning;
    batch.statusMessage = QCoreApplication::translate("xsync", "Scanning directory...");
    batch.createdAt = QDateTime::currentDateTime();
    batch.targetPaneId = dirTask.targetPaneId;

    batches_.push_back(batch);
    emit batchAdded(batch);
    emit queueStatsChanged();

    startDirectoryScan(batch, dirTask.protocolPreference, dirTask.r2rPolicy, dirTask.folderConflict);
    return batch.id;
}

void TransferManager::resolveFolderConflict(uint64_t batchId, FolderConflictAction action) {
    if (action == FolderConflictAction::Ask) return;
    for (auto& scan : scanWorkers_) {
        if (scan.batchId == batchId && scan.conflict) {
            auto pending = FolderConflictAction::Ask;
            scan.conflict->compare_exchange_strong(pending, action);
            return;
        }
    }
}

void TransferManager::startDirectoryScan(const TransferBatch& batch,
                                         ProtocolPreference protoPref,
                                         RemoteToRemotePolicy r2rPolicy,
                                         FolderConflictAction folderConflict) {
    cleanupFinishedScanners();

    const bool localTarget = batch.destEndpoint.isLocal();
    const auto join = localTarget ? LocalFileSystem::joinPath : joinRemotePath;
    const auto targetRoot = join(batch.destDir, batch.itemName);
#ifdef Q_OS_WIN
    const auto sensitivity = localTarget ? Qt::CaseInsensitive : Qt::CaseSensitive;
#else
    const auto sensitivity = Qt::CaseSensitive;
#endif
    const bool destinationBusy = folderConflict != FolderConflictAction::Merge &&
        std::any_of(batches_.begin(), batches_.end(), [&](const TransferBatch& pending) {
            if (pending.id == batch.id || isBatchTerminal(pending) ||
                !pending.destEndpoint.sharesFileNamespace(batch.destEndpoint)) return false;
            const auto other = join(pending.destDir, pending.itemName);
            return targetRoot.compare(other, sensitivity) == 0 ||
                   targetRoot.startsWith(other + '/', sensitivity) ||
                   other.startsWith(targetRoot + '/', sensitivity);
        });

    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);

    ScanWorkerHandle handle;
    handle.batchId = batch.id;
    handle.cancelFlag = cancelFlag;
    handle.doneFlag = doneFlag;
    handle.conflict = std::make_shared<std::atomic<FolderConflictAction>>(folderConflict);

    handle.thread = std::thread([this, batch, protoPref, r2rPolicy, cancelFlag, doneFlag, destinationBusy,
                                 conflict = handle.conflict]() {
        ScanOutcome outcome;

        if (destinationBusy) {
            outcome.error = QStringLiteral("Another folder transfer is already writing to this destination.");
        } else if (batch.sourceEndpoint.isLocal()) {
            QFileInfo rootInfo(batch.sourcePath);
            if (!rootInfo.exists() || !rootInfo.isDir()) {
                outcome.error = QStringLiteral("Source directory not found: %1").arg(batch.sourcePath);
            } else if (batch.wholeDirectory) {
                outcome.ok = true;
            } else {
                const QDir baseDir(batch.sourcePath);
                QDirIterator it(batch.sourcePath,
                                QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                                QDirIterator::Subdirectories);
                bool canceled = false;
                while (it.hasNext()) {
                    if (cancelFlag->load(std::memory_order_relaxed)) {
                        canceled = true;
                        outcome.error = QStringLiteral("Canceled");
                        break;
                    }
                    it.next();
                    const QFileInfo fi = it.fileInfo();
                    const QString rel = baseDir.relativeFilePath(fi.absoluteFilePath());
                    if (fi.isDir() && !fi.isSymLink()) {
                        outcome.subdirs.push_back(rel);
                    } else {
                        ScannedFile sf;
                        sf.sourcePath = fi.absoluteFilePath();
                        sf.relativePath = rel;
                        sf.itemName = fi.fileName();
                        const int slash = rel.lastIndexOf(QLatin1Char('/'));
                        sf.relParentDir = (slash >= 0) ? rel.left(slash) : QString();
                        sf.size = static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
                        outcome.files.push_back(std::move(sf));
                    }
                }
                outcome.ok = !canceled;
            }
        } else {
            SshClient srcClient;
            QString err;
            if (!srcClient.connectToHost(batch.sourceEndpoint.session, err, cancelFlag.get())) {
                outcome.error = QStringLiteral("Scan connect failed: %1").arg(err);
            } else if (batch.wholeDirectory) {
                FileEntry root;
                outcome.ok = srcClient.statPath(batch.sourcePath, root, outcome.error, cancelFlag.get()) && root.isDir;
                if (!outcome.ok && outcome.error.isEmpty()) outcome.error = QStringLiteral("Source is not a directory");
            } else {
                outcome.ok = scanRemoteDirTree(srcClient, batch.sourcePath, {}, outcome, *cancelFlag);
            }
        }

        // Prepare the destination before publishing any file tasks.
        if (outcome.ok && !cancelFlag->load(std::memory_order_relaxed)) {
            const bool local = batch.destEndpoint.isLocal();
            const auto join = local ? LocalFileSystem::joinPath : joinRemotePath;
            const QString root = join(batch.destDir, batch.itemName);
            const auto prepare = [&]() {
                SshClient remote;
                if (!local && !remote.connectToHost(batch.destEndpoint.session, outcome.error, cancelFlag.get()))
                    return false;

                bool exists = false;
                bool folder = false;
                bool canReplace = true;
                if (conflict->load() != FolderConflictAction::Merge) {
                    if (local) {
                        const QFileInfo target(root);
                        exists = target.exists() || target.isSymLink();
                        folder = target.isDir() && !target.isSymLink();
                    } else {
                        FileEntry target;
                        bool missing = false;
                        if (remote.statPath(root, target, outcome.error, cancelFlag.get(), &missing)) {
                            exists = true;
                            folder = target.isDir && !target.isSymlink;
                        } else if (!missing) {
                            if (remote.hasSftp()) return false;
                            canReplace = false;
                            std::vector<FileEntry> siblings;
                            if (!remote.listDirectory(batch.destDir, siblings, outcome.error, cancelFlag.get()))
                                return false;
                            const auto match = std::find_if(siblings.begin(), siblings.end(), [&](const FileEntry& item) {
                                return item.name == batch.itemName;
                            });
                            exists = match != siblings.end();
                            folder = exists && match->isDir && !match->isSymlink;
                        }
                    }

                    if (exists && !folder) {
                        outcome.error = QStringLiteral("Destination exists and is not a regular directory: %1").arg(root);
                        return false;
                    }

                    if (batch.sourceEndpoint.sharesFileNamespace(batch.destEndpoint)) {
                        const auto source = local ? QDir::cleanPath(batch.sourcePath) : normalizeRemotePath(batch.sourcePath);
                        auto target = local ? QDir::cleanPath(root) : normalizeRemotePath(root);
                        auto original = source;
                        if (local) {
                            const auto canonicalSource = QFileInfo(source).canonicalFilePath();
                            auto canonicalTarget = QFileInfo(root).canonicalFilePath();
                            if (canonicalTarget.isEmpty()) {
                                const auto parent = QFileInfo(batch.destDir).canonicalFilePath();
                                if (!parent.isEmpty()) canonicalTarget = QDir(parent).filePath(batch.itemName);
                            }
                            if (!canonicalSource.isEmpty()) original = canonicalSource;
                            if (!canonicalTarget.isEmpty()) target = canonicalTarget;
                        }
#ifdef Q_OS_WIN
                        const auto sensitivity = local ? Qt::CaseInsensitive : Qt::CaseSensitive;
#else
                        const auto sensitivity = Qt::CaseSensitive;
#endif
                        if (target.compare(original, sensitivity) == 0 ||
                            target.startsWith(original + '/', sensitivity) ||
                            original.startsWith(target + '/', sensitivity)) {
                            outcome.error = QStringLiteral("Cannot transfer between overlapping source and destination folders: %1").arg(root);
                            return false;
                        }
                    }

                    if (exists && conflict->load() == FolderConflictAction::Ask) {
                        QMetaObject::invokeMethod(this, [this, id = batch.id, root, canReplace, cancelFlag]() {
                            if (cancelFlag->load() || indexOfBatch(id) < 0) return;
                            if (isSignalConnected(QMetaMethod::fromSignal(&TransferManager::folderConflictDetected)))
                                emit folderConflictDetected(id, root, canReplace);
                            else
                                resolveFolderConflict(id, FolderConflictAction::Skip);
                        }, Qt::QueuedConnection);
                        while (conflict->load() == FolderConflictAction::Ask && !cancelFlag->load()) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        }
                    }
                    if (cancelFlag->load()) return false;
                    if (exists && conflict->load() == FolderConflictAction::Skip) {
                        outcome.skipped = true;
                        return true;
                    }
                    if (exists && conflict->load() == FolderConflictAction::Replace) {
                        if (!canReplace) {
                            outcome.error = QStringLiteral("Folder replacement requires SFTP on the destination.");
                            return false;
                        }
                        const auto backup = join(batch.destDir, QStringLiteral("xsync-backup-") +
                                                 QUuid::createUuid().toString(QUuid::Id128));
                        const bool moved = local ? LocalFileSystem::renamePath(root, backup, outcome.error)
                                                 : remote.renamePath(root, backup, outcome.error, nullptr, false);
                        if (!moved) {
                            outcome.error = QStringLiteral("Could not back up the existing folder. Check %1 if the connection was interrupted. %2")
                                                .arg(backup, outcome.error);
                            return false;
                        }
                        outcome.backupPath = backup;
                    }
                }

                const auto mkdir = [&](const QString& path) {
                    return local ? LocalFileSystem::mkdir(path, outcome.error)
                                 : remote.mkdirRecursive(path, outcome.error, cancelFlag.get());
                };
                if (cancelFlag->load() || !mkdir(root)) return false;
                for (const auto& sub : outcome.subdirs) {
                    if (cancelFlag->load() || !mkdir(join(root, sub))) return false;
                }
                return true;
            };
            outcome.ok = prepare();
        }

        doneFlag->store(true, std::memory_order_release);

        if (shuttingDown_.load(std::memory_order_acquire)) return;

        auto sharedOutcome = std::make_shared<ScanOutcome>(std::move(outcome));
        QMetaObject::invokeMethod(
            this,
            [this, batchId = batch.id, protoPref, r2rPolicy, cancelFlag, sharedOutcome]() {
                cleanupFinishedScanners();
                if (!sharedOutcome->backupPath.isEmpty()) {
                    emit logMessage(QCoreApplication::translate("xsync", "Original folder saved as %1")
                                        .arg(sharedOutcome->backupPath));
                }
                int bIdx = indexOfBatch(batchId);
                if (bIdx < 0) return;  // Batch was removed while scanning

                TransferBatch& b = batches_[static_cast<size_t>(bIdx)];
                b.isScanning = false;
                b.backupPath = sharedOutcome->backupPath;
                if (!b.backupPath.isEmpty() && !b.targetPaneId.isEmpty())
                    emit paneRefreshRequested(b.targetPaneId);

                if (sharedOutcome->skipped || cancelFlag->load(std::memory_order_relaxed)) {
                    b.status = TransferStatus::Canceled;
                    b.statusMessage = sharedOutcome->skipped ? QCoreApplication::translate("xsync", "Skipped")
                                                            : QCoreApplication::translate("xsync", "Canceled");
                    b.finishedAt = QDateTime::currentDateTime();
                    emit batchUpdated(b);
                    enforceHistoryBound();
                    emit queueStatsChanged();
                    return;
                }

                if (!sharedOutcome->ok) {
                    b.status = TransferStatus::Failed;
                    b.errorMessage = sharedOutcome->error;
                    b.statusMessage = QCoreApplication::translate("xsync", "Scan failed: %1").arg(sharedOutcome->error);
                    b.finishedAt = QDateTime::currentDateTime();
                    emit batchUpdated(b);
                    emit logMessage(QStringLiteral("[Folder #%1] Failed to scan '%2': %3")
                                        .arg(b.id)
                                        .arg(b.itemName, sharedOutcome->error));
                    enforceHistoryBound();
                    emit queueStatsChanged();
                    return;
                }

                if (b.wholeDirectory) {
                    ScannedFile root;
                    root.sourcePath = b.sourcePath;
                    root.itemName = b.itemName;
                    sharedOutcome->files.push_back(std::move(root));
                }
                if (sharedOutcome->files.empty()) {
                    if (!b.backupPath.isEmpty()) {
                        finishFolderReplacement(b, false);
                        return;
                    }
                    b.totalFiles = 0;
                    b.completedFiles = 0;
                    b.progressPercent = 100;
                    b.status = TransferStatus::Completed;
                    b.statusMessage = QCoreApplication::translate("xsync", "Completed (empty folder)");
                    b.finishedAt = QDateTime::currentDateTime();
                    emit batchUpdated(b);
                    if (!b.targetPaneId.isEmpty()) emit paneRefreshRequested(b.targetPaneId);
                    enforceHistoryBound();
                    emit queueStatsChanged();
                    return;
                }

                const bool startPaused = batchPausedByUser_.value(batchId, false);
                const QString dstRoot = b.destEndpoint.isLocal()
                                            ? LocalFileSystem::joinPath(b.destDir, b.itemName)
                                            : joinRemotePath(b.destDir, b.itemName);

                tasks_.reserve(tasks_.size() + sharedOutcome->files.size());
                for (ScannedFile& sf : sharedOutcome->files) {
                    TransferTask child;
                    child.id = nextTaskId_++;
                    child.batchId = batchId;
                    child.sourceEndpoint = b.sourceEndpoint;
                    child.destEndpoint = b.destEndpoint;
                    child.sourcePath = std::move(sf.sourcePath);
                    if (b.wholeDirectory) {
                        child.destDir = b.destDir;
                    } else if (sf.relParentDir.isEmpty()) {
                        child.destDir = dstRoot;
                    } else {
                        child.destDir = b.destEndpoint.isLocal()
                                            ? LocalFileSystem::joinPath(dstRoot, sf.relParentDir)
                                            : joinRemotePath(dstRoot, sf.relParentDir);
                    }
                    child.itemName = std::move(sf.itemName);
                    child.relativePath = std::move(sf.relativePath);
                    child.isDir = b.wholeDirectory;
                    child.deleteSourceAfter = false;  // Handled at batch completion only if 100% succeeded
                    child.totalBytes = sf.size;
                    child.protocolPreference = protoPref;
                    child.r2rPolicy = r2rPolicy;
                    child.status = startPaused ? TransferStatus::Paused : TransferStatus::Queued;
                    child.statusMessage = transferStatusToString(child.status);
                    child.createdAt = QDateTime::currentDateTime();

                    tasks_.push_back(std::move(child));
                    emit taskAdded(tasks_.back());
                }

                if (b.wholeDirectory) {
                    emit logMessage(QStringLiteral("[Folder #%1] Recursive transfer: %2").arg(b.id).arg(b.itemName));
                } else {
                    emit logMessage(QStringLiteral("[Folder #%1] Expanded '%2': %3 files (%4)")
                                    .arg(b.id)
                                    .arg(b.itemName)
                                    .arg(sharedOutcome->files.size())
                                    .arg(formatBytes([&]() {
                                        uint64_t sum = 0;
                                        for (const auto& f : sharedOutcome->files) sum += f.size;
                                        return sum;
                                    }())));
                }

                recomputeBatchStats(batchId);
                emit queueStatsChanged();
                scheduleNext();
            },
            Qt::QueuedConnection);
    });

    scanWorkers_.push_back(std::move(handle));
}

void TransferManager::finishFolderReplacement(TransferBatch& batch, bool allowSourceDelete) {
    cleanupFinishedScanners();
    batch.isCleaningBackup = true;
    batch.status = TransferStatus::Running;
    batch.finishedAt = {};
    batch.statusMessage = QCoreApplication::translate("xsync", "Removing temporary folder backup...");

    ScanWorkerHandle handle;
    handle.batchId = batch.id;
    handle.cancelFlag = std::make_shared<std::atomic<bool>>(false);
    handle.doneFlag = std::make_shared<std::atomic<bool>>(false);
    handle.thread = std::thread([this, id = batch.id, endpoint = batch.destEndpoint, path = batch.backupPath,
                                 canceled = handle.cancelFlag, done = handle.doneFlag, allowSourceDelete]() {
        QString error;
        bool removed = false;
        if (!canceled->load()) {
            if (endpoint.isLocal()) {
                removed = LocalFileSystem::removePath(path, error);
            } else {
                SshClient client;
                if (client.connectToHost(endpoint.session, error, canceled.get())) {
                    FileEntry backup;
                    bool missing = false;
                    if (client.statPath(path, backup, error, canceled.get(), &missing)) {
                        removed = backup.isDir && !backup.isSymlink &&
                                  client.removeDirRecursive(path, error, canceled.get());
                    } else {
                        removed = missing;
                    }
                }
            }
        }
        done->store(true, std::memory_order_release);
        if (shuttingDown_.load(std::memory_order_acquire)) return;
        QMetaObject::invokeMethod(this, [this, id, path, removed, error, allowSourceDelete]() {
            cleanupFinishedScanners();
            const int index = indexOfBatch(id);
            if (index < 0) return;
            auto& entry = batches_[static_cast<size_t>(index)];
            entry.isCleaningBackup = false;
            if (removed) {
                entry.backupPath.clear();
                recomputeBatchStats(id, allowSourceDelete);
            } else {
                entry.status = TransferStatus::Failed;
                entry.finishedAt = QDateTime::currentDateTime();
                entry.statusMessage = QCoreApplication::translate("xsync", "Transfer complete, backup cleanup failed");
                entry.errorMessage = QCoreApplication::translate("xsync", "Could not remove temporary folder %1. %2")
                                         .arg(path, error).trimmed();
                emit batchUpdated(entry);
                emit logMessage(entry.errorMessage);
                enforceHistoryBound();
            }
            emit queueStatsChanged();
        }, Qt::QueuedConnection);
    });
    scanWorkers_.push_back(std::move(handle));
    emit batchUpdated(batch);
    emit queueStatsChanged();
}

void TransferManager::recomputeBatchStats(uint64_t batchId, bool allowSourceDelete) {
    int bIdx = indexOfBatch(batchId);
    if (bIdx < 0) return;

    TransferBatch& b = batches_[static_cast<size_t>(bIdx)];
    if (b.isScanning || b.isCleaningBackup) return;

    int total = 0;
    int completed = 0;
    int failed = 0;
    int paused = 0;
    int canceled = 0;
    int active = 0;
    uint64_t totalBytes = 0;
    uint64_t xferBytes = 0;
    double speed = 0.0;
    QString firstErr;
    TransferProtocol lastActiveProto = b.activeProtocol;

    for (const TransferTask& t : tasks_) {
        if (t.batchId != batchId) continue;
        ++total;
        totalBytes += t.totalBytes;
        xferBytes += (t.status == TransferStatus::Completed)
                         ? std::max(t.totalBytes, t.transferredBytes)
                         : t.transferredBytes;
        switch (t.status) {
            case TransferStatus::Completed:
                ++completed;
                lastActiveProto = t.activeProtocol;
                break;
            case TransferStatus::Failed:
                ++failed;
                if (firstErr.isEmpty()) firstErr = t.errorMessage.isEmpty() ? t.statusMessage : t.errorMessage;
                break;
            case TransferStatus::Paused:
                ++paused;
                break;
            case TransferStatus::Canceled:
                ++canceled;
                break;
            case TransferStatus::Running:
            case TransferStatus::Negotiating:
                ++active;
                speed += t.speedBytesPerSec;
                lastActiveProto = t.activeProtocol;
                break;
            default:
                break;
        }
    }

    b.totalFiles = total;
    b.completedFiles = completed;
    b.failedFiles = failed;
    b.pausedFiles = paused;
    b.canceledFiles = canceled;
    b.activeFiles = active;
    b.totalBytes = totalBytes;
    b.transferredBytes = xferBytes;
    b.speedBytesPerSec = speed;
    b.activeProtocol = lastActiveProto;
    b.errorMessage = firstErr;
    refreshBatchStatus(b, allowSourceDelete);
}

// Only the worker hot path needs a delta. Scans, user edits and failures rebuild
// the aggregate from the queue, including the first error in display order.
struct TransferManager::TaskProgress {
    explicit TaskProgress(const TransferTask& t)
        : status(t.status), total(t.totalBytes), bytes(t.transferredBytes), speed(t.speedBytesPerSec) {}
    TransferStatus status;
    uint64_t total;
    uint64_t bytes;
    double speed;
};

void TransferManager::publishWorkerUpdate(const TransferTask& task, const TaskProgress& before) {
    const auto batchId = task.batchId;
    const bool completed = task.status == TransferStatus::Completed;
    const bool rebuild = task.status == TransferStatus::Failed || task.status == TransferStatus::Canceled ||
                         task.status == TransferStatus::Paused;
    const int idx = batchId ? indexOfBatch(batchId) : -1;
    if (idx >= 0 && !rebuild) {
        TransferBatch& b = batches_[static_cast<size_t>(idx)];
        if (before.status == TransferStatus::Queued) ++b.activeFiles;
        if (completed) {
            --b.activeFiles;
            ++b.completedFiles;
        }
        b.totalBytes = b.totalBytes - before.total + task.totalBytes;
        b.transferredBytes = b.transferredBytes - before.bytes + task.transferredBytes;
        b.speedBytesPerSec = b.activeFiles
                                 ? std::max(0.0, b.speedBytesPerSec - before.speed + task.speedBytesPerSec)
                                 : 0.0;
        if (b.wholeDirectory) b.protocolSelected = task.protocolSelected;
        if (task.protocolSelected) {
            b.activeProtocol = task.activeProtocol;
            b.protocolSelected = true;
        }
        if (b.wholeDirectory) b.directoryStatus = task.statusMessage;
    }

    // A synchronous slot can pause a sibling (rebuilding these counters) or
    // remove the whole batch. Apply the delta first and look up the row again.
    emit taskUpdated(task);
    if (idx < 0) return;
    if (rebuild) {
        recomputeBatchStats(batchId);
        return;
    }
    const int current = indexOfBatch(batchId);
    if (current < 0) return;
    auto& batch = batches_[static_cast<size_t>(current)];
    if (!batch.isScanning && !batch.isCleaningBackup) refreshBatchStatus(batch, completed);
}

void TransferManager::refreshBatchStatus(TransferBatch& b, bool allowSourceDelete) {
    const auto batchId = b.id;
    const int total = b.totalFiles;
    const int completed = b.completedFiles;
    const int failed = b.failedFiles;
    const int paused = b.pausedFiles;
    const int canceled = b.canceledFiles;
    const int active = b.activeFiles;
    const int queued = total - completed - failed - paused - canceled - active;
    const auto totalBytes = b.totalBytes;
    const auto xferBytes = b.transferredBytes;
    if (totalBytes > 0) {
        b.progressPercent = static_cast<int>(std::min<uint64_t>(100, (xferBytes * 100) / totalBytes));
    } else if (total > 0) {
        b.progressPercent = (completed * 100) / total;
    } else {
        b.progressPercent = 100;
    }

    const TransferStatus prevStatus = b.status;
    if (active > 0) {
        b.status = TransferStatus::Running;
        b.statusMessage = failed > 0
                              ? QCoreApplication::translate("xsync", "Transferring (%1/%2 files, %3 failed)")
                                    .arg(completed).arg(total).arg(failed)
                              : QCoreApplication::translate("xsync", "Transferring (%1/%2 files)")
                                    .arg(completed).arg(total);
    } else if (queued > 0) {
        b.status = TransferStatus::Queued;
        b.statusMessage = QCoreApplication::translate("xsync", "Queued (%1/%2 files)").arg(completed).arg(total);
    } else if (paused > 0) {
        b.status = TransferStatus::Paused;
        b.statusMessage = QCoreApplication::translate("xsync", "Paused (%1/%2 done, %3 paused)")
                              .arg(completed).arg(total).arg(paused);
    } else if (failed > 0) {
        b.status = TransferStatus::Failed;
        b.statusMessage = QCoreApplication::translate("xsync", "%1 failed / %2 files").arg(failed).arg(total);
        if (!b.finishedAt.isValid()) b.finishedAt = QDateTime::currentDateTime();
    } else if (canceled > 0 && completed < total) {
        b.status = TransferStatus::Canceled;
        b.statusMessage = QCoreApplication::translate("xsync", "Canceled (%1/%2 completed)").arg(completed).arg(total);
        if (!b.finishedAt.isValid()) b.finishedAt = QDateTime::currentDateTime();
    } else {
        b.status = TransferStatus::Completed;
        b.progressPercent = 100;
        b.statusMessage = QCoreApplication::translate("xsync", "Completed (%1 files)").arg(completed);
        if (!b.finishedAt.isValid()) b.finishedAt = QDateTime::currentDateTime();
    }

    if (b.wholeDirectory) {
        b.statusMessage = b.status == TransferStatus::Running ? b.directoryStatus : transferStatusToString(b.status);
        if (b.status == TransferStatus::Failed) b.statusMessage = b.errorMessage;
    }
    if (b.status == TransferStatus::Completed && !b.backupPath.isEmpty() &&
        !batchHadManualRemoval_.value(batchId, false)) {
        finishFolderReplacement(b, allowSourceDelete);
        return;
    }

    emit batchUpdated(b);

    // Refresh target pane once when batch transitions into terminal state
    if (!isTaskTerminal(prevStatus) && isTaskTerminal(b.status)) {
        if (!b.targetPaneId.isEmpty()) {
            emit paneRefreshRequested(b.targetPaneId);
        }
        // Only delete Cut source folder when 100% of files succeeded with 0 removals/errors
        if (allowSourceDelete && b.deleteSourceAfter && b.status == TransferStatus::Completed &&
            failed == 0 && canceled == 0 && paused == 0 && !batchHadManualRemoval_.value(batchId, false)) {
            const EndpointSpec srcEp = b.sourceEndpoint;
            const QString srcPath = b.sourcePath;
            if (srcEp.isLocal()) {
                QString delErr;
                LocalFileSystem::removePath(srcPath, delErr);
            } else {
                std::thread([srcEp, srcPath]() {
                    SshClient c;
                    QString err;
                    if (c.connectToHost(srcEp.session, err)) {
                        c.removeDirRecursive(srcPath, err);
                    }
                }).detach();
            }
        }
        enforceHistoryBound();
    }
}

void TransferManager::pauseTask(uint64_t taskId) {
    pausedByQueue_.remove(taskId);
    if (runningControls_.contains(taskId)) {
        auto& ctrl = runningControls_[taskId];
        if (ctrl.cancelFlag->load() && !ctrl.pauseFlag->load()) return;
        ctrl.resumeOnStop = false;
        if (ctrl.pauseFlag) ctrl.pauseFlag->store(true, std::memory_order_relaxed);
        if (ctrl.cancelFlag) ctrl.cancelFlag->store(true, std::memory_order_relaxed);
    }
    int idx = indexOfTask(taskId);
    if (idx < 0) return;
    TransferTask& t = tasks_[static_cast<size_t>(idx)];
    if (t.status == TransferStatus::Queued) {
        t.status = TransferStatus::Paused;
        t.statusMessage = QCoreApplication::translate("xsync", "Paused");
        t.speedBytesPerSec = 0.0;
        emit taskUpdated(t);
        if (t.batchId > 0) recomputeBatchStats(t.batchId);
        emit queueStatsChanged();
    }
}

void TransferManager::resumeTask(uint64_t taskId) {
    pausedByQueue_.remove(taskId);
    auto ctrl = runningControls_.find(taskId);
    if (ctrl != runningControls_.end() && ctrl->pauseFlag->load()) {
        ctrl->resumeOnStop = true;
        return;
    }
    int idx = indexOfTask(taskId);
    if (idx < 0) return;
    TransferTask& t = tasks_[static_cast<size_t>(idx)];
    if (t.status != TransferStatus::Paused) return;

    nextQueued_ = std::min(nextQueued_, static_cast<size_t>(idx));
    t.status = TransferStatus::Queued;
    t.statusMessage = QCoreApplication::translate("xsync", "Queued");
    emit taskUpdated(t);
    if (t.batchId > 0) {
        batchPausedByUser_.remove(t.batchId);
        recomputeBatchStats(t.batchId);
    }
    emit queueStatsChanged();
    scheduleNext();
}

void TransferManager::cancelTask(uint64_t taskId) {
    pausedByQueue_.remove(taskId);
    if (runningControls_.contains(taskId)) {
        const TaskControl& ctrl = runningControls_[taskId];
        if (ctrl.pauseFlag) ctrl.pauseFlag->store(false, std::memory_order_relaxed);
        if (ctrl.cancelFlag) ctrl.cancelFlag->store(true, std::memory_order_relaxed);
    }
    int idx = indexOfTask(taskId);
    if (idx < 0) return;
    TransferTask& t = tasks_[static_cast<size_t>(idx)];
    if (t.status == TransferStatus::Queued || t.status == TransferStatus::Paused) {
        t.status = TransferStatus::Canceled;
        t.statusMessage = QCoreApplication::translate("xsync", "Canceled");
        t.speedBytesPerSec = 0.0;
        t.finishedAt = QDateTime::currentDateTime();
        emit taskUpdated(t);
        if (t.batchId > 0) {
            recomputeBatchStats(t.batchId);
        } else {
            enforceHistoryBound();
        }
        emit queueStatsChanged();
    }
}

void TransferManager::removeTask(uint64_t taskId) {
    pausedByQueue_.remove(taskId);
    if (runningControls_.contains(taskId)) {
        const TaskControl& ctrl = runningControls_[taskId];
        if (ctrl.pauseFlag) ctrl.pauseFlag->store(false, std::memory_order_relaxed);
        if (ctrl.cancelFlag) ctrl.cancelFlag->store(true, std::memory_order_relaxed);
    }
    int idx = indexOfTask(taskId);
    if (idx < 0) return;

    const uint64_t batchId = tasks_[static_cast<size_t>(idx)].batchId;
    tasks_.erase(tasks_.begin() + idx);
    nextQueued_ = std::min(nextQueued_, static_cast<size_t>(idx));
    emit taskRemoved(taskId, batchId);

    if (batchId > 0) {
        batchHadManualRemoval_.insert(batchId, true);
        // Check if any children remain in this batch
        bool anyLeft = false;
        for (const TransferTask& t : tasks_) {
            if (t.batchId == batchId) {
                anyLeft = true;
                break;
            }
        }
        int bIdx = indexOfBatch(batchId);
        if (bIdx >= 0 && !anyLeft && !batches_[static_cast<size_t>(bIdx)].isScanning) {
            batches_.erase(batches_.begin() + bIdx);
            batchPausedByUser_.remove(batchId);
            batchHadManualRemoval_.remove(batchId);
            emit batchRemoved(batchId);
        } else {
            recomputeBatchStats(batchId);
        }
    }
    emit queueStatsChanged();
}

void TransferManager::retryTask(uint64_t taskId) {
    int idx = indexOfTask(taskId);
    if (idx < 0) return;
    TransferTask& t = tasks_[static_cast<size_t>(idx)];
    if (t.status != TransferStatus::Failed && t.status != TransferStatus::Canceled) return;

    resetProgressIfIdle();
    nextQueued_ = std::min(nextQueued_, static_cast<size_t>(idx));
    t.status = TransferStatus::Queued;
    t.progressPercent = 0;
    t.transferredBytes = 0;
    t.speedBytesPerSec = 0.0;
    t.errorMessage.clear();
    t.statusMessage = QCoreApplication::translate("xsync", "Queued (retry)");
    t.finishedAt = QDateTime();
    emit taskUpdated(t);
    if (t.batchId > 0) {
        int bIdx = indexOfBatch(t.batchId);
        if (bIdx >= 0) batches_[static_cast<size_t>(bIdx)].finishedAt = QDateTime();
        recomputeBatchStats(t.batchId);
    }
    emit queueStatsChanged();
    scheduleNext();
}

void TransferManager::pauseBatch(uint64_t batchId) {
    const auto* batch = findBatch(batchId);
    if (!batch || isBatchTerminal(*batch)) return;
    batchPausedByUser_.insert(batchId, true);
    std::vector<uint64_t> ids;
    for (const TransferTask& t : tasks_) {
        if (t.batchId == batchId &&
            (t.status == TransferStatus::Queued || t.status == TransferStatus::Running ||
             t.status == TransferStatus::Negotiating)) {
            ids.push_back(t.id);
        }
    }
    // Rebuild totals once, even when the folder contains thousands of files.
    for (uint64_t id : ids) {
        const int i = indexOfTask(id);
        if (i < 0) continue;
        auto& task = tasks_[static_cast<size_t>(i)];
        if (task.status != TransferStatus::Queued) {
            pauseTask(id);
            continue;
        }
        task.status = TransferStatus::Paused;
        task.statusMessage = transferStatusToString(task.status);
        emit taskUpdated(task);
    }
    recomputeBatchStats(batchId);
    emit queueStatsChanged();
}

void TransferManager::resumeBatch(uint64_t batchId) {
    batchPausedByUser_.remove(batchId);
    std::vector<uint64_t> ids;
    for (const TransferTask& t : tasks_) {
        if (t.batchId == batchId && (t.status == TransferStatus::Paused || runningControls_.contains(t.id))) {
            ids.push_back(t.id);
        }
    }
    for (uint64_t id : ids) {
        const int i = indexOfTask(id);
        if (i < 0) continue;
        auto& task = tasks_[static_cast<size_t>(i)];
        if (task.status != TransferStatus::Paused) {
            resumeTask(id);
            continue;
        }
        pausedByQueue_.remove(id);
        nextQueued_ = std::min(nextQueued_, static_cast<size_t>(i));
        task.status = TransferStatus::Queued;
        task.statusMessage = transferStatusToString(task.status);
        emit taskUpdated(task);
    }
    recomputeBatchStats(batchId);
    emit queueStatsChanged();
    scheduleNext();
}

void TransferManager::cancelBatch(uint64_t batchId) {
    for (auto& sw : scanWorkers_) {
        if (sw.batchId == batchId && sw.cancelFlag) {
            sw.cancelFlag->store(true, std::memory_order_relaxed);
        }
    }
    std::vector<uint64_t> ids;
    for (const TransferTask& t : tasks_) {
        if (t.batchId == batchId && !isTaskTerminal(t.status)) {
            ids.push_back(t.id);
        }
    }
    for (uint64_t id : ids) cancelTask(id);
    recomputeBatchStats(batchId);
}

void TransferManager::removeBatch(uint64_t batchId) {
    if (!batchId) return;
    for (auto& sw : scanWorkers_) {
        if (sw.batchId == batchId && sw.cancelFlag) {
            sw.cancelFlag->store(true, std::memory_order_relaxed);
        }
    }
    // Removing the parent row removes all of its children in every window.
    tasks_.erase(std::remove_if(tasks_.begin(), tasks_.end(), [&](const TransferTask& task) {
        if (task.batchId != batchId) return false;
        pausedByQueue_.remove(task.id);
        const auto ctrl = runningControls_.constFind(task.id);
        if (ctrl != runningControls_.cend()) {
            ctrl->pauseFlag->store(false, std::memory_order_relaxed);
            ctrl->cancelFlag->store(true, std::memory_order_relaxed);
        }
        return true;
    }), tasks_.end());
    nextQueued_ = 0;
    if (tasks_.capacity() > 1024 && tasks_.size() < 128) tasks_.shrink_to_fit();
    int bIdx = indexOfBatch(batchId);
    if (bIdx >= 0) {
        batches_.erase(batches_.begin() + bIdx);
        batchPausedByUser_.remove(batchId);
        batchHadManualRemoval_.remove(batchId);
        emit batchRemoved(batchId);
    }
    emit queueStatsChanged();
}

void TransferManager::retryFailedInBatch(uint64_t batchId) {
    std::vector<uint64_t> ids;
    for (const TransferTask& t : tasks_) {
        if (t.batchId == batchId &&
            (t.status == TransferStatus::Failed || t.status == TransferStatus::Canceled)) {
            ids.push_back(t.id);
        }
    }
    for (uint64_t id : ids) retryTask(id);
}

void TransferManager::cancelAll() {
    pausedByQueue_.clear();
    for (auto& sw : scanWorkers_) {
        if (sw.cancelFlag) sw.cancelFlag->store(true, std::memory_order_relaxed);
    }
    for (auto it = runningControls_.begin(); it != runningControls_.end(); ++it) {
        if (it.value().pauseFlag) it.value().pauseFlag->store(false, std::memory_order_relaxed);
        if (it.value().cancelFlag) it.value().cancelFlag->store(true, std::memory_order_relaxed);
    }
    for (TransferTask& t : tasks_) {
        if (t.status == TransferStatus::Queued || t.status == TransferStatus::Paused) {
            t.status = TransferStatus::Canceled;
            t.statusMessage = QCoreApplication::translate("xsync", "Canceled");
            t.finishedAt = QDateTime::currentDateTime();
            emit taskUpdated(t);
        }
    }
    // A terminal transition can evict an older batch and invalidate iterators.
    std::vector<uint64_t> ids;
    for (const auto& b : batches_) {
        if (!isBatchTerminal(b)) ids.push_back(b.id);
    }
    for (const auto id : ids) recomputeBatchStats(id);
    enforceHistoryBound();
    emit queueStatsChanged();
}

void TransferManager::retryAllFailed() {
    std::vector<uint64_t> ids;
    for (const TransferTask& t : tasks_) {
        if (t.status == TransferStatus::Failed) {
            ids.push_back(t.id);
        }
    }
    for (uint64_t id : ids) retryTask(id);
}

void TransferManager::clearFinished() {
    QSet<uint64_t> taskIds;
    QSet<uint64_t> batchIds;
    for (const auto& batch : batches_) {
        if (isBatchTerminal(batch)) batchIds.insert(batch.id);
    }
    for (const auto& task : tasks_) {
        if (task.batchId == 0 && isTaskTerminal(task.status)) taskIds.insert(task.id);
    }
    removeFinishedEntries(taskIds, batchIds);
}

void TransferManager::removeFinishedEntries(const QSet<uint64_t>& taskIds, const QSet<uint64_t>& batchIds) {
    if (taskIds.isEmpty() && batchIds.isEmpty()) return;

    tasks_.erase(std::remove_if(tasks_.begin(), tasks_.end(), [&](const TransferTask& task) {
        return task.batchId == 0 ? taskIds.contains(task.id) : batchIds.contains(task.batchId);
    }), tasks_.end());
    nextQueued_ = 0;
    if (tasks_.capacity() > 1024 && tasks_.size() < 128) tasks_.shrink_to_fit();

    if (!batchIds.isEmpty()) {
        batches_.erase(std::remove_if(batches_.begin(), batches_.end(), [&](const TransferBatch& batch) {
            return batchIds.contains(batch.id);
        }), batches_.end());
        for (uint64_t id : batchIds) {
            batchPausedByUser_.remove(id);
            batchHadManualRemoval_.remove(id);
        }
    }
    emit finishedEntriesRemoved(taskIds, batchIds);
    emit queueStatsChanged();
}

void TransferManager::setPaused(bool paused) {
    if (paused_ == paused) return;
    paused_ = paused;
    if (paused) {
        for (auto it = runningControls_.begin(); it != runningControls_.end(); ++it) {
            if (it->cancelFlag->load() && !it->resumeOnStop) continue;
            pausedByQueue_.insert(it.key());
            it->resumeOnStop = false;
            it->pauseFlag->store(true);
            it->cancelFlag->store(true);
        }
    } else {
        // Preserve manual pauses, including ones made before Pause All.
        const auto ids = pausedByQueue_;
        for (const auto id : ids) resumeTask(id);
    }
    emit queueStatsChanged();
    if (!paused_) scheduleNext();
}

void TransferManager::setMaxConcurrent(int n) {
    maxConcurrent_ = qBound(1, n, 8);
    scheduleNext();
}

void TransferManager::setMaxHistorySize(int maxFinished) {
    maxHistory_ = std::max(10, maxFinished);
    enforceHistoryBound();
}

void TransferManager::cacheCapabilities(const EndpointSpec& ep, const EndpointCapabilities& caps) {
    std::lock_guard<std::mutex> lock(capMutex_);
    if (capCache_.size() > 128) {
        capCache_.clear();
    }
    capCache_.insert(ep.cacheKey(), caps);
}

EndpointCapabilities TransferManager::cachedCapabilities(const EndpointSpec& ep) const {
    std::lock_guard<std::mutex> lock(capMutex_);
    return capCache_.value(ep.cacheKey());
}

void TransferManager::clearCapabilityCache() {
    std::lock_guard<std::mutex> lock(capMutex_);
    capCache_.clear();
}

bool TransferManager::hasUnfinishedTransfers() const {
    return inFlightCount_ > 0 ||
           std::any_of(batches_.begin(), batches_.end(), [](const TransferBatch& batch) { return batch.isScanning || batch.isCleaningBackup; }) ||
           std::any_of(tasks_.begin(), tasks_.end(), [](const TransferTask& task) {
               return !isTaskTerminal(task.status);
           });
}

TransferManager::QueueStats TransferManager::queueStats() const {
    QueueStats stats;
    bool hasPaused = false;
    double total = 0;
    double transferred = 0;
    for (const TransferTask& t : tasks_) {
        switch (t.status) {
            case TransferStatus::Running:
                stats.speedBytesPerSec += t.speedBytesPerSec;
                [[fallthrough]];
            case TransferStatus::Negotiating:
            case TransferStatus::Scanning:
                ++stats.active;
                break;
            case TransferStatus::Queued:
                ++stats.queued;
                break;
            case TransferStatus::Paused:
                hasPaused = true;
                break;
            case TransferStatus::Failed:
                ++stats.failed;
                continue;
            case TransferStatus::Completed:
            case TransferStatus::Canceled:
                continue;
        }
        total += static_cast<double>(t.totalBytes);
        transferred += static_cast<double>(std::min(t.transferredBytes, t.totalBytes));
    }

    // Directory bytes are already counted by the individual file tasks.
    bool scanning = false;
    for (const TransferBatch& b : batches_) {
        if (b.isScanning || b.isCleaningBackup) ++stats.active;
        if (b.isScanning) scanning = true;
    }

    const bool hasWork = stats.active > 0 || stats.queued > 0;
    if (!hasWork && !hasPaused) return stats;
    if (total > 0) {
        stats.fraction = (completedBytes_ + transferred) / (completedBytes_ + total);
    }
    if (paused_ || !hasWork) {
        stats.progress = QueueStats::Progress::Paused;
    } else if (scanning || total == 0) {
        stats.progress = QueueStats::Progress::Indeterminate;
    } else {
        stats.progress = QueueStats::Progress::Normal;
    }
    return stats;
}

void TransferManager::enforceHistoryBound() {
    // Count finished standalone tasks + finished batches
    int finishedStandalone = 0;
    for (const TransferTask& t : tasks_) {
        if (t.batchId == 0 && isTaskTerminal(t.status)) ++finishedStandalone;
    }
    int finishedBatches = 0;
    for (const TransferBatch& b : batches_) {
        if (isBatchTerminal(b)) ++finishedBatches;
    }

    int excess = finishedStandalone + finishedBatches - maxHistory_;
    if (excess <= 0) return;

    // Evict finished standalone tasks before finished batches, oldest first.
    QSet<uint64_t> taskIds;
    QSet<uint64_t> batchIds;
    for (const auto& task : tasks_) {
        if (excess == 0) break;
        if (task.batchId == 0 && isTaskTerminal(task.status)) {
            taskIds.insert(task.id);
            --excess;
        }
    }
    for (const auto& batch : batches_) {
        if (excess == 0) break;
        if (isBatchTerminal(batch)) {
            batchIds.insert(batch.id);
            --excess;
        }
    }
    removeFinishedEntries(taskIds, batchIds);
}

void TransferManager::scheduleNext() {
    cleanupExitedWorkers();
    cleanupFinishedScanners();
    if (paused_ || shuttingDown_.load(std::memory_order_acquire)) return;

    while (inFlightCount_ < maxConcurrent_) {
        while (nextQueued_ < tasks_.size() && tasks_[nextQueued_].status != TransferStatus::Queued)
            ++nextQueued_;
        if (nextQueued_ == tasks_.size()) break;

        TransferTask& t = tasks_[nextQueued_++];
        const TaskProgress before(t);
        t.protocolSelected = false;
        t.status = TransferStatus::Negotiating;
        t.statusMessage = QCoreApplication::translate("xsync", "Starting...");
        t.errorMessage.clear();
        TransferTask taskCopy = t;

        TaskControl ctrl;
        ctrl.cancelFlag = std::make_shared<std::atomic<bool>>(false);
        ctrl.pauseFlag = std::make_shared<std::atomic<bool>>(false);
        runningControls_.insert(taskCopy.id, ctrl);
        ++inFlightCount_;

        publishWorkerUpdate(taskCopy, before);
        emit queueStatsChanged();

        {
            std::lock_guard<std::mutex> lock(workMutex_);
            readyQueue_.push_back(DispatchedJob{std::move(taskCopy), std::move(ctrl)});
        }
        ensureWorkerCapacity();
        workCv_.notify_one();
    }
}

void TransferManager::ensureWorkerCapacity() {
    cleanupExitedWorkers();
    while (static_cast<int>(workerThreads_.size()) < maxConcurrent_ &&
           static_cast<int>(workerThreads_.size()) < inFlightCount_) {
        auto exited = std::make_shared<std::atomic<bool>>(false);
        WorkerThreadHandle h;
        h.exited = exited;
        h.thread = std::thread(&TransferManager::workerLoop, this, exited);
        workerThreads_.push_back(std::move(h));
    }
}

void TransferManager::workerLoop(std::shared_ptr<std::atomic<bool>> exitedFlag) {
    // Reusable SSH connection cache for this worker thread (destroyed automatically on exit)
    WorkerSessionCache sessionCache;

    while (!shuttingDown_.load(std::memory_order_acquire)) {
        DispatchedJob job;
        bool hasJob = false;
        {
            std::unique_lock<std::mutex> lock(workMutex_);
            workCv_.wait_for(lock, std::chrono::seconds(3), [this]() {
                return shuttingDown_.load(std::memory_order_acquire) || !readyQueue_.empty();
            });
            if (shuttingDown_.load(std::memory_order_acquire)) break;
            if (!readyQueue_.empty()) {
                job = std::move(readyQueue_.front());
                readyQueue_.pop_front();
                hasJob = true;
            }
        }

        if (!hasJob) {
            // Closing a nonblocking SSH session can take a round trip. A job
            // queued during teardown still counts this worker towards capacity.
            sessionCache.clear();
            std::lock_guard<std::mutex> lock(workMutex_);
            if (!readyQueue_.empty()) continue;
            exitedFlag->store(true, std::memory_order_release);
            return;
        }

        TransferTask& taskCopy = job.task;
        auto cancelFlag = job.ctrl.cancelFlag;

        TransferCallbacks cb;
        cb.getOrProbeCaps = [this, cancelFlag](const EndpointSpec& ep, SshClient* client) {
            EndpointCapabilities c = cachedCapabilities(ep);
            if (c.probed) return c;
            if (ep.isLocal()) {
                c = ProtocolNegotiator::probeLocal();
            } else if (client) {
                c = ProtocolNegotiator::probeRemote(*client, cancelFlag.get());
            }
            if (c.probed) cacheCapabilities(ep, c);
            return c;
        };

        cb.onState = [this, id = taskCopy.id](
                         TransferStatus st, TransferProtocol proto, const QString& msg) {
            if (shuttingDown_.load(std::memory_order_acquire)) return;
            QMetaObject::invokeMethod(
                this,
                [this, id, st, proto, msg]() {
                    int i = indexOfTask(id);
                    if (i < 0) return;
                    TransferTask& t = tasks_[static_cast<size_t>(i)];
                    const TaskProgress before(t);
                    t.status = st;
                    t.protocolSelected = st == TransferStatus::Running;
                    if (t.protocolSelected) t.activeProtocol = proto;
                    t.statusMessage = msg;
                    publishWorkerUpdate(t, before);
                    emit queueStatsChanged();
                },
                Qt::QueuedConnection);
        };

        cb.onProgress = [this, id = taskCopy.id](
                            uint64_t transferred, uint64_t total, int pct, double speed) {
            if (shuttingDown_.load(std::memory_order_acquire)) return;
            QMetaObject::invokeMethod(
                this,
                [this, id, transferred, total, pct, speed]() {
                    int i = indexOfTask(id);
                    if (i < 0) return;
                    TransferTask& t = tasks_[static_cast<size_t>(i)];
                    const TaskProgress before(t);
                    t.transferredBytes = transferred;
                    t.totalBytes = total;
                    t.progressPercent = pct;
                    t.speedBytesPerSec = speed;
                    publishWorkerUpdate(t, before);
                    emit queueStatsChanged();
                },
                Qt::QueuedConnection);
        };

        cb.onLog = [this](const QString& line) {
            if (shuttingDown_.load(std::memory_order_acquire)) return;
            QMetaObject::invokeMethod(
                this, [this, line]() { emit logMessage(line); }, Qt::QueuedConnection);
        };

        QString err;
        const bool ok = TransferWorker::execute(taskCopy, *cancelFlag, cb, err, &sessionCache);
        const bool canceled = cancelFlag->load(std::memory_order_relaxed);
        // A canceled nonblocking operation can leave a pending protocol request.
        if (canceled) sessionCache.clear();
        const TransferProtocol finalProto = taskCopy.activeProtocol;
        const QString targetPaneId = taskCopy.targetPaneId;
        const uint64_t batchId = taskCopy.batchId;

        if (shuttingDown_.load(std::memory_order_acquire)) break;

        QMetaObject::invokeMethod(
            this,
            [this, id = taskCopy.id, batchId, ok, canceled, err, finalProto, targetPaneId]() {
                const auto ctrl = runningControls_.take(id);
                const bool paused = ctrl.pauseFlag && ctrl.pauseFlag->load();
                if (ok || !paused) pausedByQueue_.remove(id);
                if (inFlightCount_ > 0) --inFlightCount_;

                int i = indexOfTask(id);
                if (i >= 0) {
                    TransferTask& t = tasks_[static_cast<size_t>(i)];
                    const TaskProgress before(t);
                    t.activeProtocol = finalProto;
                    t.speedBytesPerSec = 0.0;
                    if (ok) {
                        t.status = TransferStatus::Completed;
                        t.progressPercent = 100;
                        t.transferredBytes = std::max(t.totalBytes, t.transferredBytes);
                        completedBytes_ += static_cast<double>(t.transferredBytes);
                        t.errorMessage.clear();
                        t.statusMessage = QCoreApplication::translate("xsync", "Done (%1)").arg(protocolToString(finalProto));
                        t.finishedAt = QDateTime::currentDateTime();
                        emit logMessage(QStringLiteral("[Task #%1] Completed '%2' via %3")
                                            .arg(t.id)
                                            .arg(t.relativePath.isEmpty() ? t.itemName : t.relativePath,
                                                 protocolToString(finalProto)));
                    } else if (paused) {
                        t.status = TransferStatus::Paused;
                        t.statusMessage = QCoreApplication::translate("xsync", "Paused");
                        t.errorMessage.clear();
                        emit logMessage(QStringLiteral("[Task #%1] Paused '%2'")
                                            .arg(t.id)
                                            .arg(t.relativePath.isEmpty() ? t.itemName : t.relativePath));
                    } else if (canceled) {
                        t.status = TransferStatus::Canceled;
                        t.statusMessage = QCoreApplication::translate("xsync", "Canceled");
                        t.errorMessage.clear();
                        t.finishedAt = QDateTime::currentDateTime();
                        emit logMessage(QStringLiteral("[Task #%1] Canceled '%2'")
                                            .arg(t.id)
                                            .arg(t.relativePath.isEmpty() ? t.itemName : t.relativePath));
                    } else {
                        t.status = TransferStatus::Failed;
                        t.errorMessage = err;
                        t.statusMessage = QCoreApplication::translate("xsync", "Error: %1").arg(err);
                        t.finishedAt = QDateTime::currentDateTime();
                        emit logMessage(QStringLiteral("[Task #%1] Failed '%2': %3")
                                            .arg(t.id)
                                            .arg(t.relativePath.isEmpty() ? t.itemName : t.relativePath, err));
                    }
                    publishWorkerUpdate(t, before);
                    if (!ok && paused && ctrl.resumeOnStop) resumeTask(id);
                }

                if (batchId == 0) {
                    if (ok && !targetPaneId.isEmpty()) {
                        emit paneRefreshRequested(targetPaneId);
                    }
                    enforceHistoryBound();
                }

                emit queueStatsChanged();
                scheduleNext();
            },
            Qt::QueuedConnection);
    }

    sessionCache.clear();
    exitedFlag->store(true, std::memory_order_release);
}

}  // namespace xsync
