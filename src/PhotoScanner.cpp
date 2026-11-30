/*
 * Immage Accelerator
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/PhotoScanner.h"
#include "morfphoto/LibraryMetadata.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>
#include <QSet>

#include <chrono>
#include <future>
#include <memory>
#include <thread>

namespace morfphoto {

namespace {

// Known RAW extensions mapped to the "raw" type.
const QSet<QString>& rawExtensions() {
    static const QSet<QString> s = {
        ".arw", ".cr2", ".cr3", ".nef", ".nrw", ".raf", ".rw2", ".orf", ".dng",
        ".pef", ".srw", ".x3f", ".raw", ".3fr", ".mos", ".iiq", ".gpr", ".mrw",
        ".dcr", ".kdc", ".erf", ".mef", ".rwl",
    };
    return s;
}

// Explicit non-RAW types.
QString explicitType(const QString& ext) {
    if (ext == ".jpg" || ext == ".jpeg" || ext == ".jpe") return QStringLiteral("jpeg");
    if (ext == ".tif" || ext == ".tiff") return QStringLiteral("tiff");
    if (ext == ".heic" || ext == ".heif") return QStringLiteral("heic");
    if (ext == ".png")  return QStringLiteral("png");
    if (ext == ".webp") return QStringLiteral("webp");
    return {};
}

// File types included in the scan.
bool isImageExtension(const QString& ext) {
    return rawExtensions().contains(ext) || !explicitType(ext).isEmpty();
}

} // namespace

QString normalizePath(const QString& path) {
    if (path.isEmpty())
        return {};
    const QFileInfo fi(path);
    const QString canonical = fi.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(fi.absoluteFilePath()) : canonical;
}

QStringList normalizeRoots(const QStringList& roots) {
    QStringList out;
    out.reserve(roots.size());
    for (const QString& root : roots) {
        const QString base = normalizePath(root);
        if (!base.isEmpty())
            out.push_back(base);
    }
    return out;
}

bool isPathWithinNormalizedRoots(const QString& normalizedPath,
                                 const QStringList& normalizedRoots) {
    if (normalizedPath.isEmpty())
        return false;
    for (const QString& base : normalizedRoots) {
        if (base.isEmpty())
            continue;
        if (base == QLatin1String("/")) {
            if (normalizedPath.startsWith(QLatin1Char('/')))
                return true;
            continue;
        }
        if (normalizedPath == base || normalizedPath.startsWith(base + QLatin1Char('/')))
            return true;
    }
    return false;
}

bool isVideoExtension(const QString& extension) {
    static const QSet<QString> video = {
        ".mov", ".mp4", ".m4v", ".mts", ".m2ts", ".avi", ".webm", ".mkv",
    };
    return video.contains(extension.toLower());
}

QString fileTypeFor(const QString& extension) {
    const QString ext = extension.toLower();
    if (rawExtensions().contains(ext))
        return QStringLiteral("raw");
    const QString t = explicitType(ext);
    if (!t.isEmpty())
        return t;
    if (isVideoExtension(ext))
        return QStringLiteral("video");
    // Only library scans include these formats.
    static const QSet<QString> extendedRaw = {
        ".ari", ".bay", ".crw", ".dcs", ".fff", ".k25", ".mdc", ".ori", ".sr2", ".srf",
    };
    if (extendedRaw.contains(ext))
        return QStringLiteral("raw");
    if (ext == QLatin1String(".hif"))
        return QStringLiteral("heic");
    return QStringLiteral("other");
}

bool isWithinRoots(const QString& candidate, const QStringList& roots) {
    return isPathWithinNormalizedRoots(normalizePath(candidate), normalizeRoots(roots));
}

bool probeAccessible(const QString& path, int timeoutMs) {
    // The detached worker can block in stat until the network mount times out.
    // The shared promise outlives this call, so the worker can complete it
    // after a late response without accessing a destroyed stack frame.
    auto promise = std::make_shared<std::promise<bool>>();
    std::future<bool> fut = promise->get_future();
    std::thread([promise, path]() {
        // A fresh QFileInfo forces a real stat call.
        const QFileInfo fi(path);
        promise->set_value(fi.exists() && fi.isDir());
    }).detach();

    if (timeoutMs <= 0)
        return fut.get();
    if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready)
        return fut.get();
    // Treat the source as unavailable at the deadline. The detached worker
    // can finish independently.
    return false;
}

ScanResult scanFolder(const QString& folder, bool recursive,
                      const std::function<bool()>& stillAvailable, bool library) {
    // Check stillAvailable every N entries to detect a lost source without
    // probing it on every file.
    constexpr int kCheckEvery = 256;

    ScanResult res;
    const QDirIterator::IteratorFlags flags =
        recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags;
    QDirIterator it(folder, QDir::Files | QDir::NoDotAndDotDot, flags);
    QHash<QString, QVector<SidecarRef>> sidecars;
    int since = 0;
    while (it.hasNext()) {
        // Check before accessing the next entry. If the source disappears, return
        // with completed == false so the caller skips marking files missing.
        if (stillAvailable && ++since >= kCheckEvery) {
            since = 0;
            if (!stillAvailable())
                return res;   // completed == false
        }
        it.next();
        const QFileInfo fi = it.fileInfo();
        const QString ext = QStringLiteral(".") + fi.suffix().toLower();
        if (library && ext == QLatin1String(".xmp")) {
            sidecars[fi.absolutePath()].push_back(
                {0, fi.absoluteFilePath(), fi.size(), fi.lastModified().toSecsSinceEpoch()});
            continue;
        }
        if (!isImageExtension(ext) && !(library && (isExtendedImageExtension(ext) || isVideoExtension(ext))))
            continue;
        FileInfo info;
        info.path      = fi.absoluteFilePath();
        info.directory = fi.absolutePath();
        info.filename  = fi.fileName();
        info.extension = ext;
        info.fileType  = fileTypeFor(ext);
        info.size      = fi.size();
        info.mtime     = fi.lastModified().toSecsSinceEpoch();
        info.isSymLink = fi.isSymLink();
        res.files.push_back(info);
    }
    if (library)
        assignSidecars(res.files, sidecars);
    // Reaching the end means the scan completed.
    res.completed = true;
    return res;
}

qint64 countImageFiles(const QString& folder, bool recursive,
                       const std::function<bool()>& stillAvailable, bool* completed) {
    constexpr int kCheckEvery = 256;
    const QDirIterator::IteratorFlags flags =
        recursive ? QDirIterator::Subdirectories : QDirIterator::NoIteratorFlags;
    QDirIterator it(folder, QDir::Files | QDir::NoDotAndDotDot, flags);
    qint64 n = 0;
    int since = 0;
    while (it.hasNext()) {
        if (stillAvailable && ++since >= kCheckEvery) {
            since = 0;
            if (!stillAvailable()) {
                if (completed)
                    *completed = false;
                return n;
            }
        }
        it.next();
        const QFileInfo fi = it.fileInfo();
        const QString ext = QStringLiteral(".") + fi.suffix().toLower();
        if (!isImageExtension(ext))
            continue;
        ++n;
    }
    if (completed)
        *completed = true;
    return n;
}

} // namespace morfphoto
