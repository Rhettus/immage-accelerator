/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QStringList>
#include <QVector>
#include <QSet>
#include <QHash>
#include <QJsonObject>
#include <QMutex>

#include <atomic>
#include <functional>
#include <memory>

#include "morfphoto/PhotoTypes.h"

// -----------------------------------------------------------------------------
// Indexer: runs a reconciliation pass.
//
// A pass reconciles the database with disk for a set of folders: traverse them,
// classify each file (new, unchanged, modified, missing), extract EXIF from new and
// modified files, write results, mark missing files, update index_runs, and log
// errors instead of swallowing them.
//
// Strong rule: only ONE pass at a time. The indexer owns a non-blocking guard and
// observable state (idle/indexing, start time, last error). If a pass is already
// running, run() returns -1; rescans are never queued.
//
// Tolerate remote sources: a network root (SMB/CIFS, NFS, etc.) can disappear
// during a pass. An unavailable root must NEVER be treated as file deletion. The
// indexer probes root availability before and after scanning, with a bounded timeout,
// and marks files missing only after a reliable, complete scan. Otherwise it ends the
// pass as `interrupted` instead of `done`. This applies to any remote mount, not only SMB.
// -----------------------------------------------------------------------------
namespace morfphoto {

class PhotoRepository;
class ExifExtractor;

enum class IndexMode { Incremental, Full };

inline QString indexModeName(IndexMode m) {
    return m == IndexMode::Full ? QStringLiteral("full") : QStringLiteral("incremental");
}

// Pass progress for GET /api/v1/index/status. Indexing begins immediately; there is
// no separate counting traversal (a second walk would double I/O, especially over a
// network mount). filesTotal < 0 means no denominator yet (start of the first pass).
// filesTotalFinal = false means the total can still grow (folders remain or the
// estimate from the previous pass is being used); the percentage adjusts.
struct IndexProgress {
    QString phase;                 // indexing (retained for client compatibility)
    int     foldersDone  = 0;
    int     foldersTotal = 0;
    qint64  filesSeen    = 0;
    qint64  filesTotal   = -1;
    bool    filesTotalFinal = false;
    QString currentFolder;
};

class Indexer {
public:
    // `probeTimeoutMs`: maximum time to wait for a root availability probe before
    // declaring the root unavailable. This bounds stalls on an unresponsive network
    // mount. Default 5 s; <= 0 means wait indefinitely (local paths).
    Indexer(PhotoRepository* repo, ExifExtractor* extractor, QStringList roots,
            int probeTimeoutMs = 5000);

    // Start a pass. Returns the run ID, or -1 if a pass is already running. An empty
    // `folderIds` targets all active folders. `trigger`: watch|api|cli.
    int run(IndexMode mode, const QVector<int>& folderIds, const QString& trigger);

    // Start a pass for normalized, merged scopes. Returns the run ID, or -1 if a pass
    // is already running.
    int runScopes(IndexMode mode, const QVector<IndexScope>& scopes, const QString& trigger);

    // Observable state: { state: idle|indexing, started_at, last_error }.
    QJsonObject state() const;

    // Pass progress callback. Called during `run()`: indexing starts without waiting
    // for a final total. The callback runs IN the pass thread. This also discovers
    // XMP sidecars and combines EXIF + XMP (see LibraryMetadata.h).
    void setLibraryEnabled(bool enabled) { m_library = enabled; }
    void setExifWorkers(int workers) { m_exifWorkers = workers; }

    using ProgressFn = std::function<void(const IndexProgress&)>;
    void setProgressCallback(ProgressFn cb) { m_progress = std::move(cb); }

    void setCancelToken(std::shared_ptr<std::atomic_bool> token) { m_cancel = std::move(token); }
    bool isCancelled() const { return m_cancel && m_cancel->load(std::memory_order_acquire); }

private:
    // Reconcile one selection. `unavailableRoots` caches roots already found unavailable
    // during THIS pass (do not probe again or keep retrying the source). Returns true
    // if this selection's root was unavailable before or during scanning; the pass
    // will then finish as `interrupted`.
    bool reconcileFolder(const FolderRow& folder, IndexMode mode, int runId,
                         RunCounts& counts, QSet<QString>& unavailableRoots);
    bool reconcileScope(const FolderRow& folder, const QString& scopePath, bool scopeRecursive,
                        bool isFullFolder, IndexMode mode, int runId,
                        RunCounts& counts, QSet<QString>& unavailableRoots);
    void initProgress(int foldersTotal, qint64 initialFilesTotal);
    void finishPass(int runId, bool interrupted, const RunCounts& counts);
    void applyLibrary(int fileId, const FileInfo& info, const ExifData* knownExif,
                      int runId, RunCounts& counts);

    // Discover CONTEXT (morfphoto-context/2) for directories scanned in a selection.
    // Called ONLY after a complete scan with the root available (never for an
    // unresponsive source or ejected medium, so context is not removed by mistake).
    // Reads `.morfphoto.json` per directory, idempotent by mtime, and upserts/removes
    // the cached row. Best-effort: missing or invalid JSON never breaks the pass.
    void refreshContexts(const QSet<QString>& directories, int runId, RunCounts& counts);

    // Send current progress to the callback, if set. Per-pass folder context (m_p*) is
    // read and written only in the pass thread, so no lock is needed.
    void reportProgress(qint64 filesSeen) const;

    PhotoRepository* m_repo;
    ExifExtractor*   m_extractor;
    QStringList      m_roots;
    QStringList      m_normalizedRoots;
    int              m_probeTimeoutMs;
    bool             m_library = false;
    int              m_exifWorkers = 1;

    QMutex          m_runMutex;    // enforces “one pass at a time” (tryLock)
    mutable QMutex  m_stateMutex;  // protects observable state
    bool            m_indexing = false;
    QString         m_startedAt;
    QString         m_lastError;

    // Known source mtime per directory, loaded once per pass. Read `.morfphoto.json`
    // again only if it changed (idempotent context discovery).
    QHash<QString, qint64> m_ctxMtimes;

    ProgressFn m_progress;
    QString    m_pPhase;
    int        m_pFoldersTotal = 0;
    int        m_pFoldersDone  = 0;
    qint64     m_pFilesTotal   = -1;
    qint64     m_pFilesDiscovered = 0;
    bool       m_pFilesTotalFinal = false;
    QString    m_pCurrentFolder;
    std::shared_ptr<std::atomic_bool> m_cancel;
};

} // namespace morfphoto
