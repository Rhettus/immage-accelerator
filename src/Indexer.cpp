/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/Indexer.h"
#include "morfphoto/PhotoRepository.h"
#include "morfphoto/ExifExtractor.h"
#include "morfphoto/PhotoScanner.h"
#include "morfphoto/ContextFile.h"
#include "morfphoto/LibraryMetadata.h"

#include <QDateTime>
#include <QSet>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QFile>
#include <QMutexLocker>

#include <chrono>
#include <utility>

namespace morfphoto {

namespace {
// Readable UTC timestamp for indexing records.
QString nowIso() {
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
}

// Guard: an oversized .xmp file is not treated as a sidecar.
constexpr qint64 kMaxSidecarBytes = 64 * 1024 * 1024;
} // namespace

Indexer::Indexer(PhotoRepository* repo, ExifExtractor* extractor, QStringList roots,
                 int probeTimeoutMs)
    : m_repo(repo), m_extractor(extractor), m_roots(std::move(roots)),
      m_normalizedRoots(normalizeRoots(m_roots)),
      m_probeTimeoutMs(probeTimeoutMs) {}

int Indexer::run(IndexMode mode, const QVector<int>& folderIds, const QString& trigger) {
    // Non-blocking lock: reject immediately instead of queuing passes.
    if (!m_runMutex.tryLock())
        return -1;

    {
        QMutexLocker lock(&m_stateMutex);
        m_indexing = true;
        m_startedAt = nowIso();
    }

    // Initial denominator: use the last pass if it saw any files. This gives a
    // percentage from the first photo without traversing the tree again. The total
    // adjusts later (it grows or settles when all folders are listed). startRun()
    // must come after this; otherwise latestRun() would return the new, empty pass.
    bool hadPrev = false;
    const QJsonObject prevRun = m_repo->latestRun(&hadPrev);
    const qint64 estimate = (hadPrev)
        ? qint64(prevRun.value(QStringLiteral("files_seen")).toDouble())
        : 0;

    const int runId = m_repo->startRun(indexModeName(mode), trigger, nowIso());
    RunCounts counts;

    // Known context mtimes, loaded once: discovery rereads `.morfphoto.json` only if it
    // changed, and knows which rows to remove.
    m_ctxMtimes = m_repo->knownContextMtimes();

    QVector<FolderRow> folders = m_repo->activeFolders();
    if (!folderIds.isEmpty()) {
        const QSet<int> wanted(folderIds.begin(), folderIds.end());
        QVector<FolderRow> kept;
        for (const FolderRow& f : folders)
            if (wanted.contains(f.id))
                kept.push_back(f);
        folders = kept;
    }

    // Roots found unavailable during THIS pass: once a root fails, skip its other
    // selections without probing again (one timeout per root, not per folder).
    // No counting traversal: EXIF extraction (or touch) starts with the first folder.
    // An empty walk would double disk/SMB I/O just to calculate a percentage.
    initProgress(folders.size(), (estimate > 0) ? estimate : -1);

    QSet<QString> unavailableRoots;

    bool interrupted = false;
    for (const FolderRow& folder : folders) {
        if (isCancelled()) {
            interrupted = true;
            break;
        }
        m_pCurrentFolder = folder.path;
        reportProgress(counts.seen);            // folder started
        if (reconcileFolder(folder, mode, runId, counts, unavailableRoots))
            interrupted = true;
        ++m_pFoldersDone;
        if (m_pFoldersDone >= m_pFoldersTotal) {
            // All folders have been listed or skipped: the total will no longer change.
            m_pFilesTotal = m_pFilesDiscovered;
            m_pFilesTotalFinal = true;
        }
        reportProgress(counts.seen);            // folder completed
    }

    finishPass(runId, interrupted, counts);
    return runId;
}

int Indexer::runScopes(IndexMode mode, const QVector<IndexScope>& scopes, const QString& trigger) {
    if (!m_runMutex.tryLock())
        return -1;

    {
        QMutexLocker lock(&m_stateMutex);
        m_indexing = true;
        m_startedAt = nowIso();
    }

    const int runId = m_repo->startRun(indexModeName(mode), trigger, nowIso());
    RunCounts counts;
    m_ctxMtimes = m_repo->knownContextMtimes();

    QHash<int, FolderRow> activeById;
    for (const FolderRow& f : m_repo->activeFolders())
        activeById.insert(f.id, f);

    QVector<IndexScope> resolved;
    for (IndexScope scope : scopes) {
        const auto it = activeById.constFind(scope.folderId);
        if (it == activeById.constEnd())
            continue;
        const FolderRow& folder = it.value();
        const QString cleanFolderPath = QDir::cleanPath(folder.path);
        if (scope.path.isEmpty()) {
            scope.path = cleanFolderPath;
            scope.recursive = folder.recursive;
        } else {
            scope.path = QDir::cleanPath(scope.path);
            if (!folder.recursive) {
                if (scope.path != cleanFolderPath)
                    continue;
                scope.recursive = false;
            } else if (scope.path != cleanFolderPath && !isSubpathOf(scope.path, cleanFolderPath)) {
                continue;
            }
        }
        mergeScope(resolved, std::move(scope));
    }

    initProgress(resolved.size(), -1);

    QSet<QString> unavailableRoots;

    bool interrupted = false;
    for (const IndexScope& scope : resolved) {
        if (isCancelled()) {
            interrupted = true;
            break;
        }
        const FolderRow& folder = activeById.value(scope.folderId);
        const QString cleanFolderPath = QDir::cleanPath(folder.path);
        const bool isFullFolder = (scope.path == cleanFolderPath && scope.recursive == folder.recursive);
        m_pCurrentFolder = scope.path;
        reportProgress(counts.seen);
        if (reconcileScope(folder, scope.path, scope.recursive, isFullFolder,
                           mode, runId, counts, unavailableRoots))
            interrupted = true;
        ++m_pFoldersDone;
        if (m_pFoldersDone >= m_pFoldersTotal) {
            m_pFilesTotal = m_pFilesDiscovered;
            m_pFilesTotalFinal = true;
        }
        reportProgress(counts.seen);
    }

    finishPass(runId, interrupted, counts);
    return runId;
}

void Indexer::initProgress(int foldersTotal, qint64 initialFilesTotal) {
    m_pFoldersTotal    = foldersTotal;
    m_pFoldersDone     = 0;
    m_pCurrentFolder.clear();
    m_pFilesDiscovered = 0;
    m_pFilesTotalFinal = false;
    m_pPhase           = QStringLiteral("indexing");
    m_pFilesTotal      = initialFilesTotal;
    reportProgress(0);
    if (m_pFoldersTotal == 0) {
        m_pFilesTotal = 0;
        m_pFilesTotalFinal = true;
        reportProgress(0);
    }
}

void Indexer::finishPass(int runId, bool interrupted, const RunCounts& counts) {
    // A pass that lost at least one source is NOT a normal pass. Report this so /status
    // can distinguish a completed pass from an interrupted one.
    const QString finalState = interrupted ? QStringLiteral("interrupted")
                                           : QStringLiteral("done");
    m_repo->finishRun(runId, finalState, counts, nowIso());

    {
        QMutexLocker lock(&m_stateMutex);
        m_indexing = false;
        m_lastError.clear();
    }
    m_runMutex.unlock();
}

bool Indexer::reconcileFolder(const FolderRow& folder, IndexMode mode, int runId,
                              RunCounts& counts, QSet<QString>& unavailableRoots) {
    return reconcileScope(folder, QDir::cleanPath(folder.path), folder.recursive,
                          /*isFullFolder=*/true, mode, runId, counts, unavailableRoots);
}

bool Indexer::reconcileScope(const FolderRow& folder, const QString& scopePath, bool scopeRecursive,
                             bool isFullFolder, IndexMode mode, int runId,
                             RunCounts& counts, QSet<QString>& unavailableRoots) {
    const QString cleanFolderPath = QDir::cleanPath(folder.path);
    const QString cleanScopePath  = QDir::cleanPath(scopePath);

    // Guard: the selection must remain under its own allowed root.
    if (!isWithinRoots(folder.path, {folder.rootPath})) {
        m_repo->logError(runId, folder.path, QStringLiteral("scan"),
                         QStringLiteral("selection is outside its allowed root and was ignored"),
                         nowIso());
        ++counts.errors;
        return false;
    }
    if (!isFullFolder) {
        const bool lexicalOk = (cleanScopePath == cleanFolderPath)
                            || isSubpathOf(cleanScopePath, cleanFolderPath);
        if (!lexicalOk || (QFileInfo::exists(cleanScopePath)
                           && !isWithinRoots(cleanScopePath, {folder.rootPath}))) {
            m_repo->logError(runId, cleanScopePath, QStringLiteral("scan"),
                             QStringLiteral("scope is outside its allowed root and was ignored"),
                             nowIso());
            ++counts.errors;
            return false;
        }
    }

    // This root was already declared unavailable earlier in the pass: skip it
    // immediately without probing again.
    if (unavailableRoots.contains(folder.rootPath)) {
        ++counts.unavailable;
        return true;
    }

    // Probe BEFORE scanning: a network root that was valid on the previous pass may
    // have disappeared since. If unavailable, change NOTHING (especially do not call
    // markMissing: an absent source does not mean its files were deleted).
    if (!probeAccessible(folder.rootPath, m_probeTimeoutMs)) {
        unavailableRoots.insert(folder.rootPath);
        m_repo->logError(runId, folder.rootPath, QStringLiteral("availability"),
                         QStringLiteral("root unavailable when scan started; selection skipped"),
                         nowIso());
        ++counts.unavailable;
        return true;
    }

    const KnownFiles known = isFullFolder
        ? m_repo->existingFilesInFolder(folder.id)
        : m_repo->existingFilesInScope(folder.id, cleanScopePath, scopeRecursive);
    const QHash<int, QString> fingerprints = m_library
        ? (isFullFolder
               ? m_repo->libraryFingerprints(folder.id)
               : m_repo->libraryFingerprintsInScope(folder.id, cleanScopePath, scopeRecursive))
        : QHash<int, QString>();
    QSet<QString> seen;
    QSet<QString> dirs;   // distinct directories seen, for context discovery

    // Interruptible scan: the closure periodically probes the root. If the source
    // disappears during traversal, scanning stops and reports an incomplete result.
    // If a sub-scope no longer exists while the root is reachable, the subdirectory
    // was deleted or moved outside the scope; this is a complete empty scan.
    ScanResult scan;
    if (!isFullFolder && !QFileInfo(cleanScopePath).exists()) {
        scan.completed = true;
    } else {
        scan = scanFolder(
            cleanScopePath, scopeRecursive,
            [this, &folder, lastProbe = std::chrono::steady_clock::now()]() mutable {
                if (isCancelled())
                    return false;
                const auto now = std::chrono::steady_clock::now();
                if (now - lastProbe < std::chrono::milliseconds(2000))
                    return true;
                lastProbe = now;
                return probeAccessible(folder.rootPath, m_probeTimeoutMs);
            },
            m_library);
    }

    if (isCancelled())
        return true;

    // Defense in depth: filter paths outside global roots once. Cache canonical paths
    // by directory for regular files; check symbolic links individually.
    QVector<const FileInfo*> allowedFiles;
    allowedFiles.reserve(scan.files.size());
    QHash<QString, bool> dirAllowed;
    for (const FileInfo& info : scan.files) {
        bool allowed = false;
        if (info.isSymLink) {
            allowed = isPathWithinNormalizedRoots(normalizePath(info.path), m_normalizedRoots);
        } else {
            auto dirIt = dirAllowed.constFind(info.directory);
            if (dirIt == dirAllowed.constEnd()) {
                allowed = isPathWithinNormalizedRoots(normalizePath(info.directory), m_normalizedRoots);
                dirAllowed.insert(info.directory, allowed);
            } else {
                allowed = dirIt.value();
            }
        }
        if (allowed)
            allowedFiles.push_back(&info);
    }

    // Total “known so far” means files already listed. It grows folder by folder; the
    // percentage is recalculated without a second traversal.
    m_pFilesDiscovered += allowedFiles.size();
    if (m_pFilesTotal < 0 || m_pFilesDiscovered > m_pFilesTotal)
        m_pFilesTotal = m_pFilesDiscovered;
    reportProgress(counts.seen);

    enum class ChunkAction {
        Insert,
        Update,
        SidecarOnly,
        TouchOnly
    };
    struct ChunkItem {
        const FileInfo* info = nullptr;
        ChunkAction     action = ChunkAction::TouchOnly;
        int             knownId = 0;
        QString         knownState;
        bool            needsExif = false;
        ExifData        exif;
        bool            exifOk = false;
        QString         exifError;
    };

    constexpr qsizetype kChunkSize = 64;
    QVector<int> touchedIds;
    for (qsizetype chunkStart = 0; chunkStart < allowedFiles.size(); chunkStart += kChunkSize) {
        if (isCancelled())
            return true;
        const qsizetype chunkEnd = qMin(chunkStart + kChunkSize, allowedFiles.size());
        QVector<ChunkItem> chunk;
        chunk.reserve(chunkEnd - chunkStart);
        QStringList batchPaths;
        bool hasDbWork = false;

        for (qsizetype i = chunkStart; i < chunkEnd; ++i) {
            const FileInfo& info = *allowedFiles.at(i);
            ChunkItem item;
            item.info = &info;

            const auto it = known.constFind(info.path);
            if (it == known.constEnd()) {
                item.action = ChunkAction::Insert;
                item.needsExif = true;
            } else if (mode == IndexMode::Full || it->size != info.size || it->mtime != info.mtime) {
                item.action = ChunkAction::Update;
                item.knownId = it->id;
                item.knownState = it->state;
                item.needsExif = true;
            } else {
                item.knownId = it->id;
                item.knownState = it->state;
                if (m_library) {
                    const auto fp = fingerprints.constFind(it->id);
                    if (fp == fingerprints.constEnd() || fp->isEmpty()) {
                        // Library activation or migration of original metadata.
                        item.action = ChunkAction::Update;
                        item.needsExif = true;
                    } else if (*fp != info.sidecarFingerprint) {
                        // Only the sidecar changed: no need to read the image again.
                        item.action = ChunkAction::SidecarOnly;
                    }
                }
            }

            if (item.action != ChunkAction::TouchOnly)
                hasDbWork = true;
            if (item.needsExif && m_extractor && m_exifWorkers > 1)
                batchPaths.append(info.path);
            chunk.push_back(std::move(item));
        }

        // Extract EXIF BEFORE opening the SQLite transaction (never hold a write lock
        // while ExifTool is running).
        QHash<QString, QPair<ExifData, QString>> exifBatch;
        if (m_extractor && m_exifWorkers > 1 && !batchPaths.isEmpty())
            exifBatch = m_extractor->extractBatch(batchPaths, m_exifWorkers);

        for (ChunkItem& item : chunk) {
            ++counts.seen;
            seen.insert(item.info->path);
            dirs.insert(item.info->directory);

            if (item.needsExif && m_extractor) {
                if (auto cached = exifBatch.find(item.info->path); cached != exifBatch.end()) {
                    item.exif = std::move(cached->first);
                    item.exifError = std::move(cached->second);
                    exifBatch.erase(cached);
                } else {
                    if (isCancelled())
                        return true;
                    item.exif = m_extractor->extract(item.info->path, &item.exifError);
                }
                item.exifOk = item.exif.ok;
            }

            if (item.needsExif && m_library) {
                const bool raw = item.info->fileType == QLatin1String("raw");
                QSize size;
                if (!raw && item.info->fileType != QLatin1String("video")) {
                    QImageReader reader(item.info->path);
                    size = reader.size();
                }
                if (size.isEmpty())
                    size = ExifExtractor::originalSize(item.exif.raw, raw);
                if (!size.isEmpty()) {
                    item.exif.originalWidth = size.width();
                    item.exif.originalHeight = size.height();
                }
                QSize sensor = ExifExtractor::sensorSize(item.exif.raw, raw);
                if (sensor.isEmpty())
                    sensor = size;
                if (!sensor.isEmpty()) {
                    item.exif.sensorWidth = sensor.width();
                    item.exif.sensorHeight = sensor.height();
                }
            }

            if (item.action != ChunkAction::Insert && item.action != ChunkAction::Update
                && item.knownState != QLatin1String("present")) {
                touchedIds.push_back(item.knownId);
            }

            // A large folder must not freeze the progress bar: refresh often enough for an
            // unbalanced corpus (10 / 5000 / 20) to advance file by file.
            if (counts.seen % 25 == 0)
                reportProgress(counts.seen);
        }

        if (hasDbWork) {
            const QString ts = nowIso();
            const bool inTx = m_repo->beginTransaction();
            for (const ChunkItem& item : chunk) {
                const FileInfo& info = *item.info;
                if (item.action == ChunkAction::Insert || item.action == ChunkAction::Update) {
                    if (m_extractor && !item.exifOk) {
                        // Log extraction errors and continue the pass.
                        m_repo->logError(runId, info.path, QStringLiteral("exif"),
                                         item.exifError, ts);
                        ++counts.errors;
                    }
                    if (item.action == ChunkAction::Insert) {
                        const int fileId = m_repo->insertFile(folder.id, info, item.exif,
                                                              item.exifOk, ts);
                        if (m_library && fileId > 0)
                            applyLibrary(fileId, info, &item.exif, runId, counts);
                        ++counts.created;
                    } else {
                        m_repo->updateFile(item.knownId, info, item.exif, item.exifOk, ts);
                        if (m_library)
                            applyLibrary(item.knownId, info, &item.exif, runId, counts);
                        ++counts.updated;
                    }
                } else if (item.action == ChunkAction::SidecarOnly) {
                    applyLibrary(item.knownId, info, nullptr, runId, counts);
                    ++counts.updated;
                }
            }
            if (inTx)
                m_repo->commitTransaction();
        }
    }
    if (isCancelled())
        return true;
    if (!touchedIds.isEmpty())
        m_repo->touchSeen(touchedIds, nowIso());

    if (isCancelled())
        return true;
    // Critical: a missing-file verdict is RELIABLE only if the root was fully scanned
    // AND is still reachable at the end. An incomplete scan (source lost midway) is
    // never a reference point: keep files already seen, mark none missing, and
    // interrupt the pass.
    if (!scan.completed || !probeAccessible(folder.rootPath, m_probeTimeoutMs)) {
        unavailableRoots.insert(folder.rootPath);
        m_repo->logError(runId, folder.rootPath, QStringLiteral("availability"),
                         QStringLiteral("root became unavailable during scan; no files were marked missing"),
                         nowIso());
        ++counts.unavailable;
        return true;
    }

    // Only here is the disk present AND the scan complete. It is now safe to refresh
    // context for directories seen (a temporarily unresponsive source will not cause
    // context to be removed). This also applies when removable media is present.
    dirs.insert(cleanScopePath);
    for (auto it = m_ctxMtimes.constBegin(); it != m_ctxMtimes.constEnd(); ++it) {
        const QString& dir = it.key();
        if (dir == cleanScopePath || (scopeRecursive && isSubpathOf(dir, cleanScopePath)))
            dirs.insert(dir);
    }
    refreshContexts(dirs, runId, counts);

    // Removable media (CD/DVD, archive disk): absence is NORMAL. Even a complete scan
    // cannot imply deletion here. An ejected disk (or a different disk) mounted at a
    // still-present but empty mount point would otherwise report “0 files seen” and
    // mark the entire archive missing, removing it from morfAnalytics. NEVER mark a
    // file in a removable folder missing: keep its photos indexed whether the medium
    // is present or not. Only an explicit exclusion removes them from analysis. New
    // and modified files were already handled above while the medium was present.
    if (!folder.removable) {
        // Missing files: known, not seen, and still marked present. Safe here because the scan completed.
        QVector<int> missingIds;
        for (auto it = known.constBegin(); it != known.constEnd(); ++it)
            if (!seen.contains(it.key()) && it->state != QLatin1String("missing"))
                missingIds.push_back(it->id);
        if (!missingIds.isEmpty()) {
            m_repo->markMissing(missingIds, nowIso());
            counts.missing += missingIds.size();
        }
    }

    if (isFullFolder)
        m_repo->setFolderScanned(folder.id, nowIso());
    return false;
}

void Indexer::applyLibrary(int fileId, const FileInfo& info, const ExifData* knownExif,
                           int runId, RunCounts& counts) {
    ExifData loadedBase;
    const ExifData& base = knownExif ? *knownExif : (loadedBase = m_repo->libraryBase(fileId));
    QVector<LibraryVersion> versions;
    for (const SidecarRef& ref : info.sidecars) {
        // `photo_01` and `photo_001` designate the same version; keep the first.
        if (!versions.isEmpty() && versions.last().version == ref.version)
            continue;
        SidecarData data;
        QFile file(ref.path);
        if (file.size() <= kMaxSidecarBytes && file.open(QIODevice::ReadOnly))
            data = parseSidecar(file.readAll());
        if (data.ok) {
            versions << mergeVersion(ref.version, ref.path, &data, base);
        } else {
            // An unreadable sidecar never blocks the pass, but its state remains unknown.
            m_repo->logError(runId, ref.path, QStringLiteral("xmp"),
                             QStringLiteral("sidecar illisible"), nowIso());
            ++counts.errors;
            LibraryVersion version = mergeVersion(ref.version, QString(), nullptr, base);
            version.edited = QVariant();
            versions << version;
        }
    }
    if (versions.isEmpty())
        versions << mergeVersion(0, QString(), nullptr, base);
    for (LibraryVersion& version : versions)
        version.copy = version.version != versions.first().version;
    m_repo->storeLibrary(fileId, info.sidecarFingerprint, fileLabels(info.filename, base), versions);
}

void Indexer::refreshContexts(const QSet<QString>& directories, int runId, RunCounts& counts) {
    bool inTx = false;
    auto ensureTx = [&]() {
        if (!inTx)
            inTx = m_repo->beginTransaction();
    };

    for (const QString& dir : directories) {
        const QString path = QDir(dir).filePath(ContextFile::fileName());
        const QFileInfo fi(path);

        if (!fi.exists()) {
            // `.morfphoto.json` was removed since the last pass: remove its projection.
            // If it never existed, there is no row to remove.
            if (m_ctxMtimes.contains(dir)) {
                ensureTx();
                m_repo->deleteContextRow(dir);
                m_ctxMtimes.remove(dir);
            }
            continue;
        }

        const qint64 mtime = fi.lastModified().toSecsSinceEpoch();
        if (m_ctxMtimes.value(dir, -1) == mtime)
            continue;   // unchanged since last read: idempotent

        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            ensureTx();
            m_repo->logError(runId, path, QStringLiteral("context"),
                             QStringLiteral("read failed: %1").arg(f.errorString()),
                             nowIso());
            ++counts.errors;
            continue;
        }
        const QByteArray bytes = f.readAll();
        f.close();

        FolderContext fc = ContextFile::parse(bytes);
        fc.directory   = dir;
        fc.sourceMtime = mtime;
        ensureTx();
        m_repo->upsertContext(fc);
        m_ctxMtimes[dir] = mtime;

        // Diagnostics: log invalid JSON and warnings without interrupting the pass (a
        // semantic issue does not prevent technical indexing).
        if (fc.status == QLatin1String("invalid")) {
            m_repo->logError(runId, path, QStringLiteral("context"),
                             fc.error.toString(), nowIso());
            ++counts.errors;
        } else if (!fc.warnings.isEmpty()) {
            m_repo->logError(runId, path, QStringLiteral("context"),
                             QStringLiteral("avertissements: %1").arg(fc.warnings.join(QLatin1Char(','))),
                             nowIso());
        }
    }

    if (inTx)
        m_repo->commitTransaction();
}

void Indexer::reportProgress(qint64 filesSeen) const {
    if (!m_progress)
        return;
    IndexProgress p;
    p.phase         = m_pPhase;
    p.foldersDone   = m_pFoldersDone;
    p.foldersTotal  = m_pFoldersTotal;
    p.filesSeen     = filesSeen;
    p.filesTotal    = m_pFilesTotal;
    p.filesTotalFinal = m_pFilesTotalFinal;
    p.currentFolder = m_pCurrentFolder;
    m_progress(p);
}

QJsonObject Indexer::state() const {
    QMutexLocker lock(&m_stateMutex);
    QJsonObject o;
    o["state"]      = m_indexing ? QStringLiteral("indexing") : QStringLiteral("idle");
    o["started_at"] = m_indexing ? QJsonValue(m_startedAt) : QJsonValue(QJsonValue::Null);
    o["last_error"] = m_lastError.isEmpty() ? QJsonValue(QJsonValue::Null)
                                            : QJsonValue(m_lastError);
    return o;
}

} // namespace morfphoto
