#include "core/MemoryStats.h"
#include "core/TransferManager.h"
#include "core/Types.h"
#include "ui/FileListModel.h"
#include "ui/TransferQueueWidget.h"

#include <QDir>
#include <QFile>
#include <QPlainTextEdit>
#include <QTemporaryDir>
#include <QTreeView>
#include <QtTest/QtTest>
#include <memory>

using namespace xsync;

// Verifies xsync's structural anti-memory-leak invariants under sustained load.
class TestMemoryStability : public QObject {
    Q_OBJECT
private slots:
    void testFileListModelShrinkAndFlatRss() {
        FileListModel model;

        // Warm up once
        {
            std::vector<FileEntry> warm(5000);
            for (size_t i = 0; i < warm.size(); ++i) {
                warm[i].name = QStringLiteral("file_%1.bin").arg(i);
                warm[i].fullPath = QStringLiteral("/data/file_%1.bin").arg(i);
                warm[i].size = i * 1024;
            }
            model.setEntries(std::move(warm), true, QStringLiteral("/"));
        }
        const double baselineMb = MemoryStats::currentRssMegabytes();

        // Simulate browsing 300 large directories (1.5M FileEntry objects total)
        for (int iter = 0; iter < 300; ++iter) {
            std::vector<FileEntry> batch(5000);
            for (size_t i = 0; i < batch.size(); ++i) {
                batch[i].name = QStringLiteral("iter_%1_item_%2.dat").arg(iter).arg(i);
                batch[i].fullPath = QStringLiteral("/mnt/d%1/item_%2.dat").arg(iter).arg(i);
                batch[i].size = 4096;
            }
            model.setEntries(std::move(batch), true, QStringLiteral("/"));
        }

        // Navigate into a small folder -> capacity MUST shrink back down
        std::vector<FileEntry> tiny(5);
        for (size_t i = 0; i < tiny.size(); ++i) {
            tiny[i].name = QStringLiteral("small_%1.txt").arg(i);
            tiny[i].fullPath = QStringLiteral("/small_%1.txt").arg(i);
        }
        model.setEntries(std::move(tiny), true, QStringLiteral("/"));
        QVERIFY2(model.vectorCapacity() < 128,
                 qPrintable(QStringLiteral("Expected shrunk vector capacity < 128, got %1")
                                .arg(model.vectorCapacity())));

        MemoryStats::trimProcessMemory();
        const double afterMb = MemoryStats::currentRssMegabytes();
        const double deltaMb = afterMb - baselineMb;
        qInfo("Memory stability check: baseline=%.2f MB, after 1.5M entries=%.2f MB, delta=%.2f MB",
              baselineMb, afterMb, deltaMb);
        QVERIFY2(deltaMb < 15.0,
                 qPrintable(QStringLiteral("RSS grew unexpectedly by %1 MB").arg(deltaMb)));
    }

    void testTransferHistoryBoundedEviction() {
        TransferManager mgr;
        mgr.setPaused(true);
        mgr.setMaxHistorySize(50);

        // Enqueue 400 tasks and cancel them -> finished history must strictly cap at 50
        for (int i = 0; i < 400; ++i) {
            TransferTask t;
            t.sourceEndpoint = EndpointSpec::local();
            t.destEndpoint = EndpointSpec::local();
            t.sourcePath = QStringLiteral("/tmp/f_%1").arg(i);
            t.destDir = QStringLiteral("/tmp/dst");
            t.itemName = QStringLiteral("f_%1").arg(i);
            uint64_t id = mgr.enqueueTask(std::move(t));
            mgr.cancelTask(id);
        }
        QVERIFY2(mgr.tasks().size() <= 50,
                 qPrintable(QStringLiteral("Expected <= 50 bounded history tasks, got %1")
                                .arg(mgr.tasks().size())));
    }

    void testCancelAllWhileEvictingBatches() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        TransferManager manager;
        manager.setPaused(true);
        manager.setMaxHistorySize(10);
        for (int i = 0; i < 13; ++i) {
            TransferTask folder;
            folder.isDir = true;
            folder.sourcePath = root.filePath(QString::number(i));
            folder.destDir = root.filePath("out");
            QVERIFY(QDir().mkpath(folder.sourcePath));
            QFile file(folder.sourcePath + "/file");
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.close();
            manager.enqueueTask(folder);
        }
        QTRY_COMPARE(manager.activeCount(), 0);
        for (const auto& b : manager.batches())
            QVERIFY2(b.status == TransferStatus::Queued, qPrintable(b.statusMessage));
        QCOMPARE(manager.queuedCount(), 13);
        manager.cancelAll();
        QCOMPARE(manager.batches().size(), size_t(10));
        QCOMPARE(manager.tasks().size(), size_t(10));
        for (const auto& b : manager.batches()) QCOMPARE(b.status, TransferStatus::Canceled);
        manager.clearFinished();
        QVERIFY(manager.tasks().empty() && manager.batches().empty());
    }

    void testQueueWindowsShareManagerData() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("folder"));
        for (int i = 0; i < 3; ++i) {
            QFile file(root.filePath(QStringLiteral("folder/file-%1").arg(i)));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }

        auto manager = std::make_unique<TransferManager>();
        manager->setPaused(true);
        TransferQueueModel first(manager.get());
        TransferTask task;
        task.sourcePath = root.filePath("folder");
        task.destDir = root.filePath("destination");
        task.isDir = true;
        const auto batch = manager->enqueueTask(task);
        QTRY_COMPARE(first.rowCount(first.index(0, 0)), 3);
        TransferQueueModel second(manager.get());
        const auto firstId = manager->tasks()[0].id;
        const auto nextId = manager->tasks()[1].id;
        const QPersistentModelIndex child(first.index(1, 0, first.index(0, 0)));
        for (auto* model : {&first, &second}) {
            const auto parent = model->index(0, 0);
            QCOMPARE(model->batchForIndex(parent), manager->findBatch(batch));
            QCOMPARE(model->taskForIndex(model->index(1, 0, parent)), manager->findTask(nextId));
        }

        manager->removeTask(firstId);
        QVERIFY(child.isValid());
        QCOMPARE(child.row(), 0);
        QCOMPARE(first.idForIndex(child), nextId);
        manager->pauseTask(nextId);
        TransferQueueFilterProxy paused;
        paused.setSourceModel(&second);
        paused.setFilterMode(TransferQueueFilterProxy::FilterPaused);
        QCOMPARE(paused.rowCount(), 1);
        QCOMPARE(paused.rowCount(paused.index(0, 0)), 1);
        QCOMPARE(child.data(TransferQueueModel::RoleStatusInt).toInt(), int(TransferStatus::Paused));

        QSignalSpy removed(&first, &QAbstractItemModel::rowsRemoved);
        manager->removeBatch(batch);
        QCOMPARE(removed.count(), 1);
        QVERIFY(!child.isValid());
        QCOMPARE(first.rowCount(), 0);
        QCOMPARE(second.rowCount(), 0);
        QCOMPARE(paused.rowCount(), 0);

        task.isDir = false;
        task.sourcePath = root.filePath("folder/file-0");
        const auto file = manager->enqueueTask(task);
        const QPersistentModelIndex standalone(second.index(0, 0));
        QCOMPARE(second.taskForIndex(standalone), manager->findTask(file));
        manager.reset();
        QVERIFY(!standalone.isValid());
        QCOMPARE(first.rowCount(), 0);
        QCOMPARE(second.rowCount(), 0);
    }

    void testClearLargeFinishedBatchPreservesActiveRows() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("large"));
        QVERIFY(root.mkdir("active"));
        constexpr int files = 5000;
        for (int i = 0; i < files; ++i) {
            QFile file(root.filePath(QStringLiteral("large/file-%1").arg(i)));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        for (const QString& name : {QStringLiteral("first"), QStringLiteral("second")}) {
            QFile file(root.filePath(QStringLiteral("active/") + name));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }

        TransferManager manager;
        manager.setPaused(true);
        const auto enqueue = [&](const QString& path, bool folder) {
            TransferTask task;
            task.sourceEndpoint = EndpointSpec::local();
            task.destEndpoint = EndpointSpec::local();
            task.sourcePath = root.filePath(path);
            task.destDir = root.filePath("destination");
            task.isDir = folder;
            return manager.enqueueTask(std::move(task));
        };

        const auto finishedBatch = enqueue("large", true);
        const auto finishedFile = enqueue("large/file-0", false);
        QTRY_COMPARE_WITH_TIMEOUT(manager.tasksInBatch(finishedBatch).size(), size_t(files), 15000);
        manager.cancelAll();
        QCOMPARE(manager.findBatch(finishedBatch)->status, TransferStatus::Canceled);

        TransferQueueWidget widget(&manager);
        auto* model = widget.findChild<TransferQueueModel*>();
        auto* view = widget.findChild<QTreeView*>();
        QVERIFY(model && view);
        const auto activeBatch = enqueue("active", true);
        const auto queuedFile = enqueue("active/first", false);
        QTRY_COMPARE_WITH_TIMEOUT(manager.tasksInBatch(activeBatch).size(), size_t(2), 5000);
        const auto canceledChild = manager.tasksInBatch(activeBatch).front().id;
        manager.cancelTask(canceledChild);
        QVERIFY(manager.findBatch(activeBatch)->status == TransferStatus::Queued);

        const QPersistentModelIndex activeRoot(model->index(2, 0));
        const QPersistentModelIndex activeChild(model->index(0, 0, activeRoot));
        auto* proxy = qobject_cast<QAbstractProxyModel*>(view->model());
        QVERIFY(proxy);
        view->expand(proxy->mapFromSource(model->index(0, 0)));
        view->expand(proxy->mapFromSource(activeRoot));

        QSignalSpy rows(model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy stats(&manager, &TransferManager::queueStatsChanged);
        QElapsedTimer timer;
        timer.start();
        manager.clearFinished();
        qInfo("Cleared a finished batch of %d files in %lld ms", files,
              static_cast<long long>(timer.elapsed()));

        QCOMPARE(stats.count(), 1);
        QCOMPARE(rows.count(), 1);
        QVERIFY(!rows.first().first().value<QModelIndex>().isValid());
        QCOMPARE(rows.first().at(1).toInt(), 0);
        QCOMPARE(rows.first().at(2).toInt(), 1);
        QVERIFY(!manager.findBatch(finishedBatch));
        QVERIFY(!manager.findTask(finishedFile));
        QVERIFY(manager.findTask(queuedFile));
        QCOMPARE(manager.findTask(canceledChild)->status, TransferStatus::Canceled);
        QCOMPARE(manager.tasks().size(), size_t(3));
        QCOMPARE(model->rowCount(), 2);
        QVERIFY(activeRoot.isValid() && activeChild.isValid());
        QCOMPARE(model->idForIndex(activeRoot), activeBatch);
        QCOMPARE(model->idForIndex(activeChild), canceledChild);
        QVERIFY(view->isExpanded(proxy->mapFromSource(activeRoot)));

        manager.clearFinished();
        QCOMPARE(rows.count(), 1);
        QCOMPARE(stats.count(), 1);
    }

    void testBoundedActivityLogWidget() {
        QPlainTextEdit logView;
        logView.setMaximumBlockCount(kMaxLogLines);
        for (int i = 0; i < 5000; ++i) {
            logView.appendPlainText(QStringLiteral("Transfer log line #%1").arg(i));
        }
        QVERIFY(logView.blockCount() <= kMaxLogLines);
    }
};

QTEST_MAIN(TestMemoryStability)
#include "test_memory_stability.moc"
