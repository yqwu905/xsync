#include "core/FileSystemBackend.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QDirIterator>

#ifdef _WIN32
#include <windows.h>
#endif
#include <QFileInfo>
#include <QUrl>
#include <algorithm>
#include <memory>

namespace xsync {

#ifdef _WIN32
namespace {

QString extendedWindowsPath(const QString& path) {
    QString native = QDir::toNativeSeparators(path);
    if (native.startsWith(QLatin1String("\\\\?\\")) || native.startsWith(QLatin1String("\\\\.\\")))
        return native;
    if (native.startsWith(QLatin1String("\\\\")))
        return QStringLiteral("\\\\?\\UNC\\") + native.mid(2);
    if (native.size() >= 3 && native.at(1) == QLatin1Char(':') && native.at(2) == QLatin1Char('\\'))
        native.prepend(QStringLiteral("\\\\?\\"));
    return native;
}

struct CopyProgress {
    const std::function<void(uint64_t, uint64_t)>& callback;
    const std::atomic<bool>* cancel;
};

DWORD CALLBACK reportCopyProgress(LARGE_INTEGER total, LARGE_INTEGER copied,
                                  LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD,
                                  HANDLE, HANDLE, LPVOID context) {
    const auto& progress = *static_cast<const CopyProgress*>(context);
    if (progress.callback) progress.callback(copied.QuadPart, total.QuadPart);
    // PROGRESS_CANCEL asks Windows to remove the partially copied destination.
    return progress.cancel && progress.cancel->load(std::memory_order_relaxed)
               ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

}  // namespace
#endif

QString LocalFileSystem::defaultHomePath() {
    QString home = QDir::homePath();
    return home.isEmpty() ? QDir::rootPath() : QDir::cleanPath(home);
}

QString LocalFileSystem::normalizePath(const QString& path) {
    QString p = path.trimmed();
    if (p.isEmpty()) return defaultHomePath();
#ifdef _WIN32
    if (p == QLatin1String("/") || p == QLatin1String("\\") || p == QLatin1String("Computer")) {
        return QStringLiteral("/");  // Virtual drives list root on Windows
    }
    if (p.startsWith(QLatin1String("smb://"), Qt::CaseInsensitive)) {
        const QUrl url(p);
        if (!url.host().isEmpty())
            p = QStringLiteral("//") + url.host() + url.path();
    }
    p.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (p.size() == 2 && p[1] == QLatin1Char(':')) {
        p.append(QLatin1Char('/'));
    }
    return QDir::cleanPath(p);
#else
    return QDir::cleanPath(p);
#endif
}

QString LocalFileSystem::parentPath(const QString& path) {
    QString norm = normalizePath(path);
#ifdef _WIN32
    if (norm == QLatin1String("/")) return norm;
    // Going up from a drive root like "C:/" goes to virtual drives list "/"
    if (norm.size() <= 3 && norm.size() >= 2 && norm[1] == QLatin1Char(':')) {
        return QStringLiteral("/");
    }
#endif
    // Derive the parent lexically. cdUp() would probe the filesystem on the GUI thread.
    const int slash = norm.lastIndexOf(QLatin1Char('/'));
#ifdef _WIN32
    if (norm.startsWith(QLatin1String("//")) && norm.count(QLatin1Char('/')) <= 3)
        return norm;  // A UNC share root has no browsable parent.
    if (slash == 2 && norm.at(1) == QLatin1Char(':')) return norm.left(3);
#endif
    if (slash < 0) return QLatin1String(".");
    return slash == 0 ? QLatin1String("/") : norm.left(slash);
}

QString LocalFileSystem::joinPath(const QString& dir, const QString& name) {
    QString base = normalizePath(dir);
    if (base.endsWith(QLatin1Char('/'))) {
        return base + name;
    }
    return base + QLatin1Char('/') + name;
}

bool LocalFileSystem::listDirectory(const QString& dirPath,
                                    std::vector<FileEntry>& outEntries,
                                    QString& errorOut,
                                    const std::atomic<bool>* cancelFlag) {
    outEntries.clear();
    errorOut.clear();
    const QString norm = normalizePath(dirPath);

#ifdef _WIN32
    // Virtual drive root listing on Windows (like Xftp / This PC)
    if (norm == QLatin1String("/")) {
        const QFileInfoList drives = QDir::drives();
        outEntries.reserve(static_cast<size_t>(drives.size()));
        for (const QFileInfo& d : drives) {
            FileEntry e;
            e.name = d.absoluteFilePath();
            e.fullPath = d.absoluteFilePath();
            e.isDir = true;
            e.permissions = 0755;
            outEntries.push_back(std::move(e));
        }
        return true;
    }

    // FindFirstFileEx returns metadata with the names and asks SMB for a larger batch.
    // The extended path form also supports UNC paths and files beyond MAX_PATH.
    const QString native = extendedWindowsPath(norm);
    const QString prefix = native.endsWith(QLatin1Char('\\')) ? native : native + QLatin1Char('\\');
    const QString pattern = prefix + QLatin1Char('*');
    WIN32_FIND_DATAW data{};
    const auto* search = reinterpret_cast<LPCWSTR>(pattern.utf16());
    HANDLE handle = FindFirstFileExW(search, FindExInfoBasic, &data, FindExSearchNameMatch,
                                     nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER) {
        handle = FindFirstFileExW(search, FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    }
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
            const DWORD attributes = GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY))
                return true;
        }
        errorOut = QStringLiteral("Cannot list directory %1 (Windows error %2)").arg(norm).arg(error);
        return false;
    }
    const auto closeFind = [](void* value) { FindClose(value); };
    const std::unique_ptr<void, decltype(closeFind)> guard(handle, closeFind);
    const QString pathPrefix = norm.endsWith(QLatin1Char('/')) ? norm : norm + QLatin1Char('/');
    do {
        if (cancelFlag && cancelFlag->load()) return false;
        FileEntry e;
        e.name = QString::fromWCharArray(data.cFileName);
        if (e.name == QLatin1String(".") || e.name == QLatin1String("..")) continue;
        e.fullPath = pathPrefix + e.name;
        e.isDir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.isSymlink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                      (data.dwReserved0 == IO_REPARSE_TAG_SYMLINK || data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
        e.isHidden = (data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        if (!e.isDir) e.size = (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        const uint64_t ticks = (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) |
                               data.ftLastWriteTime.dwLowDateTime;
        if (ticks != 0) e.modifiedEpoch = int64_t(ticks / 10000000) - 11644473600LL;
        // Win32 enumeration exposes DOS attributes, not POSIX mode bits or effective ACLs.
        e.permissions = (e.isDir ? 0555 : 0444) |
                        ((data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0 : 0222);
        outEntries.push_back(std::move(e));
    } while (FindNextFileW(handle, &data));
    const DWORD error = GetLastError();
    if (error == ERROR_NO_MORE_FILES) return true;
    errorOut = QStringLiteral("Cannot finish listing %1 (Windows error %2)").arg(norm).arg(error);
    return false;
#else
    if (!QDir(norm).exists()) {
        errorOut = QStringLiteral("Directory does not exist: %1").arg(norm);
        return false;
    }

    QDirIterator entries(norm, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    while (entries.hasNext()) {
        if (cancelFlag && cancelFlag->load()) return false;
        const QFileInfo fi = entries.nextFileInfo();
        FileEntry e;
        e.name = fi.fileName();
        e.fullPath = fi.filePath();
        e.isDir = fi.isDir();
        e.isSymlink = fi.isSymLink();
        if (e.isSymlink) e.symlinkTarget = fi.symLinkTarget();
        e.size = e.isDir ? 0 : static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
        e.modifiedEpoch = fi.lastModified().toSecsSinceEpoch();

        uint32_t perms = 0;
        const QFile::Permissions qp = fi.permissions();
        if (qp & QFile::ReadOwner) perms |= 0400;
        if (qp & QFile::WriteOwner) perms |= 0200;
        if (qp & QFile::ExeOwner) perms |= 0100;
        if (qp & QFile::ReadGroup) perms |= 0040;
        if (qp & QFile::WriteGroup) perms |= 0020;
        if (qp & QFile::ExeGroup) perms |= 0010;
        if (qp & QFile::ReadOther) perms |= 0004;
        if (qp & QFile::WriteOther) perms |= 0002;
        if (qp & QFile::ExeOther) perms |= 0001;
        e.permissions = perms;

        outEntries.push_back(std::move(e));
    }
    return true;
#endif
}

bool LocalFileSystem::mkdir(const QString& dirPath, QString& errorOut) {
    QDir d;
    if (d.mkpath(dirPath)) return true;
#ifdef _WIN32
    // Qt 6.8 can fail recursive creation when another scan creates a common
    // parent between CreateDirectoryW calls. Retry the leaf with that parent.
    if (QFileInfo(dirPath).dir().exists() && d.mkpath(dirPath)) return true;
#endif
    errorOut = QStringLiteral("Failed to create directory: %1").arg(dirPath);
    return false;
}

bool LocalFileSystem::renamePath(const QString& oldPath, const QString& newPath, QString& errorOut) {
    QDir d;
    if (!d.rename(oldPath, newPath)) {
        errorOut = QStringLiteral("Failed to rename '%1' to '%2'").arg(oldPath, newPath);
        return false;
    }
    return true;
}

bool LocalFileSystem::removePath(const QString& path, QString& errorOut) {
    QFileInfo fi(path);
    if (!fi.exists() && !fi.isSymLink()) return true;
    if (fi.isDir() && !fi.isSymLink()) {
        QDir d(path);
        if (!d.removeRecursively()) {
            errorOut = QStringLiteral("Failed to remove directory: %1").arg(path);
            return false;
        }
        return true;
    }
    if (!QFile::remove(path)) {
        errorOut = QStringLiteral("Failed to remove file: %1").arg(path);
        return false;
    }
    return true;
}

bool LocalFileSystem::copyFileStreaming(const QString& srcFile,
                                        const QString& dstFile,
                                        const std::function<void(uint64_t, uint64_t)>& progressCb,
                                        const std::atomic<bool>* cancelFlag,
                                        QString& errorOut) {
    QFile in(srcFile);
    if (!in.open(QIODevice::ReadOnly)) {
        errorOut = QStringLiteral("Cannot open source '%1': %2").arg(srcFile, in.errorString());
        return false;
    }
    const uint64_t total = static_cast<uint64_t>(std::max<qint64>(0, in.size()));

    QFileInfo dfi(dstFile);
    QDir().mkpath(dfi.absolutePath());
    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
        errorOut = QStringLiteral("Canceled");
        return false;
    }

#ifdef _WIN32
    // Let Windows offload large copies to the filesystem or SMB server where supported.
    // Keep the streaming overwrite path for existing files. A target created after
    // the existence check must not be overwritten by the native operation.
    if (total > kTransferBufferSize && !dfi.exists()) {
        const QString src = extendedWindowsPath(QFileInfo(in).absoluteFilePath());
        const QString dst = extendedWindowsPath(dfi.absoluteFilePath());
        in.close();
        CopyProgress progress{progressCb, cancelFlag};
        if (!CopyFileExW(reinterpret_cast<LPCWSTR>(src.utf16()), reinterpret_cast<LPCWSTR>(dst.utf16()),
                         reportCopyProgress, &progress, nullptr, COPY_FILE_FAIL_IF_EXISTS)) {
            const DWORD error = GetLastError();
            errorOut = error == ERROR_REQUEST_ABORTED
                           ? QStringLiteral("Canceled")
                           : QStringLiteral("Cannot copy '%1' to '%2' (Windows error %3)")
                                 .arg(srcFile, dstFile).arg(error);
            return false;
        }
        if (progressCb) progressCb(total, total);
        return true;
    }
#endif

    QFile out(dstFile);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        errorOut = QStringLiteral("Cannot open destination '%1': %2").arg(dstFile, out.errorString());
        return false;
    }

    // A reported size of zero can also mean a stream of unknown length.
    const auto capacity = total ? std::min<uint64_t>(total, kTransferBufferSize) : 4096;
    QByteArray buffer(static_cast<qsizetype>(capacity), Qt::Uninitialized);
    uint64_t copied = 0;
    while (true) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            out.close();
            QFile::remove(dstFile);
            errorOut = QStringLiteral("Canceled");
            return false;
        }
        const qint64 n = in.read(buffer.data(), static_cast<qint64>(buffer.size()));
        if (n < 0) {
            errorOut = QStringLiteral("Read failed: %1").arg(in.errorString());
            return false;
        }
        if (n == 0) break;
        if (out.write(buffer.data(), n) != n) {
            errorOut = QStringLiteral("Write failed: %1").arg(out.errorString());
            return false;
        }
        copied += static_cast<uint64_t>(n);
        if (progressCb) progressCb(copied, total);
    }
    if (!out.flush()) {
        errorOut = QStringLiteral("Write failed: %1").arg(out.errorString());
        return false;
    }
    out.setPermissions(in.permissions());
    if (progressCb) progressCb(total, total);
    return true;
}

}  // namespace xsync
