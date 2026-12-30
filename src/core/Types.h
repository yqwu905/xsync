#pragma once

#include <QDateTime>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QUuid>
#include <cstdint>
#include <vector>

namespace xsync {

// Upper bound for each application-level streaming buffer, including relays.
inline constexpr size_t kTransferBufferSize = 256 * 1024;
inline constexpr int kMaxFinishedTransferHistory = 500;
inline constexpr int kMaxLogLines = 1000;
inline constexpr const char* kXsyncMimeType = "application/x-xsync-entries";

enum class AuthType {
    Password = 0,
    PrivateKey = 1,
    SshAgent = 2
};

enum class ProtocolPreference {
    Auto = 0,  // Prefer reusable SFTP for small local/remote transfers
    Rsync = 1,
    Sftp = 2,
    Scp = 3
};

enum class TransferProtocol {
    LocalCopy = 0,
    Rsync = 1,
    Sftp = 2,
    Scp = 3,
    RemoteDirectRsync = 4,
    RemoteDirectScp = 5,
    RemoteRelaySftp = 6,
    RemoteRelayScp = 7
};

enum class RemoteToRemotePolicy {
    DirectThenRelay = 0,  // Prefer direct RemoteA -> RemoteB; auto-fallback to local stream relay
    RelayOnly = 1,
    DirectOnly = 2
};

enum class RsyncFlavor {
    None = 0,
    NativePosix,  // Linux / macOS / BSD
    Cygwin,       // cwRsync / Cygwin (/cygdrive/c/...)
    Msys2,        // MSYS2 / Git Bash (/c/...)
    Wsl           // Windows Subsystem for Linux (wsl.exe rsync, /mnt/c/...)
};

enum class EndpointType {
    Local = 0,
    Remote = 1
};

struct PathBookmark {
    QString name;
    QString path;

    bool isValid() const { return !path.trimmed().isEmpty(); }
    QString displayName() const {
        return name.trimmed().isEmpty() ? path : name;
    }
};

struct EndpointCapabilities {
    bool probed = false;
    bool hasRsync = false;
    RsyncFlavor rsyncFlavor = RsyncFlavor::None;
    QString rsyncPath;
    QString rsyncVersion;
    bool hasSftp = false;
    bool hasScp = false;
    bool hasSsh = false;
    QString osHint;

    QString summaryBadge() const;
};

struct SessionProfile {
    QString id;
    QString name;
    QString group;
    QString host;
    uint16_t port = 22;
    QString username;
    AuthType authType = AuthType::Password;
    QString password;        // Plaintext in memory only; encrypted by SecretStore on disk
    QString privateKeyPath;
    QString passphrase;      // Plaintext in memory only; encrypted by SecretStore on disk
    QString defaultRemotePath;
    QString defaultLocalPath;
    ProtocolPreference protocolPreference = ProtocolPreference::Auto;
    RemoteToRemotePolicy r2rPolicy = RemoteToRemotePolicy::DirectThenRelay;
    bool forwardAgent = true;
    int keepAliveSec = 30;

    // Saved path bookmarks for this host
    std::vector<PathBookmark> bookmarks;

    // Optional JumpHost / Bastion
    bool useJumpHost = false;
    QString jumpHost;
    uint16_t jumpPort = 22;
    QString jumpUsername;
    AuthType jumpAuthType = AuthType::SshAgent;
    QString jumpPassword;
    QString jumpPrivateKeyPath;
    QString jumpPassphrase;

    bool isValid() const {
        return !host.trimmed().isEmpty() && !username.trimmed().isEmpty() && port > 0;
    }

    QString displayAddress() const {
        if (port == 22) {
            return QStringLiteral("%1@%2").arg(username, host);
        }
        return QStringLiteral("%1@%2:%3").arg(username, host).arg(port);
    }

    QString displayTitle() const {
        return name.trimmed().isEmpty() ? displayAddress() : name;
    }

    static SessionProfile createNew() {
        SessionProfile p;
        p.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        p.group = QStringLiteral("Default");
        return p;
    }
};

struct EndpointSpec {
    EndpointType type = EndpointType::Local;
    SessionProfile session;  // Valid when type == EndpointType::Remote

    bool isLocal() const { return type == EndpointType::Local; }
    bool isRemote() const { return type == EndpointType::Remote; }

    QString label() const;

    // Different profile IDs can point at the same filesystem through the
    // same SSH route. Different accounts may see different SFTP roots.
    bool sharesFileNamespace(const EndpointSpec& other) const {
        if (isLocal() || other.isLocal()) return isLocal() && other.isLocal();
        const auto& peer = other.session;
        return session.isValid() && peer.isValid() &&
               session.host.compare(peer.host, Qt::CaseInsensitive) == 0 &&
               session.port == peer.port && session.username == peer.username &&
               session.useJumpHost == peer.useJumpHost &&
               (!session.useJumpHost || (
                   session.jumpHost.compare(peer.jumpHost, Qt::CaseInsensitive) == 0 &&
                   session.jumpPort == peer.jumpPort && session.jumpUsername == peer.jumpUsername));
    }

    QString cacheKey() const {
        if (isLocal()) return QStringLiteral("local");
        return QStringLiteral("%1@%2:%3").arg(session.username, session.host).arg(session.port);
    }

    static EndpointSpec local() {
        EndpointSpec e;
        e.type = EndpointType::Local;
        return e;
    }

    static EndpointSpec remote(const SessionProfile& s) {
        EndpointSpec e;
        e.type = EndpointType::Remote;
        e.session = s;
        return e;
    }
};

struct FileEntry {
    QString name;
    QString fullPath;
    uint64_t size = 0;
    int64_t modifiedEpoch = 0;
    uint32_t permissions = 0;
    bool isDir = false;
    bool isSymlink = false;
    bool isHidden = false;
    bool isParentLink = false;  // ".."
    QString symlinkTarget;
    QString owner;
    QString group;
};

enum class TransferStatus {
    Queued = 0,
    Negotiating = 1,
    Running = 2,
    Completed = 3,
    Failed = 4,
    Canceled = 5,
    Paused = 6,
    Scanning = 7
};

enum class FolderConflictAction { Ask, Merge, Replace, Skip };

struct TransferTask {
    uint64_t id = 0;
    uint64_t batchId = 0;     // 0 for standalone file; >0 if child of a directory TransferBatch
    EndpointSpec sourceEndpoint;
    EndpointSpec destEndpoint;
    QString sourcePath;       // Full source file or directory path
    QString destDir;          // Target directory on destination endpoint
    QString itemName;         // File or folder base name
    QString relativePath;     // Relative path inside directory batch (e.g. "sub/weights.bin")
    bool isDir = false;
    FolderConflictAction folderConflict = FolderConflictAction::Merge;
    bool deleteSourceAfter = false;  // For Ctrl+X (Cut & Paste)
    uint64_t totalBytes = 0;
    uint64_t transferredBytes = 0;
    double speedBytesPerSec = 0.0;
    int progressPercent = 0;
    ProtocolPreference protocolPreference = ProtocolPreference::Auto;
    RemoteToRemotePolicy r2rPolicy = RemoteToRemotePolicy::DirectThenRelay;
    bool protocolSelected = false;
    TransferProtocol activeProtocol = TransferProtocol::Sftp;
    TransferStatus status = TransferStatus::Queued;
    QString statusMessage;
    QString errorMessage;     // Detailed error for this specific file (when status == Failed)
    QDateTime createdAt;
    QDateTime finishedAt;
    QString targetPaneId;     // Optional pane ID to auto-refresh upon completion
};

// Represents a directory transfer group containing individual child TransferTask files,
// mirroring Xftp's folder transfer tracking (file counts, per-file pause/delete/errors).
struct TransferBatch {
    uint64_t id = 0;
    EndpointSpec sourceEndpoint;
    EndpointSpec destEndpoint;
    QString sourcePath;
    QString destDir;
    QString itemName;
    QString backupPath;
    bool deleteSourceAfter = false;
    bool wholeDirectory = false;
    QString directoryStatus;
    bool isScanning = true;
    bool isCleaningBackup = false;
    int totalFiles = 0;
    int completedFiles = 0;
    int failedFiles = 0;
    int pausedFiles = 0;
    int canceledFiles = 0;
    int activeFiles = 0;
    uint64_t totalBytes = 0;
    uint64_t transferredBytes = 0;
    double speedBytesPerSec = 0.0;
    int progressPercent = 0;
    bool protocolSelected = false;
    TransferProtocol activeProtocol = TransferProtocol::Sftp;
    TransferStatus status = TransferStatus::Scanning;
    QString statusMessage;
    QString errorMessage;
    QDateTime createdAt;
    QDateTime finishedAt;
    QString targetPaneId;
};

// Formatting & path helpers
QString formatBytes(uint64_t bytes);
QString formatSpeed(double bytesPerSec);
QString formatEta(uint64_t remainingBytes, double bytesPerSec);
QString formatPermissions(uint32_t mode, bool isDir, bool isSymlink);
QString protocolToString(TransferProtocol p);
QString protocolPreferenceToString(ProtocolPreference p);
QString r2rPolicyToString(RemoteToRemotePolicy p);
QString authTypeToString(AuthType a);
QString transferStatusToString(TransferStatus s);
QString directionLabel(const EndpointSpec& src, const EndpointSpec& dst, TransferProtocol proto);

QString joinRemotePath(const QString& baseDir, const QString& childName);
QString parentRemotePath(const QString& path);
QString normalizeRemotePath(const QString& path);
QString baseNameAnyPath(const QString& path);

}  // namespace xsync

Q_DECLARE_METATYPE(xsync::PathBookmark)
Q_DECLARE_METATYPE(xsync::FileEntry)
Q_DECLARE_METATYPE(std::vector<xsync::FileEntry>)
Q_DECLARE_METATYPE(xsync::EndpointCapabilities)
Q_DECLARE_METATYPE(xsync::EndpointSpec)
Q_DECLARE_METATYPE(xsync::SessionProfile)
Q_DECLARE_METATYPE(xsync::TransferTask)
Q_DECLARE_METATYPE(xsync::TransferBatch)
Q_DECLARE_METATYPE(xsync::TransferProtocol)
Q_DECLARE_METATYPE(xsync::TransferStatus)
