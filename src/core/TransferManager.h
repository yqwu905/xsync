#pragma once

#include "core/Types.h"

#include <QHash>
#include <QObject>
#include <QSet>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace xsync {

class SshClient;

// Thread-safe, bounded-concurrency transfer manager supporting:
// - Xftp-style directory expansion into folder TransferBatch + individual per-file TransferTasks
// - Selective pause / resume / cancel / delete / retry on individual files or entire folders
// - Per-worker SSH connection reuse (warm across files, auto-released on idle)
// - Strictly bounded completed history to guarantee zero memory leaks
class TransferManager : public QObject {
    Q_OBJECT
public:
    explicit TransferManager(QObject* parent = nullptr);
    ~TransferManager() override;

    // Enqueues a single file (standalone task) or a directory (auto-expanded TransferBatch).
    // Returns task ID for standalone files, or batch ID for directories.
    uint64_t enqueueTask(TransferTask task);
    void resolveFolderConflict(uint64_t batchId, FolderConflictAction action);

    // Individual file task controls (work on standalone files OR specific files inside a folder)
    void pauseTask(uint64_t taskId);
    void resumeTask(uint64_t taskId);
    void cancelTask(uint64_t taskId);
    void removeTask(uint64_t taskId);
    void retryTask(uint64_t taskId);

    // Folder batch controls
    void pauseBatch(uint64_t batchId);
    void resumeBatch(uint64_t batchId);
    void cancelBatch(uint64_t batchId);
    void removeBatch(uint64_t batchId);
    void retryFailedInBatch(uint64_t batchId);

    // Global queue controls
    void cancelAll();
    void retryAllFailed();
    void clearFinished();

    void setPaused(bool paused);
    bool isPaused() const { return paused_; }
    bool isBatchPaused(uint64_t id) const { return batchPausedByUser_.contains(id); }
    bool isPausing(uint64_t id) const {
        const auto it = runningControls_.constFind(id);
        return it != runningControls_.cend() && it->pauseFlag->load() && !it->resumeOnStop;
    }

    void setMaxConcurrent(int n);
    int maxConcurrent() const { return maxConcurrent_; }

    void setMaxHistorySize(int maxFinished);
    int maxHistorySize() const { return maxHistory_; }

    void cacheCapabilities(const EndpointSpec& ep, const EndpointCapabilities& caps);
    EndpointCapabilities cachedCapabilities(const EndpointSpec& ep) const;
    void clearCapabilityCache();

    const std::vector<TransferBatch>& batches() const { return batches_; }
    const std::vector<TransferTask>& tasks() const { return tasks_; }
    const TransferBatch* findBatch(uint64_t batchId) const;
    const TransferTask* findTask(uint64_t taskId) const;
    std::vector<TransferTask> tasksInBatch(uint64_t batchId) const;

    struct QueueStats {
        enum class Progress { Idle, Indeterminate, Normal, Paused };
        int active = 0;
        int queued = 0;
        int failed = 0;
        double speedBytesPerSec = 0.0;
        Progress progress = Progress::Idle;
        double fraction = 0.0;
    };

    bool hasUnfinishedTransfers() const;
    QueueStats queueStats() const;
    int activeCount() const { return queueStats().active; }
    int queuedCount() const { return queueStats().queued; }
    int failedCount() const { return queueStats().failed; }
    double aggregateSpeedBytesPerSec() const { return queueStats().speedBytesPerSec; }

    void shutdown();

signals:
    void folderConflictDetected(uint64_t batchId, const QString& path, bool canReplace);
    void batchAdded(const xsync::TransferBatch& batch);
    void batchUpdated(const xsync::TransferBatch& batch);
    void batchRemoved(uint64_t batchId);

    void taskAdded(const xsync::TransferTask& task);
    void taskUpdated(const xsync::TransferTask& task);
    void taskRemoved(uint64_t taskId, uint64_t batchId);

    // Removing a finished batch also removes all of its children.
    void finishedEntriesRemoved(const QSet<uint64_t>& taskIds, const QSet<uint64_t>& batchIds);
    void queueStatsChanged();
    void logMessage(const QString& message);
    void paneRefreshRequested(const QString& paneId);

private:
    struct TaskControl {
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        std::shared_ptr<std::atomic<bool>> pauseFlag;
        bool resumeOnStop = false;  // Only touched by the manager thread.
    };

    struct DispatchedJob {
        TransferTask task;
        TaskControl ctrl;
    };

    struct WorkerThreadHandle {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> exited;
    };

    struct ScanWorkerHandle {
        uint64_t batchId = 0;
        std::shared_ptr<std::atomic<bool>> cancelFlag;
        std::shared_ptr<std::atomic<bool>> doneFlag;
        std::shared_ptr<std::atomic<FolderConflictAction>> conflict;
        std::thread thread;
    };

    void resetProgressIfIdle();
    uint64_t enqueueDirectoryBatch(TransferTask dirTask);
    void startDirectoryScan(const TransferBatch& batch,
                            ProtocolPreference protoPref,
                            RemoteToRemotePolicy r2rPolicy, FolderConflictAction folderConflict);
    void scheduleNext();
    void ensureWorkerCapacity();
    void workerLoop(std::shared_ptr<std::atomic<bool>> exitedFlag);
    void cleanupExitedWorkers();
    void cleanupFinishedScanners();
    void finishFolderReplacement(TransferBatch& batch, bool allowSourceDelete);
    void recomputeBatchStats(uint64_t batchId, bool allowSourceDelete = false);
    struct TaskProgress;
    void publishWorkerUpdate(const TransferTask& task, const TaskProgress& before);
    void refreshBatchStatus(TransferBatch& batch, bool allowSourceDelete);
    void enforceHistoryBound();
    void removeFinishedEntries(const QSet<uint64_t>& taskIds, const QSet<uint64_t>& batchIds);

    int indexOfTask(uint64_t taskId) const;
    int indexOfBatch(uint64_t batchId) const;
    static bool isTaskTerminal(TransferStatus st);
    static bool isBatchTerminal(const TransferBatch& b);

    uint64_t nextTaskId_ = 1;
    uint64_t nextBatchId_ = 1;
    int maxConcurrent_ = 3;
    int maxHistory_ = kMaxFinishedTransferHistory;
    bool paused_ = false;
    QSet<uint64_t> pausedByQueue_;
    std::atomic<bool> shuttingDown_{false};
    int inFlightCount_ = 0;
    double completedBytes_ = 0.0;

    std::vector<TransferBatch> batches_;
    std::vector<TransferTask> tasks_;
    size_t nextQueued_ = 0;  // Earliest possible queued index. Rewind on erase, retry or resume.
    QHash<uint64_t, bool> batchPausedByUser_;
    QHash<uint64_t, bool> batchHadManualRemoval_;

    // Active per-task cancel/pause flags (accessed from main thread & worker cleanup)
    QHash<uint64_t, TaskControl> runningControls_;

    // Thread-safe dispatch queue for persistent-while-busy worker pool
    std::mutex workMutex_;
    std::condition_variable workCv_;
    std::deque<DispatchedJob> readyQueue_;
    std::vector<WorkerThreadHandle> workerThreads_;

    // Async directory scan threads
    std::vector<ScanWorkerHandle> scanWorkers_;

    mutable std::mutex capMutex_;
    QHash<QString, EndpointCapabilities> capCache_;
};

}  // namespace xsync
