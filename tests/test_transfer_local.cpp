#include "core/FileSystemBackend.h"
#include "core/ProtocolNegotiator.h"
#include "core/SshClient.h"
#include "core/TransferManager.h"
#include "ui/FileListModel.h"
#include "ui/FileTableView.h"
#include "ui/TransferQueueWidget.h"

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QMimeData>
#include <QSignalSpy>
#include <QPushButton>
#include <QTreeView>
#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QtTest>

using namespace xsync;

class TestTransferLocal : public QObject {
    Q_OBJECT
private slots:
    void testQueueToolbarClicks() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QFile file(temp.filePath("source"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.resize(1024 * 1024));
        file.close();
        TransferManager manager;
        manager.setPaused(true);
        TransferQueueWidget panel(&manager);
        panel.resize(1200, 320);
        panel.show();
        auto* tree = panel.findChild<QTreeView*>();
        auto* pause = panel.findChild<QPushButton*>("pauseSelectedBtn");
        auto* resume = panel.findChild<QPushButton*>("resumeSelectedBtn");
        auto* remove = panel.findChild<QPushButton*>("removeSelectedBtn");
        auto* all = panel.findChild<QPushButton*>("pauseAllBtn");
        QVERIFY(tree && pause && resume && remove && all);
        TransferTask task;
        task.sourceEndpoint = task.destEndpoint = EndpointSpec::local();
        task.sourcePath = file.fileName();
        task.destDir = temp.filePath("out");
        QVERIFY(QDir().mkpath(task.destDir));
        const auto first = manager.enqueueTask(task);
        const auto second = manager.enqueueTask(task);
        const auto click = [](QWidget* button) { QTest::mouseClick(button, Qt::LeftButton); };
        QTRY_VERIFY(tree->visualRect(tree->model()->index(0, 1)).isValid());
        QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier,
                          tree->visualRect(tree->model()->index(0, 1)).center());
        QVERIFY(pause->isEnabled());
        click(pause);
        QCOMPARE(manager.findTask(first)->status, TransferStatus::Paused);
        QCOMPARE(manager.findTask(second)->status, TransferStatus::Queued);
        QVERIFY(resume->isEnabled());
        click(resume);
        QCOMPARE(manager.findTask(first)->status, TransferStatus::Queued);
        click(remove);
        QVERIFY(!manager.findTask(first));
        QVERIFY(manager.findTask(second));
        panel.selectTransfer(false, second);
        click(all);
        QVERIFY(!manager.isPaused());
        click(all);
        QVERIFY(manager.isPaused());
        QTRY_COMPARE(manager.findTask(second)->status, TransferStatus::Paused);
        click(all);
        QTRY_COMPARE(manager.findTask(second)->status, TransferStatus::Completed);
        QVERIFY(!pause->isEnabled());
        click(remove);
        QVERIFY(manager.tasks().empty());

        click(all);
        task.isDir = true;
        task.sourcePath = temp.filePath("folder");
        QVERIFY(QDir().mkpath(task.sourcePath));
        QVERIFY(file.copy(task.sourcePath + "/item"));
        const auto folder = manager.enqueueTask(task);
        QTRY_COMPARE(manager.findBatch(folder)->status, TransferStatus::Queued);
        panel.selectTransfer(true, folder);
        click(pause);
        QCOMPARE(manager.findBatch(folder)->status, TransferStatus::Paused);
        click(all);
        QCOMPARE(manager.findBatch(folder)->status, TransferStatus::Paused);
        click(resume);
        click(pause);
        click(resume);
        QTRY_COMPARE(manager.findBatch(folder)->status, TransferStatus::Completed);
        click(remove);
        QVERIFY(!manager.findBatch(folder));
        QVERIFY(manager.tasks().empty());
    }

    void testRecursiveRsyncLoopback() {
        if (!qEnvironmentVariableIsSet("XSYNC_TEST_RSYNC"))
            QSKIP("Set XSYNC_TEST_RSYNC and loopback SSH settings for directory rsync");
        SshGlobalInit init;
        SessionProfile profile;
        profile.host = QStringLiteral("127.0.0.1");
        profile.port = qEnvironmentVariable("XSYNC_TEST_SSH_PORT").toUShort();
        profile.username = qEnvironmentVariable("XSYNC_TEST_SSH_USER");
        profile.authType = AuthType::PrivateKey;
        profile.privateKeyPath = qEnvironmentVariable("XSYNC_TEST_SSH_KEY");
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto src = temp.filePath("source tree");
        QVERIFY(QDir().mkpath(src + "/nested/empty"));
        for (int n = 0; n < 20; ++n) {
            QFile file(src + "/nested/file " + QString::number(n));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("data"), 4);
        }
        TransferManager manager;
        QSignalSpy log(&manager, &TransferManager::logMessage);
        TransferTask task;
        task.sourceEndpoint = EndpointSpec::local();
        task.destEndpoint = EndpointSpec::remote(profile);
        task.sourcePath = src;
        task.destDir = temp.filePath("upload");
        task.itemName = "renamed folder";
        task.isDir = true;
        bool sawFile = false;
        connect(&manager, &TransferManager::batchUpdated, this, [&](const TransferBatch& b) {
            if (b.statusMessage.contains("nested/file ")) sawFile = true;
        });
        for (int pass = 0; pass < 3; ++pass) {
            if (pass == 2) {
                std::swap(task.sourceEndpoint, task.destEndpoint);
                task.sourcePath = task.destDir + "/" + task.itemName;
                task.destDir = temp.filePath("download");
            }
            log.clear();
            const auto id = manager.enqueueTask(task);
            QTRY_VERIFY_WITH_TIMEOUT(manager.findBatch(id)->finishedAt.isValid(), 15000);
            QStringList lines;
            for (const auto& entry : log) lines << entry.first().toString();
            const auto* batch = manager.findBatch(id);
            QVERIFY2(batch->status == TransferStatus::Completed && batch->activeProtocol == TransferProtocol::Rsync,
                     qPrintable(lines.join('\n')));
            QCOMPARE(lines.filter("Launching rsync").size(), 1);
            QCOMPARE(manager.tasksInBatch(id).size(), size_t(1));
            const auto dest = task.destDir + "/" + task.itemName;
            QVERIFY(QFileInfo(dest + "/nested/empty").isDir());
            QFile file(dest + "/nested/file 19");
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), QByteArray("data"));
            if (pass == 1) QCOMPARE(batch->transferredBytes, uint64_t(0));
        }
        QVERIFY(sawFile);

        auto caps = manager.cachedCapabilities(EndpointSpec::local());
        caps.rsyncPath = temp.filePath("missing-rsync");
        manager.cacheCapabilities(EndpointSpec::local(), caps);
        task.destDir = temp.filePath("fallback");
        log.clear();
        const auto id = manager.enqueueTask(task);
        QTRY_VERIFY_WITH_TIMEOUT(manager.findBatch(id)->finishedAt.isValid(), 15000);
        QCOMPARE(manager.findBatch(id)->status, TransferStatus::Completed);
        QCOMPARE(manager.findBatch(id)->activeProtocol, TransferProtocol::Sftp);
        QVERIFY(QFileInfo::exists(task.destDir + "/renamed folder/nested/file 19"));
        QStringList lines;
        for (const auto& entry : log) lines << entry.first().toString();
        QCOMPARE(lines.filter("degrading to SFTP").size(), 1);
    }

    void testFolderConflictChoices() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkpath("source/folder"));
        for (const auto& directory : {"merge/folder", "replace/folder", "skip/folder", "cancel/folder", "empty-target/folder"})
            QVERIFY(root.mkpath(QString::fromLatin1(directory)));
        const auto write = [&](const QString& path, const QByteArray& contents) {
            QFile file(root.filePath(path));
            return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
        };
        QVERIFY(write("source/folder/new.txt", "new"));
        QVERIFY(root.mkpath("empty-source/folder"));
        QVERIFY(write("empty-target/folder/old.txt", "old"));
        for (const auto& destination : {"merge", "replace", "skip", "cancel"})
            QVERIFY(write(QString::fromLatin1(destination) + "/folder/old.txt", "old"));

        TransferManager transfers;
        FolderConflictAction choice = FolderConflictAction::Skip;
        int prompts = 0;
        connect(&transfers, &TransferManager::folderConflictDetected, this,
                [&](uint64_t id, const QString& path, bool canReplace) {
            ++prompts;
            QVERIFY(path.endsWith("/folder"));
            QVERIFY(canReplace);
            transfers.resolveFolderConflict(id, choice);
        });
        QString source = QStringLiteral("source/folder");
        const auto submit = [&](const QString& destination) {
            TransferTask task;
            task.sourceEndpoint = EndpointSpec::local();
            task.destEndpoint = EndpointSpec::local();
            task.sourcePath = root.filePath(source);
            task.destDir = root.filePath(destination);
            task.isDir = true;
            task.folderConflict = FolderConflictAction::Ask;
            return transfers.enqueueTask(std::move(task));
        };

        const auto skipped = submit("skip");
        QTRY_COMPARE(transfers.findBatch(skipped)->status, TransferStatus::Canceled);
        QVERIFY(root.exists("skip/folder/old.txt"));
        QVERIFY(!root.exists("skip/folder/new.txt"));
        QVERIFY(transfers.tasksInBatch(skipped).empty());

        choice = FolderConflictAction::Merge;
        const auto merged = submit("merge");
        QTRY_COMPARE(transfers.findBatch(merged)->status, TransferStatus::Completed);
        QVERIFY(root.exists("merge/folder/old.txt"));
        QVERIFY(root.exists("merge/folder/new.txt"));
        QVERIFY(transfers.findBatch(merged)->backupPath.isEmpty());

        choice = FolderConflictAction::Replace;
        const auto replaced = submit("replace");
        QTRY_COMPARE(transfers.findBatch(replaced)->status, TransferStatus::Completed);
        QVERIFY(!root.exists("replace/folder/old.txt"));
        QVERIFY(root.exists("replace/folder/new.txt"));
        QVERIFY(transfers.findBatch(replaced)->backupPath.isEmpty());
        QVERIFY(QDir(root.filePath("replace")).entryList({"xsync-backup-*"}, QDir::Dirs).isEmpty());

        source = QStringLiteral("empty-source/folder");
        const auto emptied = submit("empty-target");
        QTRY_COMPARE(transfers.findBatch(emptied)->status, TransferStatus::Completed);
        QVERIFY(root.exists("empty-target/folder"));
        QVERIFY(!root.exists("empty-target/folder/old.txt"));
        QVERIFY(QDir(root.filePath("empty-target")).entryList({"xsync-backup-*"}, QDir::Dirs).isEmpty());

        source = QStringLiteral("source/folder");
        transfers.setPaused(true);
        const auto canceled = submit("cancel");
        QTRY_COMPARE(transfers.tasksInBatch(canceled).size(), size_t(1));
        transfers.cancelBatch(canceled);
        QTRY_COMPARE(transfers.findBatch(canceled)->status, TransferStatus::Canceled);
        const auto backupPath = transfers.findBatch(canceled)->backupPath;
        QVERIFY(!backupPath.isEmpty());
        QVERIFY(QDir(backupPath).exists("old.txt"));
        QVERIFY(!root.exists("cancel/folder/new.txt"));
        QCOMPARE(prompts, 5);
    }

    void testPendingTransfersBlockUpdatesWhileQueueIsPaused() {
        TransferManager manager;
        QVERIFY(!manager.hasUnfinishedTransfers());
        manager.setPaused(true);
        TransferTask task;
        task.sourcePath = QStringLiteral("/unused/source");
        task.destDir = QStringLiteral("/unused/destination");
        const auto id = manager.enqueueTask(task);
        QVERIFY(manager.hasUnfinishedTransfers());
        manager.pauseTask(id);
        QVERIFY(manager.hasUnfinishedTransfers());
        manager.cancelTask(id);
        QVERIFY(!manager.hasUnfinishedTransfers());
    }

    void testQueueProgressAcrossFilesAndFolders() {
        using Progress = TransferManager::QueueStats::Progress;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("folder"));
        QFile child(root.filePath("folder/child"));
        QVERIFY(child.open(QIODevice::WriteOnly));
        QCOMPARE(child.write("abc"), qint64(3));
        child.close();
        QFile file(root.filePath("file"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("x"), qint64(1));
        file.close();

        TransferManager manager;
        QCOMPARE(manager.queueStats().progress, Progress::Idle);
        TransferTask folder;
        folder.sourcePath = root.filePath("folder");
        folder.destDir = root.filePath("dst");
        folder.isDir = true;
        const auto batch = manager.enqueueTask(folder);
        QCOMPARE(manager.queueStats().progress, Progress::Indeterminate);
        manager.setPaused(true);
        QTRY_COMPARE(manager.queueStats().queued, 1);
        manager.pauseBatch(batch);

        TransferTask single;
        single.sourcePath = file.fileName();
        single.destDir = folder.destDir;
        single.totalBytes = 1;
        const auto id = manager.enqueueTask(single);
        QCOMPARE(manager.queueStats().progress, Progress::Paused);
        double liveFraction = 0.0;
        connect(&manager, &TransferManager::taskUpdated, this, [&](const TransferTask& task) {
            if (task.id == id && task.status == TransferStatus::Running)
                liveFraction = manager.queueStats().fraction;
        });
        manager.setPaused(false);
        QCOMPARE(manager.queueStats().progress, Progress::Normal);
        QTRY_COMPARE(manager.findTask(id)->status, TransferStatus::Completed);
        QCOMPARE(liveFraction, 0.25);
        QCOMPARE(manager.queueStats().progress, Progress::Paused);
        QCOMPARE(manager.queueStats().fraction, 0.25);

        manager.clearFinished();
        manager.resumeBatch(batch);
        QCOMPARE(manager.queueStats().progress, Progress::Normal);
        QCOMPARE(manager.queueStats().fraction, 0.25);
        QTRY_COMPARE(manager.queueStats().progress, Progress::Idle);
        QCOMPARE(manager.findBatch(batch)->status, TransferStatus::Completed);

        // A new queue starts at zero even while the completed folder is in history.
        manager.setPaused(true);
        manager.enqueueTask(single);
        QCOMPARE(manager.queueStats().fraction, 0.0);
        manager.cancelAll();
        QCOMPARE(manager.queueStats().progress, Progress::Idle);
    }

    void testQueueProgressWithUnknownSizeAndFailure() {
        using Progress = TransferManager::QueueStats::Progress;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        TransferManager manager;
        TransferTask missing;
        missing.sourcePath = temp.filePath("missing");
        missing.destDir = temp.path();
        manager.enqueueTask(missing);
        QCOMPARE(manager.queueStats().progress, Progress::Indeterminate);
        QTRY_COMPARE(manager.queueStats().failed, 1);
        QCOMPARE(manager.queueStats().progress, Progress::Idle);
    }

    void testCopyProgressCancelAndOverwrite() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto src = temp.filePath(QStringLiteral("\u6e90.bin"));
        const auto dst = temp.filePath(QStringLiteral("nested/\u76ee\u6807.bin"));
        const QByteArray data(2 * 1024 * 1024 + 31, 'x');
        QFile source(src);
        QVERIFY(source.open(QIODevice::WriteOnly));
        QCOMPARE(source.write(data), data.size());
        source.close();

        QString error;
        std::atomic<bool> canceled{false};
        const auto cancelOnProgress = [&](uint64_t, uint64_t) { canceled.store(true); };
        QVERIFY(!LocalFileSystem::copyFileStreaming(src, dst, cancelOnProgress, &canceled, error));
        QCOMPARE(error, QStringLiteral("Canceled"));
        QVERIFY(!QFile::exists(dst));

        canceled.store(false);
        uint64_t last = 0;
        const auto progress = [&](uint64_t copied, uint64_t total) {
            QCOMPARE(total, static_cast<uint64_t>(data.size()));
            QVERIFY(last <= copied && copied <= total);
            last = copied;
        };
        QVERIFY2(LocalFileSystem::copyFileStreaming(src, dst, progress, &canceled, error), qPrintable(error));
        QCOMPARE(last, static_cast<uint64_t>(data.size()));
        QFile destination(dst);
        QVERIFY(destination.open(QIODevice::ReadOnly));
        QCOMPARE(destination.readAll(), data);
        destination.close();

        // Cancellation before opening an existing destination must preserve its contents.
        QVERIFY(source.resize(1));
        canceled.store(true);
        QVERIFY(!LocalFileSystem::copyFileStreaming(src, dst, {}, &canceled, error));
        QVERIFY(destination.open(QIODevice::ReadOnly));
        QCOMPARE(destination.readAll(), data);
        destination.close();

        for (const int size : {1, 0}) {
            QVERIFY(source.resize(size));
            QVERIFY2(LocalFileSystem::copyFileStreaming(src, dst, {}, nullptr, error), qPrintable(error));
            QVERIFY(destination.open(QIODevice::ReadOnly));
            QCOMPARE(destination.readAll(), data.left(size));
            destination.close();
        }
    }

    // Opt in with a local OpenSSH server that shares the test process's filesystem.
    void testSftpLoopback() {
        if (!qEnvironmentVariableIsSet("XSYNC_TEST_SSH_PORT"))
            QSKIP("Set XSYNC_TEST_SSH_PORT, XSYNC_TEST_SSH_USER and XSYNC_TEST_SSH_KEY for loopback SFTP");

        SshGlobalInit init;
        SessionProfile profile;
        profile.host = QStringLiteral("127.0.0.1");
        profile.port = qEnvironmentVariable("XSYNC_TEST_SSH_PORT").toUShort();
        profile.username = qEnvironmentVariable("XSYNC_TEST_SSH_USER");
        profile.authType = AuthType::PrivateKey;
        profile.privateKeyPath = qEnvironmentVariable("XSYNC_TEST_SSH_KEY");
        QVERIFY(profile.isValid() && !profile.privateKeyPath.isEmpty());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto src = temp.filePath("source");
        const auto remote = temp.filePath("new/nested/remote");
        const auto dst = temp.filePath("download");

        SshClient client;
        QString error;
        QVERIFY2(client.connectToHost(profile, error), qPrintable(error));
        for (const int size : {0, 1024, 2 * int(kTransferBufferSize) + 137}) {
            QByteArray data(size, Qt::Uninitialized);
            for (int i = 0; i < size; ++i) data[i] = static_cast<char>((i * 31 + i / 256) & 255);
            QFile source(src);
            QVERIFY(source.open(QIODevice::WriteOnly));
            QCOMPARE(source.write(data), data.size());
            source.close();
            const int repetitions = size == 1024 ? 128 : 1;
            for (int i = 0; i < repetitions; ++i) {
                QVERIFY2(client.uploadFileSftp(src, remote, {}, nullptr, error), qPrintable(error));
                QVERIFY2(client.downloadFileSftp(remote, dst, {}, nullptr, error), qPrintable(error));
                QFile copy(dst);
                QVERIFY(copy.open(QIODevice::ReadOnly));
                QCOMPARE(copy.readAll(), data);
            }
        }

        SshClient peer;
        QVERIFY2(peer.connectToHost(profile, error), qPrintable(error));
        const auto relay = temp.filePath("relay");
        QVERIFY2(SshClient::relayFileStream(client, remote, true, peer, relay, true, {}, nullptr, error),
                 qPrintable(error));
        QFile source(src), copy(relay);
        QVERIFY(source.open(QIODevice::ReadOnly) && copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), source.readAll());
    }

    void testBatchProgressAfterRetryAndResize() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("src"));
        for (int i = 0; i < 12; ++i) {
            QFile f(root.filePath(QStringLiteral("src/%1").arg(i)));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write("a"), qint64(1));
        }
        TransferManager manager;
        manager.setPaused(true);
        TransferTask folder;
        folder.isDir = true;
        folder.sourcePath = root.filePath("src");
        folder.destDir = root.filePath("dst");
        const auto id = manager.enqueueTask(folder);
        QTRY_COMPARE(manager.findBatch(id)->totalFiles, 12);
        manager.setMaxConcurrent(1);
        const auto missing = manager.tasks().front().id;
        const auto paused = manager.tasks().back().id;
        const auto path = manager.findTask(missing)->sourcePath;
        QVERIFY(QFile::remove(path));
        // Changing a sibling synchronously rebuilds the aggregate during notification.
        const auto connection = connect(&manager, &TransferManager::taskUpdated, this,
                                        [&](const TransferTask& t) {
            if (t.status == TransferStatus::Completed) manager.pauseTask(paused);
        });
        manager.setPaused(false);
        QTRY_COMPARE(manager.findBatch(id)->status, TransferStatus::Paused);
        QCOMPARE(manager.findBatch(id)->completedFiles, 10);
        QCOMPARE(manager.findBatch(id)->activeFiles, 0);
        QCOMPARE(manager.findBatch(id)->failedFiles, 1);
        disconnect(connection);
        manager.resumeTask(paused);
        QTRY_COMPARE(manager.findBatch(id)->status, TransferStatus::Failed);
        QCOMPARE(manager.findBatch(id)->completedFiles, 11);

        QFile retry(path);
        QVERIFY(retry.open(QIODevice::WriteOnly));
        QCOMPARE(retry.write("changed"), qint64(7));
        retry.close();
        manager.retryTask(missing);
        QCOMPARE(manager.queueStats().fraction, 0.0);
        QTRY_COMPARE(manager.findBatch(id)->status, TransferStatus::Completed);
        const auto* batch = manager.findBatch(id);
        QCOMPARE(batch->activeFiles, 0);
        QCOMPARE(batch->failedFiles, 0);
        QCOMPARE(batch->completedFiles, 12);
        QCOMPARE(batch->totalBytes, uint64_t(18));
        QCOMPARE(batch->transferredBytes, batch->totalBytes);
        QCOMPARE(batch->speedBytesPerSec, 0.0);
        QCOMPARE(batch->progressPercent, 100);
    }

    void testLocalFileAndDirectoryTransfer() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        const QString srcRoot = tmp.filePath(QStringLiteral("src"));
        const QString dstRoot = tmp.filePath(QStringLiteral("dst"));
        QDir().mkpath(srcRoot + QStringLiteral("/sub/nested"));
        QDir().mkpath(dstRoot);

        // Write a 2 MB binary file (larger than 256 KiB buffer to exercise multi-chunk loop)
        QByteArray payload(2 * 1024 * 1024 + 137, '\0');
        for (int i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>((i * 31) & 0xFF);
        }
        {
            QFile f(srcRoot + QStringLiteral("/big.bin"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(payload), qint64(payload.size()));
        }
        {
            QFile f(srcRoot + QStringLiteral("/sub/nested/hello.txt"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("hello xsync");
        }

        TransferManager mgr;
        int completedCount = 0;
        connect(&mgr, &TransferManager::taskUpdated, this, [&](const TransferTask& t) {
            if (t.status == TransferStatus::Completed) ++completedCount;
        });

        // 1. Copy 2 MB file
        TransferTask t1;
        t1.sourceEndpoint = EndpointSpec::local();
        t1.destEndpoint = EndpointSpec::local();
        t1.sourcePath = srcRoot + QStringLiteral("/big.bin");
        t1.destDir = dstRoot;
        t1.itemName = QStringLiteral("big.bin");
        mgr.enqueueTask(t1);

        // 2. Copy nested directory recursively (expands into batch + 1 child file task)
        TransferTask t2;
        t2.sourceEndpoint = EndpointSpec::local();
        t2.destEndpoint = EndpointSpec::local();
        t2.sourcePath = srcRoot + QStringLiteral("/sub");
        t2.destDir = dstRoot;
        t2.itemName = QStringLiteral("sub");
        t2.isDir = true;
        mgr.enqueueTask(t2);

        QTRY_COMPARE_WITH_TIMEOUT(completedCount, 2, 10000);

        // Verify byte-exact copy
        QFile dstBig(dstRoot + QStringLiteral("/big.bin"));
        QVERIFY(dstBig.open(QIODevice::ReadOnly));
        QCOMPARE(dstBig.readAll(), payload);

        QFile dstNested(dstRoot + QStringLiteral("/sub/nested/hello.txt"));
        QVERIFY(dstNested.open(QIODevice::ReadOnly));
        QCOMPARE(dstNested.readAll(), QByteArray("hello xsync"));

        // 3. Test Cut (deleteSourceAfter)
        TransferTask t3;
        t3.sourceEndpoint = EndpointSpec::local();
        t3.destEndpoint = EndpointSpec::local();
        t3.sourcePath = srcRoot + QStringLiteral("/big.bin");
        t3.destDir = dstRoot + QStringLiteral("/moved");
        t3.itemName = QStringLiteral("big.bin");
        t3.deleteSourceAfter = true;
        QDir().mkpath(t3.destDir);
        mgr.enqueueTask(t3);

        QTRY_COMPARE_WITH_TIMEOUT(completedCount, 3, 10000);
        QVERIFY(!QFile::exists(srcRoot + QStringLiteral("/big.bin")));
        QVERIFY(QFile::exists(dstRoot + QStringLiteral("/moved/big.bin")));
    }

    void testDirectoryBatchExpansionPauseRemoveAndErrors() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        const QString srcFolder = tmp.filePath(QStringLiteral("dataset"));
        const QString dstRoot1 = tmp.filePath(QStringLiteral("out1"));
        const QString dstRoot2 = tmp.filePath(QStringLiteral("out2"));
        QDir().mkpath(srcFolder + QStringLiteral("/nested"));
        QDir().mkpath(dstRoot1);
        QDir().mkpath(dstRoot2);

        const QStringList relFiles = {
            QStringLiteral("a.txt"),
            QStringLiteral("b.txt"),
            QStringLiteral("nested/c.txt"),
            QStringLiteral("nested/d.txt")
        };
        for (const QString& rel : relFiles) {
            QFile f(srcFolder + QLatin1Char('/') + rel);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(rel.toUtf8());
        }

        TransferManager mgr;
        TransferQueueModel model(&mgr);
        mgr.setPaused(true);

        // Enqueue directory while paused -> expands into 1 batch with 4 individual file children
        TransferTask dirTask;
        dirTask.sourceEndpoint = EndpointSpec::local();
        dirTask.destEndpoint = EndpointSpec::local();
        dirTask.sourcePath = srcFolder;
        dirTask.destDir = dstRoot1;
        dirTask.itemName = QStringLiteral("dataset");
        dirTask.isDir = true;
        const uint64_t batchId = mgr.enqueueTask(dirTask);

        QTRY_VERIFY_WITH_TIMEOUT(mgr.tasksInBatch(batchId).size() == 4, 5000);
        QCOMPARE(model.rowCount(), 1);
        const QModelIndex batchIdx = model.index(0, 0);
        QCOMPARE(model.rowCount(batchIdx), 4);
        QCOMPARE(model.data(model.index(0, TransferQueueModel::ColFiles)).toString(),
                 QStringLiteral("0 / 4"));

        // 1. Selective Pause & Selective Delete inside the directory batch!
        const auto children = mgr.tasksInBatch(batchId);
        const uint64_t pausedChildId = children[0].id;
        const QString pausedRel = children[0].relativePath;
        const uint64_t removedChildId = children[1].id;
        const QString removedRel = children[1].relativePath;

        mgr.pauseTask(pausedChildId);
        mgr.removeTask(removedChildId);

        QCOMPARE(model.rowCount(batchIdx), 3);
        const TransferBatch* bMid = mgr.findBatch(batchId);
        QVERIFY(bMid != nullptr);
        QCOMPARE(bMid->totalFiles, 3);
        QCOMPARE(bMid->pausedFiles, 1);

        // Resume queue -> remaining 2 non-paused files transfer, paused file stays Paused, deleted file skipped!
        mgr.setPaused(false);
        QTRY_VERIFY_WITH_TIMEOUT(mgr.findBatch(batchId) && mgr.findBatch(batchId)->completedFiles == 2, 5000);
        QCOMPARE(mgr.findBatch(batchId)->pausedFiles, 1);
        QCOMPARE(mgr.findBatch(batchId)->status, TransferStatus::Paused);
        QVERIFY(!QFile::exists(dstRoot1 + QStringLiteral("/dataset/") + removedRel));
        QVERIFY(!QFile::exists(dstRoot1 + QStringLiteral("/dataset/") + pausedRel));

        // Now resume the individually paused file -> batch completes 3 / 3!
        mgr.resumeTask(pausedChildId);
        QTRY_VERIFY_WITH_TIMEOUT(mgr.findBatch(batchId) && mgr.findBatch(batchId)->status == TransferStatus::Completed, 5000);
        QCOMPARE(model.data(model.index(0, TransferQueueModel::ColFiles)).toString(),
                 QStringLiteral("3 / 3"));
        QVERIFY(QFile::exists(dstRoot1 + QStringLiteral("/dataset/") + pausedRel));

        // 2. Per-file error reporting: missing source file records exact error while sibling succeeds
        TransferTask badFile;
        badFile.sourceEndpoint = EndpointSpec::local();
        badFile.destEndpoint = EndpointSpec::local();
        badFile.sourcePath = tmp.filePath(QStringLiteral("does_not_exist.bin"));
        badFile.destDir = dstRoot2;
        badFile.itemName = QStringLiteral("does_not_exist.bin");
        const uint64_t badId = mgr.enqueueTask(badFile);

        TransferTask goodFile;
        goodFile.sourceEndpoint = EndpointSpec::local();
        goodFile.destEndpoint = EndpointSpec::local();
        goodFile.sourcePath = srcFolder + QStringLiteral("/a.txt");
        goodFile.destDir = dstRoot2;
        goodFile.itemName = QStringLiteral("a.txt");
        const uint64_t goodId = mgr.enqueueTask(goodFile);

        QTRY_VERIFY_WITH_TIMEOUT(
            mgr.findTask(badId) && mgr.findTask(badId)->status == TransferStatus::Failed &&
            mgr.findTask(goodId) && mgr.findTask(goodId)->status == TransferStatus::Completed,
            5000);

        QVERIFY(!mgr.findTask(badId)->errorMessage.isEmpty());
        QCOMPARE(mgr.failedCount(), 1);

        // Verify TransferQueueFilterProxy FilterFailed isolates the failed file
        TransferQueueFilterProxy failedFilter;
        failedFilter.setSourceModel(&model);
        failedFilter.setFilterMode(TransferQueueFilterProxy::FilterFailed);
        QCOMPARE(failedFilter.rowCount(), 1);
        QVERIFY(failedFilter.data(failedFilter.index(0, TransferQueueModel::ColStatus))
                    .toString()
                    .contains(QStringLiteral("Error:")));
    }

    void testExplorerClipboardCtrlCVIntegration() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString f1 = tmp.filePath(QStringLiteral("doc1.txt"));
        {
            QFile f(f1);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("clipboard test");
        }

        // Simulate Windows Explorer Ctrl+C placing file URLs onto OS clipboard
        auto* explorerMime = new QMimeData();
        explorerMime->setUrls({QUrl::fromLocalFile(f1)});
        QApplication::clipboard()->setMimeData(explorerMime);

        // Target Remote FileTableView receives Ctrl+V paste
        SessionProfile remoteProf = SessionProfile::createNew();
        remoteProf.host = QStringLiteral("10.0.0.1");
        remoteProf.username = QStringLiteral("alice");

        FileTableView view;
        view.setContextInfo(EndpointSpec::remote(remoteProf), QStringLiteral("/home/alice/uploads"));

        QSignalSpy spy(&view, &FileTableView::externalLocalFilesDropped);
        view.pasteFromClipboard();

        QCOMPARE(spy.count(), 1);
        const QStringList droppedPaths = spy.at(0).at(0).toStringList();
        const QString targetDir = spy.at(0).at(1).toString();
        QCOMPARE(droppedPaths.size(), 1);
        QCOMPARE(QDir::cleanPath(droppedPaths[0]), QDir::cleanPath(f1));
        QCOMPARE(targetDir, QStringLiteral("/home/alice/uploads"));
    }

    void testLocalProbeFindsRsyncOnLinux() {
        auto caps = ProtocolNegotiator::probeLocal(true);
        QVERIFY(caps.probed);
        QVERIFY(caps.hasSftp);
        QVERIFY(caps.hasScp);
#ifndef _WIN32
        // In our Linux CI/VM environment, rsync and ssh are installed
        QVERIFY(caps.hasRsync);
        QVERIFY(caps.hasSsh);
#endif
    }
};

QTEST_MAIN(TestTransferLocal)
#include "test_transfer_local.moc"
