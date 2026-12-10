#include "core/TransferManager.h"
#include "ui/UpdateDialog.h"

#include <QBuffer>
#include <QDialog>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QPushButton>
#include <QtTest/QtTest>

using namespace xsync;

namespace {

class MemoryReply final : public QNetworkReply {
public:
    explicit MemoryReply(const QNetworkRequest& request, QObject* parent) : QNetworkReply(parent) {
        setRequest(request);
        setUrl(request.url());
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }

    void deliver(QByteArray data) {
        body_.setData(std::move(data));
        body_.open(QIODevice::ReadOnly);
        emit readyRead();
        if (isFinished()) return;
        setFinished(true);
        emit finished();
    }

    void abort() override {
        if (isFinished()) return;
        setError(OperationCanceledError, QStringLiteral("Canceled"));
        setFinished(true);
        emit finished();
    }

    qint64 bytesAvailable() const override { return body_.bytesAvailable() + QNetworkReply::bytesAvailable(); }

protected:
    qint64 readData(char* data, qint64 size) override { return body_.read(data, size); }

private:
    QBuffer body_;
};

class UpdateNetwork final : public QNetworkAccessManager {
public:
    QPointer<MemoryReply> latest;
    QPointer<MemoryReply> download;
    int downloadCount = 0;

protected:
    QNetworkReply* createRequest(Operation, const QNetworkRequest& request, QIODevice*) override {
        auto* reply = new MemoryReply(request, this);
        if (request.url().host() == QStringLiteral("api.github.com")) {
            latest = reply;
        } else {
            download = reply;
            ++downloadCount;
        }
        return reply;
    }
};

QByteArray releaseFor(const QByteArray& installer) {
    const auto digest = QCryptographicHash::hash(installer, QCryptographicHash::Sha256);
    const QJsonObject asset{
        {"name", "xsync-windows-x64-setup.exe"},
        {"browser_download_url", "https://github.com/yqwu905/xsync/releases/download/v1.1.0/xsync-windows-x64-setup.exe"},
        {"state", "uploaded"},
        {"size", installer.size()},
        {"digest", QStringLiteral("sha256:") + QString::fromLatin1(digest.toHex())},
    };
    return QJsonDocument(QJsonObject{{"tag_name", "v1.1.0"}, {"draft", false}, {"prerelease", false},
                                     {"assets", QJsonArray{asset}}}).toJson();
}

}  // namespace

class TestUpdate : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QCoreApplication::setApplicationVersion(QStringLiteral("1.0.9")); }

    void backgroundDownloadSurvivesDialogAndWaitsForUserAndQueue() {
        const QByteArray payload("verified installer");
        TransferManager transfers;
        auto network = std::make_unique<UpdateNetwork>();
        auto* requests = network.get();
        UpdateManager updater(transfers, QStringLiteral("/CURRENTUSER"), std::move(network));
        QSignalSpy quitting(&updater, &UpdateManager::readyToQuit);
        QMainWindow window;
        updater.attachWindow(&window);
        window.show();
        auto* status = window.findChild<QPushButton*>();
        QVERIFY(status);
        QVERIFY(!status->isVisible());

        updater.startPeriodicChecks();
        QTRY_VERIFY_WITH_TIMEOUT(requests->latest, 8000);
        requests->latest->deliver(releaseFor(payload));
        QVERIFY(requests->download);
        QVERIFY(status->isVisible());
        QVERIFY(status->text().startsWith(QStringLiteral("Downloading update")));

        status->click();
        auto* dialog = window.findChild<QDialog*>();
        QVERIFY(dialog && dialog->isVisible());
        dialog->close();
        QTRY_VERIFY(!window.findChild<QDialog*>());
        requests->download->deliver(payload);
        QCOMPARE(status->text(), QStringLiteral("Install xsync v1.1.0"));
        QCOMPARE(quitting.count(), 0);

        QMainWindow secondWindow;
        updater.attachWindow(&secondWindow);
        secondWindow.show();
        QCOMPARE(secondWindow.findChild<QPushButton*>()->text(), status->text());
        updater.checkLatest();
        requests->latest->deliver(releaseFor(payload));
        QCOMPARE(requests->downloadCount, 1);

        transfers.setPaused(true);
        TransferTask task;
        task.sourcePath = QStringLiteral("/unused/source");
        task.destDir = QStringLiteral("/unused/destination");
        const auto id = transfers.enqueueTask(task);
        status->click();
        QCOMPARE(status->text(), QStringLiteral("Update waiting for transfers"));
        QCoreApplication::processEvents();
        QCOMPARE(quitting.count(), 0);

        transfers.cancelTask(id);
        QTRY_COMPARE(quitting.count(), 1);
        auto prepared = updater.takeInstaller();
        QVERIFY(prepared);
        QFile file(prepared->filePath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), payload);
    }

    void rejectsCorruptDownloadAndAllowsRetry() {
        const QByteArray payload("abc");
        TransferManager transfers;
        auto network = std::make_unique<UpdateNetwork>();
        auto* requests = network.get();
        UpdateManager updater(transfers, QStringLiteral("/CURRENTUSER"), std::move(network));
        QMainWindow window;
        updater.attachWindow(&window);

        updater.checkLatest();
        requests->latest->deliver(releaseFor(payload));
        requests->download->deliver("bad");
        QVERIFY(!updater.takeInstaller());
        auto* status = window.findChild<QPushButton*>();
        QCOMPARE(status->text(), QStringLiteral("Update available (v1.1.0)"));
        status->click();
        auto* dialog = window.findChild<QDialog*>();
        QVERIFY(dialog);
        QPushButton* retry = nullptr;
        for (auto* button : dialog->findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("Retry Download")) retry = button;
        }
        QVERIFY(retry);
        retry->click();
        QCOMPARE(requests->downloadCount, 2);
        requests->download->deliver(payload);
        QCOMPARE(status->text(), QStringLiteral("Install xsync v1.1.0"));
    }
};

QTEST_MAIN(TestUpdate)
#include "test_update.moc"
