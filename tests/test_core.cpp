#include "core/ProtocolNegotiator.h"
#include "core/ReleaseUpdate.h"
#include "core/SecretStore.h"
#include "core/SessionStore.h"
#include "core/ShellUtils.h"
#include "core/Types.h"
#include "ui/FileListModel.h"
#include "ui/FileTableView.h"
#include "ui/PathBreadcrumbBar.h"
#include "ui/SessionEditDialog.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonObject>
#include <QPushButton>
#include <QTemporaryDir>
#include <QtTest/QtTest>

using namespace xsync;

class TestCore : public QObject {
    Q_OBJECT
private slots:
    void testUpdaterSelectsStableOfficialAssets() {
        const auto officialBase = QStringLiteral("https://github.com/yqwu905/xsync/releases/download/v1.10.0/");
        QJsonObject installer{
            {"name", "xsync-windows-x64-setup.exe"}, {"state", "uploaded"}, {"size", 12345},
            {"browser_download_url", officialBase + "xsync-windows-x64-setup.exe"},
            {"digest", QStringLiteral("sha256:") + QString(64, QLatin1Char('a'))}
        };
        const QJsonObject portable{
            {"name", "xsync-windows-x64-portable.zip"}, {"state", "uploaded"}, {"size", 54321},
            {"browser_download_url", officialBase + "xsync-windows-x64-portable.zip"}
        };
        QJsonObject metadata{{"tag_name", "v1.10.0"}, {"draft", false}, {"prerelease", false},
                             {"assets", QJsonArray{installer, portable}}};
        auto release = parseStableRelease(metadata);
        QVERIFY(release);
        QVERIFY(QVersionNumber::compare(release->version, QVersionNumber(1, 9, 9)) > 0);
        QCOMPARE(release->installer.sha256, QByteArray(32, char(0xaa)));
        QCOMPARE(release->installer.size, qint64(12345));
        QVERIFY(release->portable.url.isValid());

        installer["digest"] = "sha256:not-a-hash";
        metadata["assets"] = QJsonArray{installer, portable};
        release = parseStableRelease(metadata);
        QVERIFY(release && release->installer.sha256.isEmpty());

        installer["browser_download_url"] = "https://github.com/another/xsync/releases/download/v1.10.0/xsync-windows-x64-setup.exe";
        metadata["assets"] = QJsonArray{installer, portable};
        release = parseStableRelease(metadata);
        QVERIFY(release && release->installer.url.isEmpty());
        metadata["prerelease"] = true;
        QVERIFY(!parseStableRelease(metadata));
        metadata["prerelease"] = false;
        metadata["draft"] = true;
        QVERIFY(!parseStableRelease(metadata));
    }

    void testShellQuotePosix() {
        QCOMPARE(ShellUtils::shellQuotePosix(QStringLiteral("/tmp/hello world.txt")),
                 QStringLiteral("'/tmp/hello world.txt'"));
        QCOMPARE(ShellUtils::shellQuotePosix(QStringLiteral("a'b;rm -rf /")),
                 QStringLiteral("'a'\\''b;rm -rf /'"));
        QCOMPARE(ShellUtils::shellQuotePosix(QStringLiteral("$(whoami)`id`")),
                 QStringLiteral("'$(whoami)`id`'"));
    }

    void testWindowsRsyncPathConversion() {
        QCOMPARE(ShellUtils::toRsyncLocalPath(QStringLiteral("C:\\Users\\Alice\\My Data\\a.bin"),
                                              RsyncFlavor::Cygwin),
                 QStringLiteral("/cygdrive/c/Users/Alice/My Data/a.bin"));
        QCOMPARE(ShellUtils::toRsyncLocalPath(QStringLiteral("D:/Projects/xsync"),
                                              RsyncFlavor::Msys2),
                 QStringLiteral("/d/Projects/xsync"));
        QCOMPARE(ShellUtils::toRsyncLocalPath(QStringLiteral("E:\\Datasets\\img"),
                                              RsyncFlavor::Wsl),
                 QStringLiteral("/mnt/e/Datasets/img"));
        QCOMPARE(ShellUtils::toRsyncLocalPath(QStringLiteral("/home/user/file"),
                                              RsyncFlavor::NativePosix),
                 QStringLiteral("/home/user/file"));
    }

    void testParseRsyncProgress2() {
        const QString chunk = QStringLiteral(
            "   1,048,576  10%   12.50MB/s    0:00:08\r"
            "  52,428,800  50%   64.00MB/s    0:00:04 (xfr#1, to-chk=0/1)");
        auto parsed = ShellUtils::parseRsyncProgress2(chunk);
        QVERIFY(parsed.has_value());
        QCOMPARE(parsed->bytesTransferred, uint64_t(52428800));
        QCOMPARE(parsed->percent, 50);
        QVERIFY(std::abs(parsed->speedBytesPerSec - 64.0 * 1024.0 * 1024.0) < 1024.0);
        QCOMPARE(parsed->etaText, QStringLiteral("0:00:04"));
    }

    void testSshConfigParser() {
        const QString cfg = QStringLiteral(R"(
# Global wildcard should be skipped
Host *
    ServerAliveInterval 60

Host gpu-train
    HostName 10.0.1.50
    Port 2222
    User mlops
    IdentityFile ~/.ssh/id_ed25519
    ProxyJump bastion@jump.corp.local:2200
    ForwardAgent yes
)");
        auto list = ShellUtils::parseSshConfig(cfg);
        QCOMPARE(list.size(), size_t(1));
        QCOMPARE(list[0].name, QStringLiteral("gpu-train"));
        QCOMPARE(list[0].host, QStringLiteral("10.0.1.50"));
        QCOMPARE(list[0].port, uint16_t(2222));
        QCOMPARE(list[0].username, QStringLiteral("mlops"));
        QCOMPARE(list[0].authType, AuthType::PrivateKey);
        QVERIFY(list[0].useJumpHost);
        QCOMPARE(list[0].jumpHost, QStringLiteral("jump.corp.local"));
        QCOMPARE(list[0].jumpPort, uint16_t(2200));
        QCOMPARE(list[0].jumpUsername, QStringLiteral("bastion"));
        QVERIFY(list[0].forwardAgent);
    }

    void testSecretStoreRoundTrip() {
        const QString secret = QStringLiteral("P@ssw0rd!中文#2026");
        const QString enc = SecretStore::protect(secret);
        QVERIFY(!enc.isEmpty());
        QVERIFY(!enc.contains(secret));
        QCOMPARE(SecretStore::unprotect(enc), secret);
        QCOMPARE(SecretStore::unprotect(QStringLiteral("corrupted-value")), QString());
    }

    void testSessionStorePersistence() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString storePath = dir.filePath(QStringLiteral("sessions.json"));

        SessionProfile p = SessionProfile::createNew();
        p.name = QStringLiteral("Prod-01");
        p.group = QStringLiteral("Production");
        p.host = QStringLiteral("10.20.30.40");
        p.port = 2202;
        p.username = QStringLiteral("deploy");
        p.authType = AuthType::Password;
        p.password = QStringLiteral("super-secret");
        p.protocolPreference = ProtocolPreference::Auto;

        {
            SessionStore s1(storePath);
            s1.upsertSession(p);
        }

        // Verify password is NOT stored in plaintext on disk
        QFile raw(storePath);
        QVERIFY(raw.open(QIODevice::ReadOnly));
        const QByteArray rawData = raw.readAll();
        QVERIFY(!rawData.contains("super-secret"));

        SessionStore s2(storePath);
        QVERIFY(s2.load());
        QCOMPARE(s2.sessions().size(), size_t(1));
        QCOMPARE(s2.sessions()[0].password, QStringLiteral("super-secret"));
        QCOMPARE(s2.sessions()[0].port, uint16_t(2202));
    }

    void testProtocolNegotiationMatrix() {
        SessionProfile rA = SessionProfile::createNew();
        rA.host = QStringLiteral("a.example.com");
        rA.username = QStringLiteral("u");
        SessionProfile rB = SessionProfile::createNew();
        rB.host = QStringLiteral("b.example.com");
        rB.username = QStringLiteral("u");

        EndpointSpec local = EndpointSpec::local();
        EndpointSpec epA = EndpointSpec::remote(rA);
        EndpointSpec epB = EndpointSpec::remote(rB);

        EndpointCapabilities fullCaps;
        fullCaps.probed = true;
        fullCaps.hasRsync = true;
        fullCaps.hasSftp = true;
        fullCaps.hasScp = true;
        fullCaps.hasSsh = true;

        EndpointCapabilities noRsyncCaps = fullCaps;
        noRsyncCaps.hasRsync = false;

        EndpointCapabilities scpOnlyCaps;
        scpOnlyCaps.probed = true;
        scpOnlyCaps.hasScp = true;

        // 1. Local <-> Remote: both have rsync => rsync primary, SFTP & SCP fallbacks
        {
            auto plan = ProtocolNegotiator::negotiate(
                local, epA, fullCaps, fullCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::DirectThenRelay);
            QCOMPARE(plan.primary, TransferProtocol::Rsync);
            QVERIFY(plan.fallbacks.size() == 2);
            QCOMPARE(plan.fallbacks[0], TransferProtocol::Sftp);
            QCOMPARE(plan.fallbacks[1], TransferProtocol::Scp);
        }

        // 2. Local <-> Remote: local has no rsync => degrades to SFTP
        {
            auto plan = ProtocolNegotiator::negotiate(
                local, epA, noRsyncCaps, fullCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::DirectThenRelay);
            QCOMPARE(plan.primary, TransferProtocol::Sftp);
            QCOMPARE(plan.fallbacks[0], TransferProtocol::Scp);
        }

        // 3. Local <-> Remote: remote has neither rsync nor SFTP => degrades to SCP
        {
            auto plan = ProtocolNegotiator::negotiate(
                local, epA, fullCaps, scpOnlyCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::DirectThenRelay);
            QCOMPARE(plan.primary, TransferProtocol::Scp);
        }

        // Auto reuses SFTP for small known sizes without changing explicit rsync.
        {
            constexpr uint64_t imageBytes = 10 * 1024 * 1024;
            constexpr uint64_t largeBytes = 32 * 1024 * 1024;
            auto small = ProtocolNegotiator::negotiate(
                local, epA, fullCaps, fullCaps, ProtocolPreference::Auto,
                RemoteToRemotePolicy::DirectThenRelay, imageBytes);
            QCOMPARE(small.primary, TransferProtocol::Sftp);
            QCOMPARE(small.fallbacks.front(), TransferProtocol::Rsync);
            auto large = ProtocolNegotiator::negotiate(
                epA, local, fullCaps, fullCaps, ProtocolPreference::Auto,
                RemoteToRemotePolicy::DirectThenRelay, largeBytes);
            QCOMPARE(large.primary, TransferProtocol::Rsync);
            auto explicitRsync = ProtocolNegotiator::negotiate(
                local, epA, fullCaps, fullCaps, ProtocolPreference::Rsync,
                RemoteToRemotePolicy::DirectThenRelay, imageBytes);
            QCOMPARE(explicitRsync.primary, TransferProtocol::Rsync);
        }

        // 4. Remote <-> Remote (DirectThenRelay): both have rsync => Direct rsync -> Direct SCP -> Relay SFTP -> Relay SCP
        {
            auto plan = ProtocolNegotiator::negotiate(
                epA, epB, fullCaps, fullCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::DirectThenRelay);
            QCOMPARE(plan.primary, TransferProtocol::RemoteDirectRsync);
            QVERIFY(plan.fallbacks.size() >= 2);
            QCOMPARE(plan.fallbacks[0], TransferProtocol::RemoteDirectScp);
            QCOMPARE(plan.fallbacks[1], TransferProtocol::RemoteRelaySftp);
        }

        // 5. Remote <-> Remote (DirectThenRelay): one remote lacks rsync => Direct SCP -> Relay SFTP
        {
            auto plan = ProtocolNegotiator::negotiate(
                epA, epB, fullCaps, noRsyncCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::DirectThenRelay);
            QCOMPARE(plan.primary, TransferProtocol::RemoteDirectScp);
            QCOMPARE(plan.fallbacks[0], TransferProtocol::RemoteRelaySftp);
        }

        // 6. Remote <-> Remote (RelayOnly): skips direct completely -> Relay SFTP
        {
            auto plan = ProtocolNegotiator::negotiate(
                epA, epB, fullCaps, fullCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::RelayOnly);
            QCOMPARE(plan.primary, TransferProtocol::RemoteRelaySftp);
        }

        // 7. Remote <-> Remote (DirectOnly): never includes relay fallbacks
        {
            auto plan = ProtocolNegotiator::negotiate(
                epA, epB, fullCaps, fullCaps,
                ProtocolPreference::Auto, RemoteToRemotePolicy::DirectOnly);
            QCOMPARE(plan.primary, TransferProtocol::RemoteDirectRsync);
            for (auto fb : plan.fallbacks) {
                QVERIFY(fb != TransferProtocol::RemoteRelaySftp);
                QVERIFY(fb != TransferProtocol::RemoteRelayScp);
            }
        }
    }

    void testFileListModelSortingAndFiltering() {
        FileListModel model;
        FileSortFilterProxyModel proxy;
        proxy.setSourceModel(&model);

        std::vector<FileEntry> entries;
        entries.push_back({QStringLiteral("zeta.txt"), QStringLiteral("/zeta.txt"), 100, 1000, 0644, false, false, false, {}, {}, {}});
        entries.push_back({QStringLiteral("alpha_dir"), QStringLiteral("/alpha_dir"), 0, 1000, 0755, true, false, false, {}, {}, {}});
        entries.push_back({QStringLiteral(".hidden"), QStringLiteral("/.hidden"), 50, 1000, 0644, false, false, false, {}, {}, {}});
        entries.push_back({QStringLiteral("beta.log"), QStringLiteral("/beta.log"), 500, 1000, 0644, false, false, false, {}, {}, {}});

        model.setEntries(entries, true, QStringLiteral("/"));
        proxy.sort(FileListModel::ColName, Qt::AscendingOrder);

        QCOMPARE(proxy.rowCount(), 5);
        // ".." always pinned first, then directories, then files
        QCOMPARE(proxy.data(proxy.index(0, 0)).toString(), QStringLiteral(".."));
        QCOMPARE(proxy.data(proxy.index(1, 0)).toString(), QStringLiteral("alpha_dir"));

        // Descending sort MUST still keep ".." at row 0 and dirs above files
        proxy.sort(FileListModel::ColName, Qt::DescendingOrder);
        QCOMPARE(proxy.data(proxy.index(0, 0)).toString(), QStringLiteral(".."));
        QCOMPARE(proxy.data(proxy.index(1, 0)).toString(), QStringLiteral("alpha_dir"));

        // Hide dotfiles
        proxy.setShowHidden(false);
        QCOMPARE(proxy.rowCount(), 4);

        // Name filter keeps ".." + matching entry
        proxy.setNameFilter(QStringLiteral("beta"));
        QCOMPARE(proxy.rowCount(), 2);
        QCOMPARE(proxy.data(proxy.index(1, 0)).toString(), QStringLiteral("beta.log"));
    }

    void testMimePayloadRoundTrip() {
        SessionProfile sp = SessionProfile::createNew();
        sp.name = QStringLiteral("NodeA");
        sp.host = QStringLiteral("10.0.0.5");
        sp.port = 2222;
        sp.username = QStringLiteral("ubuntu");
        sp.password = QStringLiteral("pass123");

        XsyncMimePayload orig;
        orig.sourceEndpoint = EndpointSpec::remote(sp);
        orig.sourceDir = QStringLiteral("/data/models");
        orig.isCut = true;
        orig.entries.push_back({QStringLiteral("weights.pt"), QStringLiteral("/data/models/weights.pt"),
                                1048576, 0, 0644, false, false, false, {}, {}, {}});

        const QByteArray encoded = FileTableView::encodePayload(orig);
        QVERIFY(!encoded.contains("pass123"));  // Password encrypted inside MIME too!

        auto decoded = FileTableView::decodePayload(encoded);
        QVERIFY(decoded.has_value());
        QCOMPARE(decoded->sourceEndpoint.session.host, QStringLiteral("10.0.0.5"));
        QCOMPARE(decoded->sourceEndpoint.session.password, QStringLiteral("pass123"));
        QCOMPARE(decoded->isCut, true);
        QCOMPARE(decoded->entries.size(), size_t(1));
        QCOMPARE(decoded->entries[0].fullPath, QStringLiteral("/data/models/weights.pt"));
    }

    void testSessionEditBrowseAlwaysEnabled() {
        // Default new profile has AuthType::Password — Browse... button MUST still be enabled
        SessionProfile p = SessionProfile::createNew();
        QCOMPARE(p.authType, AuthType::Password);

        SessionEditDialog dlg(p, {QStringLiteral("Default")});
        auto* browseBtn = dlg.findChild<QPushButton*>(QStringLiteral("keyBrowseBtn"));
        QVERIFY(browseBtn != nullptr);
        QVERIFY(browseBtn->isEnabled());
    }

    void testPerHostPathBookmarksPersistence() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString storePath = dir.filePath(QStringLiteral("sessions.json"));

        SessionProfile hostA = SessionProfile::createNew();
        hostA.name = QStringLiteral("GPU-A");
        hostA.host = QStringLiteral("10.0.0.10");
        hostA.username = QStringLiteral("ubuntu");

        SessionProfile hostB = SessionProfile::createNew();
        hostB.name = QStringLiteral("GPU-B");
        hostB.host = QStringLiteral("10.0.0.20");
        hostB.username = QStringLiteral("ubuntu");

        SessionProfile quickC = SessionProfile::createNew();
        quickC.host = QStringLiteral("10.0.0.30");
        quickC.username = QStringLiteral("root");

        EndpointSpec epA = EndpointSpec::remote(hostA);
        EndpointSpec epB = EndpointSpec::remote(hostB);
        EndpointSpec epQuickC = EndpointSpec::remote(quickC);
        EndpointSpec epLocal = EndpointSpec::local();

        {
            SessionStore s1(storePath);
            s1.upsertSession(hostA);
            s1.upsertSession(hostB);

            s1.addBookmark(epA, {QStringLiteral("Checkpoints"), QStringLiteral("/data/ckpts")});
            s1.addBookmark(epA, {QStringLiteral("Logs"), QStringLiteral("/var/log/train")});
            s1.addBookmark(epB, {QStringLiteral("Datasets"), QStringLiteral("/mnt/datasets")});
            s1.addBookmark(epQuickC, {QStringLiteral("Tmp"), QStringLiteral("/tmp")});
            s1.addBookmark(epLocal, {QStringLiteral("Home"), QDir::homePath()});

            QVERIFY(s1.hasBookmark(epA, QStringLiteral("/data/ckpts")));
            QVERIFY(!s1.hasBookmark(epB, QStringLiteral("/data/ckpts")));
            QCOMPARE(s1.bookmarksFor(epA).size(), size_t(2));
            QCOMPARE(s1.bookmarksFor(epB).size(), size_t(1));
        }

        // Reload from disk and verify per-host persistence & isolation
        SessionStore s2(storePath);
        QVERIFY(s2.load());
        QCOMPARE(s2.bookmarksFor(epA).size(), size_t(2));
        QCOMPARE(s2.bookmarksFor(epA)[0].name, QStringLiteral("Checkpoints"));
        QCOMPARE(s2.bookmarksFor(epA)[0].path, QStringLiteral("/data/ckpts"));
        QCOMPARE(s2.bookmarksFor(epB).size(), size_t(1));
        QCOMPARE(s2.bookmarksFor(epB)[0].path, QStringLiteral("/mnt/datasets"));
        QCOMPARE(s2.bookmarksFor(epQuickC).size(), size_t(1));
        QCOMPARE(s2.bookmarksFor(epLocal).size(), size_t(1));

        // Remove one bookmark on Host A without affecting Host B
        QVERIFY(s2.removeBookmark(epA, QStringLiteral("/data/ckpts")));
        QCOMPARE(s2.bookmarksFor(epA).size(), size_t(1));
        QCOMPARE(s2.bookmarksFor(epB).size(), size_t(1));
    }

    void testPathBreadcrumbParsing() {
        QVERIFY(PathBreadcrumbBar::parseSegments(QString()).empty());
        QVERIFY(PathBreadcrumbBar::parseSegments(QStringLiteral("   ")).empty());

        // POSIX root & repeated slashes
        {
            const auto segs = PathBreadcrumbBar::parseSegments(QStringLiteral("/"));
            QCOMPARE(segs.size(), size_t(1));
            QCOMPARE(segs[0].label, QStringLiteral("/"));
            QCOMPARE(segs[0].fullPath, QStringLiteral("/"));
        }
        {
            const auto segs = PathBreadcrumbBar::parseSegments(QStringLiteral("///etc//ssh/"));
            QCOMPARE(segs.size(), size_t(3));
            QCOMPARE(segs[0].label, QStringLiteral("/"));
            QCOMPARE(segs[0].fullPath, QStringLiteral("/"));
            QCOMPARE(segs[1].label, QStringLiteral("etc"));
            QCOMPARE(segs[1].fullPath, QStringLiteral("/etc"));
            QCOMPARE(segs[2].label, QStringLiteral("ssh"));
            QCOMPARE(segs[2].fullPath, QStringLiteral("/etc/ssh"));
        }

        // POSIX nested with spaces, Unicode, and '&'
        {
            const auto segs = PathBreadcrumbBar::parseSegments(QStringLiteral("/data/模型权重/my folder/R&D"));
            QCOMPARE(segs.size(), size_t(5));
            QCOMPARE(segs[0].fullPath, QStringLiteral("/"));
            QCOMPARE(segs[1].label, QStringLiteral("data"));
            QCOMPARE(segs[1].fullPath, QStringLiteral("/data"));
            QCOMPARE(segs[2].label, QStringLiteral("模型权重"));
            QCOMPARE(segs[2].fullPath, QStringLiteral("/data/模型权重"));
            QCOMPARE(segs[3].label, QStringLiteral("my folder"));
            QCOMPARE(segs[3].fullPath, QStringLiteral("/data/模型权重/my folder"));
            QCOMPARE(segs[4].label, QStringLiteral("R&D"));
            QCOMPARE(segs[4].fullPath, QStringLiteral("/data/模型权重/my folder/R&D"));
        }

        // Windows drive root & nested drive path
        {
            const auto segs = PathBreadcrumbBar::parseSegments(QStringLiteral("C:"));
            QCOMPARE(segs.size(), size_t(1));
            QCOMPARE(segs[0].label, QStringLiteral("C:"));
            QCOMPARE(segs[0].fullPath, QStringLiteral("C:/"));
        }
        {
            const auto segs = PathBreadcrumbBar::parseSegments(QStringLiteral("C:\\Users\\Alice\\My Projects\\xsync\\"));
            QCOMPARE(segs.size(), size_t(5));
            QCOMPARE(segs[0].label, QStringLiteral("C:"));
            QCOMPARE(segs[0].fullPath, QStringLiteral("C:/"));
            QCOMPARE(segs[1].label, QStringLiteral("Users"));
            QCOMPARE(segs[1].fullPath, QStringLiteral("C:/Users"));
            QCOMPARE(segs[2].label, QStringLiteral("Alice"));
            QCOMPARE(segs[2].fullPath, QStringLiteral("C:/Users/Alice"));
            QCOMPARE(segs[3].label, QStringLiteral("My Projects"));
            QCOMPARE(segs[3].fullPath, QStringLiteral("C:/Users/Alice/My Projects"));
            QCOMPARE(segs[4].label, QStringLiteral("xsync"));
            QCOMPARE(segs[4].fullPath, QStringLiteral("C:/Users/Alice/My Projects/xsync"));
        }

        // Windows UNC path
        {
            const auto segs = PathBreadcrumbBar::parseSegments(QStringLiteral("\\\\fileserver\\share\\models\\v1"));
            QCOMPARE(segs.size(), size_t(3));
            QCOMPARE(segs[0].label, QStringLiteral("//fileserver/share"));
            QCOMPARE(segs[0].fullPath, QStringLiteral("//fileserver/share"));
            QCOMPARE(segs[1].label, QStringLiteral("models"));
            QCOMPARE(segs[1].fullPath, QStringLiteral("//fileserver/share/models"));
            QCOMPARE(segs[2].label, QStringLiteral("v1"));
            QCOMPARE(segs[2].fullPath, QStringLiteral("//fileserver/share/models/v1"));
        }
    }
};

QTEST_MAIN(TestCore)
#include "test_core.moc"
