/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QDir>
#include <QHash>
#include <QJsonObject>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVector>

// -----------------------------------------------------------------------------
// Shared photo-domain types: what scanning knows about a file (FileInfo), what EXIF
// extraction returns (ExifData), and database projections used to classify files
// during indexing (KnownFile, FolderRow, RunCounts).
//
// ExifData preserves RAW values exactly as ExifTool returns them. Numeric fields use
// QVariant: an empty QVariant becomes database NULL, distinguishing “absent” from “null”.
// -----------------------------------------------------------------------------
namespace morfphoto {

// An `.xmp` sidecar attached to an image. `version` is 0 for the original and N for the
// darktable virtual copy `photo_NN.ext.xmp`.
struct SidecarRef {
    int     version = 0;
    QString path;
    qint64  size  = 0;
    qint64  mtime = 0;
};

// What filesystem traversal knows about a file before reading its EXIF.
struct FileInfo {
    QString path;          // full path
    QString directory;     // parent directory
    QString filename;
    QString extension;     // lowercase, including the dot (e.g. `.arw`)
    QString fileType;      // raw|jpeg|tiff|heic|png|webp|video|other
    qint64  size  = 0;
    qint64  mtime = 0;     // integer epoch time as reported by the filesystem
    bool    isSymLink = false;
    // Populated only when the library (`xmp.enabled`) is enabled.
    QVector<SidecarRef> sidecars;
    QString sidecarFingerprint;
};

// Metadata extracted from a file and mapped to `files` columns. All fields are optional
// (empty QVariant => NULL); a file may have no EXIF data.
struct ExifData {
    QVariant takenAt;              // capture date (ISO, not synthesized)
    QVariant make;                 // manufacturer
    QVariant cameraModel;          // camera body
    QVariant lens;                 // lens
    QVariant focalLength;          // raw focal length (mm)
    QVariant focalLength35mm;      // 35mm equivalent, if available
    QVariant aperture;             // aperture (f-number)
    QVariant shutterSpeed;         // readable shutter speed (`1/250`)
    QVariant shutterSpeedS;        // numeric shutter speed in seconds
    QVariant iso;
    QVariant exposureCompensation;
    QVariant rating;               // rating
    QVariant latitude;
    QVariant longitude;
    QVariant originalWidth;
    QVariant originalHeight;
    QVariant exposureProgram;      // exposure program (e.g. "Aperture-priority AE")
    QVariant meteringMode;         // metering mode (e.g. "Multi-segment")
    QVariant sensorWidth;          // sensor / raw pixel width
    QVariant sensorHeight;         // sensor / raw pixel height
    QJsonObject raw;               // returned tags, for future extensions
    bool ok = false;               // extraction succeeded?
};

// Minimal projection of a known file, used to classify it and find missing files
// without loading all EXIF data.
struct KnownFile {
    int     id    = 0;
    qint64  size  = 0;
    qint64  mtime = 0;
    QString state;                 // present|missing|deleted
};

// A folder selection to watch (projection of the `folders` table).
struct FolderRow {
    int     id = 0;
    QString path;
    QString rootPath;
    bool    recursive = true;
    bool    enabled   = true;
    // Removable media (CD/DVD, archive disc): the folder being absent is NORMAL
    // and must never count as deletion. An indexing pass NEVER marks a
    // file in such a folder as missing (see Indexer::reconcileFolder).
    bool    removable = false;
};

// Target scope for an indexing pass (e.g. an inotify event for a directory or subtree).
// If `path` is empty, target the entire selection identified by `folderId`.
struct IndexScope {
    int     folderId  = 0;
    QString path;
    bool    recursive = false;

    bool operator==(const IndexScope& other) const {
        return folderId == other.folderId && path == other.path && recursive == other.recursive;
    }
};

inline bool isSubpathOf(const QString& candidate, const QString& ancestor) {
    if (ancestor.isEmpty() || candidate == ancestor)
        return false;
    if (ancestor == QLatin1String("/"))
        return candidate.startsWith(QLatin1Char('/'));
    return candidate.startsWith(ancestor + QLatin1Char('/'));
}

// Merge a scope into a list, removing duplicates and scopes already covered by a
// recursive ancestor in the same selection.
inline void mergeScope(QVector<IndexScope>& scopes, IndexScope incoming) {
    if (!incoming.path.isEmpty())
        incoming.path = QDir::cleanPath(incoming.path);
    for (const IndexScope& existing : scopes) {
        if (existing.folderId != incoming.folderId)
            continue;
        if (existing.path.isEmpty())
            return;
        if (!incoming.path.isEmpty()) {
            if (existing.path == incoming.path && (existing.recursive || !incoming.recursive))
                return;
            if (existing.recursive && isSubpathOf(incoming.path, existing.path))
                return;
        }
    }
    for (qsizetype i = scopes.size() - 1; i >= 0; --i) {
        const IndexScope& existing = scopes.at(i);
        if (existing.folderId != incoming.folderId)
            continue;
        const bool covered = incoming.path.isEmpty()
            || existing.path == incoming.path
            || (incoming.recursive && isSubpathOf(existing.path, incoming.path));
        if (covered)
            scopes.removeAt(i);
    }
    scopes.push_back(std::move(incoming));
}

// Reconciliation pass counters, updated during the pass and written to index_runs.
struct RunCounts {
    int seen        = 0;
    int created     = 0;   // “new” (reserved word in C++)
    int updated     = 0;
    int missing     = 0;
    int errors      = 0;
    int unavailable = 0;   // selections skipped because their root was unavailable
};

using KnownFiles = QHash<QString, KnownFile>;   // full path -> known state

// Per-directory photographic context (morfphoto-context/2), projected from a
// `.morfphoto.json` file. `context` (session conditions/intent) and `subject`
// (dominant subject) are INDEPENDENT dimensions. Values use QVariant; an empty QVariant
// becomes database NULL, distinguishing “absent” from “null”. `status` is "ok" or
// "invalid"; `warnings` lists non-blocking notices (future_schema, context_unknown,
// subject_unknown). Out-of-vocabulary values are PRESERVED as-is and reported, never converted.
struct FolderContext {
    QString     directory;              // photo directory (= files.directory)
    int         schema      = 0;
    QVariant    context;                // QString or null
    QVariant    subject;                // QString or null
    QVariant    motif;
    QVariant    description;
    QVariant    created;
    QVariant    updated;
    qint64      sourceMtime = 0;        // mtime of the read .morfphoto.json (idempotence)
    QString     status;                 // "ok" | "invalid"
    QStringList warnings;               // non-blocking notices
    QVariant    error;                  // diagnostic details when status = "invalid"
};

} // namespace morfphoto

Q_DECLARE_METATYPE(morfphoto::IndexScope)
Q_DECLARE_METATYPE(QVector<morfphoto::IndexScope>)
