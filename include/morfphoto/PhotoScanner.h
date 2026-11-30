/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

#include "morfphoto/PhotoTypes.h"

// -----------------------------------------------------------------------------
// Filesystem traversal and scope guard.
//
// The (path, size, mtime) tuple alone determines whether a file needs processing
// (no hashing unless there is a demonstrated need). Scanning NEVER reads EXIF, so
// it stays fast (one stat per file); extraction happens later and only for new or
// modified files.
//
// Remote mounts can disappear during a pass (SMB/CIFS, NFS, etc.). The filesystem
// layer remains GENERIC (no SMB-specific behavior) while exposing bounded probes
// (`probeAccessible`) and interruptible scans with a completion result (`ScanResult`),
// so a silent source cannot block the service indefinitely.
// -----------------------------------------------------------------------------
namespace morfphoto {

// Traversal result. `completed` distinguishes a reliable full scan from an interrupted
// scan (for example, because the source stopped responding). ONLY a complete scan can
// support a missing-file verdict (see Indexer). Never use a partial scan as the
// reference for marking files missing.
struct ScanResult {
    bool              completed = false;
    QVector<FileInfo> files;
};

// Classify a file extension (RAW formats are grouped; other types remain explicit).
// DETERMINISTIC classification (based only on the extension), not analysis.
bool isVideoExtension(const QString& extension);
QString fileTypeFor(const QString& extension);

// Normalize a path to absolute form: canonicalize it if it exists (resolve symlinks and
// `..`); otherwise clean it lexically (resolve `..` in the path string).
QString normalizePath(const QString& path);

// Normalize a list of allowed roots, ignoring empty entries.
QStringList normalizeRoots(const QStringList& roots);

// True if a normalized path is under one of the normalized roots.
bool isPathWithinNormalizedRoots(const QString& normalizedPath,
                                 const QStringList& normalizedRoots);

// True if `candidate` is under one of the allowed roots. Prevents PhotoHub (or a forged
// request) from indexing an arbitrary path. Checks ancestry on normalized paths so
// `..` cannot escape the allowed scope.
bool isWithinRoots(const QString& candidate, const QStringList& roots);

// True if `path` responds as an accessible directory within the timeout. The potentially
// blocking stat runs on a detached thread. If the source stops responding, stop waiting
// after `timeoutMs` instead of hanging for the mount timeout (up to about 180 s on CIFS).
// The thread exits on its own if the call eventually returns; it is never killed.
// `timeoutMs <= 0` waits indefinitely (use only for safe local paths).
bool probeAccessible(const QString& path, int timeoutMs);

// Generate FileInfo entries for image files in a directory (recursive if requested).
// Files whose stat fails are simply ignored.
//
// If supplied, `stillAvailable` is checked periodically during traversal. When it returns
// false, scanning stops and `completed` remains false (the source was lost). Without
// a callback, the scan always completes and `completed` is true. This bounds apparent
// hangs without imposing an arbitrary deadline on a large, valid traversal.
// `library` also discovers `.xmp` sidecars, additional image formats, and videos.
ScanResult scanFolder(const QString& folder, bool recursive,
                      const std::function<bool()>& stillAvailable = {},
                      bool library = false);

// Count image files without loading them into memory (no EXIF or FileInfo). Useful for
// tests and diagnostics; indexing no longer does a separate count pass (an empty walk
// would double I/O). If supplied, `completed` remains false when `stillAvailable`
// interrupts traversal.
qint64 countImageFiles(const QString& folder, bool recursive,
                       const std::function<bool()>& stillAvailable = {},
                       bool* completed = nullptr);

} // namespace morfphoto
