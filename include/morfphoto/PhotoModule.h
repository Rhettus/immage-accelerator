/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <atomic>
#include <functional>
#include <list>
#include <memory>
#include "morfphoto/IModule.h"
#include "morfphoto/Indexer.h"
#include "morfphoto/LibraryMetadata.h"
#include "morfphoto/SourceManager.h"

#include <QByteArray>
#include <QJsonObject>
#include <QJsonArray>
#include <QStringList>
#include <QThreadPool>
#include <QVariantMap>
#include <QVector>
#include <QMutex>
#include <QFuture>
#include <QFutureWatcher>
#include <QSet>

class QThread;
class QTimer;

// -----------------------------------------------------------------------------
// PhotoModule: the domain module for Immage Accelerator. It assembles the photo
// domain and continuously maintains a database reflecting the watched folders.
// It is a permanent service: while running, it reconciles the database.
//
// Threading:
//   - READS (HTTP API) and folder management use a SQLite connection owned by the
//     main thread (m_readRepo);
//   - each indexing PASS runs on a QtConcurrent pool thread with ITS OWN connection
//     and ExifTool process. SQLite WAL lets indexing write while the API reads.
//
// Enforce one pass at a time with a mutex-protected flag. Reject new requests while a
// pass is running (`already_running`); never queue them. The periodic watcher simply
// skips that interval.
// -----------------------------------------------------------------------------
namespace morfphoto {

class PhotoRepository;
struct LibraryIdList;
class FolderWatcher;
class EditedThumbnails;
struct ThumbnailSupport;
class FaceService;

class PhotoModule : public IModule {
    Q_OBJECT
public:
    PhotoModule(const QString& id, const QJsonObject& params, QObject* parent = nullptr);
    ~PhotoModule() override;

    bool start() override;
    void stop() override;
    QJsonObject statusJson() const override;
    // Current activity (`activity/1` contract): { type:"indexation", ... } during a pass,
    // empty object otherwise. morfMonitor reads it live from /status.
    QJsonObject activityJson() const override;

    // --- Reads (HTTP API, main thread) ---
    QJsonObject summary() const;
    QJsonObject listPhotos(const QVariantMap& filters, int page, int pageSize) const;
    // Representative folder sample (distributed paths with RAW/JPEG duplicates removed)
    // for the qualification preview. See PhotoRepository::directorySample.
    QStringList directorySample(const QString& directory, int count) const;
    QJsonObject getPhoto(int fileId, bool* found) const;
    QJsonArray  cameras() const;
    QJsonArray  lenses() const;
    QJsonArray  focals() const;
    QJsonArray  years() const;
    QJsonObject indexStatus() const;
    FaceService* faceService() const { return m_faceService.get(); }
    QJsonObject catalogCounts(bool indexing) const;
    QString     catalogRevision() const;
    // Compact export of present photos for the analysis layer (morfAnalytics).
    QJsonObject photoDataset() const;

    // --- Library: EXIF + XMP combined and served from the database (xmp.enabled) ---
    bool        libraryEnabled() const { return m_library; }
    QJsonObject libraryList(const LibraryFilter& filter, int page, int pageSize,
                            const QString& cursor = QString(),
                            bool* cursorValid = nullptr,
                            bool skipTotal = false) const;
    QByteArray  libraryListJson(const LibraryFilter& filter, int page, int pageSize,
                                const QString& cursor = QString(),
                                bool* cursorValid = nullptr,
                                bool skipTotal = false) const;
    QJsonObject librarySubfolders(const QString& folder) const;
    QJsonObject libraryFacets(const LibraryFilter& filter) const;
    QJsonObject libraryPhoto(int fileId, bool* found) const;
    QJsonArray libraryPhotos(const QVector<int>& fileIds, bool withRaw) const;
    // Change feed (GET /api/v1/library/changes): see PhotoRepository::libraryChanges.
    QJsonObject libraryChanges(qint64 afterSeq, qint64 afterId, int limit) const;
    // Catalog identity and highest change number (false if the database cannot be read).
    bool        changeState(QString* catalogId, qint64* highWater) const;

    // --- Per-directory photographic context (morfphoto-context/2) ---
    // Reads: list directories with their context (PhotoHub qualification screen), or get
    // one directory's context. `status`: empty means all; otherwise "qualified",
    // "unqualified", or "invalid".
    QJsonArray  listContexts(const QString& status) const;
    QJsonObject getContext(const QString& directory) const;
    // JPEG thumbnail for a file (embedded ExifTool preview, for JPEG and RAW). Used by
    // clients such as PhotoHub. Verify `path` is under an allowed root and points to an
    // existing file. If unavailable, set *ok=false and return empty data.
    std::function<QByteArray(const QString&)> thumbnailReader(bool requireCache, bool prewarm = false, int edge = 400) const;
    // The cleaned path of a photo under an allowed root, or empty. It reads the
    // disk, so call it on a worker; it holds nothing of the module.
    std::function<QString(const QString&)> photoResolver() const;
    // Thumbnails of edited photos uploaded by Immage; null without a thumbnail cache.
    std::shared_ptr<EditedThumbnails> editedThumbnails() const { return m_editedThumbnails; }
    // Set once by HttpServer: uploads need an API key, and are only announced with one.
    void setUploadsAllowed(bool allowed) { m_uploadsAllowed.store(allowed); }
    // Write context (morfPhoto is the ONLY writer of `.morfphoto.json`). `context` and
    // `subject` are REQUIRED and must use the frozen vocabulary. Atomically write the
    // file, then update the projection. Returns false and sets *error if the directory
    // is outside an allowed root, unknown, or the values are invalid. *out receives the
    // stored context.
    bool putContext(const QString& directory, const QString& context, const QString& subject,
                    const QVariant& motif, const QVariant& description,
                    QJsonObject* out, QString* error);
    // Remove `.morfphoto.json` from the directory (it becomes unqualified again). Returns
    // false and sets *error if outside an allowed root or removal fails.
    bool deleteContext(const QString& directory, QJsonObject* out, QString* error);

    // --- Folders (main thread) ---
    QJsonArray  listFolders() const;
    // Allowed roots (scope defined by configuration): PhotoHub displays them to guide
    // users, who can declare selections only within those roots.
    QJsonArray  allowedRoots() const;

    // --- SMB sources pushed from PhotoHub ---
    // Mount a remote share at /mnt/photos_<hostname> through the helper, validate CIFS,
    // persist the fstab entry and root, then schedule a restart if the JSON changed.
    // Returns false and sets *error if a required step fails.
    bool        addSource(const QString& host, const QString& share, const QString& username,
                          const QString& password, const QString& hostname, bool writable,
                          QJsonObject* out, QString* error);
    // Known sources, each annotated with `mounted`.
    QJsonArray  listSources() const;

    // Verify the privileged helper exists, is traversable, and can run its `probe` verb
    // BEFORE accepting an SMB password.
    bool        helperReady(QJsonObject* out, QString* error) const;
    // Add a selection. Returns false and sets *error if it is outside an allowed root.
    // `removable`: the folder is on removable media (archive), so its absence never means
    // deletion. `volumeLabel` is the medium name (empty QVariant means none).
    bool addFolder(const QString& path, const QVariant& label, bool recursive,
                   bool removable, const QVariant& volumeLabel,
                   QJsonObject* out, QString* error);
    bool setFolderEnabled(int folderId, bool enabled, QJsonObject* out); // false if not found
    // Set removable-media settings (flag and label) for a selection. False if not found.
    bool setFolderMedia(int folderId, bool removable, const QVariant& volumeLabel, QJsonObject* out);
    // Exclude or restore a selection in analytics without erasing its data. False if not found.
    bool setFolderAnalyticsExcluded(int folderId, bool excluded, QJsonObject* out);
    bool removeFolder(int folderId);                                     // false if not found
    // Restore a retired folder (soft removal): it is watched again and revived by a pass.
    // Returns false if the ID is unknown.
    bool restoreFolder(int folderId, QJsonObject* out);

    // PERMANENT purge (irreversible, unlike soft removal) by scope:
    //   scope="folder" (value = ID), "year" (value = year), "camera" (value = name),
    //   or "all" (value ignored). Returns { deleted, scope } or { error } for an unknown
    //   scope or invalid value.
    QJsonObject purge(const QString& scope, const QVariant& value);

    // --- Indexing ---
    // Start an ASYNCHRONOUS pass. Returns { accepted, state, started_at }.
    QJsonObject triggerIndex(IndexMode mode, const QVector<int>& folderIds, const QString& trigger);

private:
    // Optional inotify watching (`watch.realtime`): see FolderWatcher.
    void startWatcher();
    void stopWatcher();
    void refreshWatcher();
    void submitRealtime();
    QJsonObject triggerIndexScopes(IndexMode mode, const QVector<IndexScope>& scopes, const QString& trigger);
    QJsonObject startPass(IndexMode mode, const QVector<int>& folderIds,
                          const QVector<IndexScope>& scopes, const QString& trigger);
    void warmThumbnails();

    struct ThumbnailWarmBatch {
        int checked = 0;
        qint64 cached = -1;
        qint64 writesAtCount = 0;
        bool more = false;
    };

    PhotoRepository* readRepo() const;
    QJsonObject cachedLibraryQuery(PhotoRepository* repo, const QString& key,
                                   const std::function<QJsonObject()>& compute) const;
    std::shared_ptr<const LibraryIdList> cachedLibraryIds(
        PhotoRepository* repo, quint64 epoch, qint64 dataVer, const QString& key,
        const LibraryFilter& filter) const;
    void scheduleLibraryPagePrefetch(quint64 epoch, qint64 dataVer, const QString& filterKey,
                                     std::shared_ptr<const LibraryIdList> ids,
                                     int nextPage, int pageSize, bool skipTotal) const;
    void reconcileRoots();
    void doPass(IndexMode mode, QVector<int> folderIds, QVector<IndexScope> scopes,
                QString trigger, std::shared_ptr<std::atomic_bool> cancel); // pool thread
    QString matchingRoot(const QString& path) const;
    QJsonObject observableState() const;
    // Report a COMPLETED indexing run to morfAnalytics history, best-effort and
    // non-blocking (`activity/1` contract, section 6). Read the ingestion URL from
    // MORFANALYTICS_ACTIVITY_URL or /etc/morfsystem/monitor-activity-url. No URL means no
    // report. Called from the pass thread after indexing finishes.
    void reportIndexActivity(qint64 startEpoch, qint64 filesSeen,
                             int foldersTotal, const QString& error) const;

    // Configuration read from module params.
    QString     m_dbPath;
    QStringList m_roots;
    // SMB sources pushed by PhotoHub: their mount points extend m_roots. Persist source
    // metadata in state, never the password (see SourceManager).
    SourceManager m_sourceManager{QStringLiteral("morfphoto")};
    QString     m_exiftoolBinary;
    bool        m_stayOpen = true;
    int         m_exifWorkers = 1;
    bool        m_library = false;   // default: indexing and API unchanged
    // Automatic reconciliation cadence. Default 0 disables scheduled passes; indexing
    // runs ONLY on request (API /index or PhotoHub button), avoiding background load.
    // A positive value enables periodic passes (e.g. 86400000 for daily); each pass
    // walks and stats the full watched tree and probes each root, which can be costly,
    // especially on network mounts.
    int         m_intervalMs = 0;   // 0 = no scheduled reconciliation
    bool        m_scanOnStartup = true;
    // Maximum wait for a root availability probe (remote mounts). After this timeout the
    // root is declared unavailable instead of leaving the service stalled.
    int         m_probeTimeoutMs = 5000;

    // ExifTool requirement, probed once at startup. Without it files are indexed but EXIF
    // extraction fails; expose the problem explicitly.
    bool        m_exiftoolReady = false;
    QString     m_exiftoolDetail;        // version if ready, otherwise the failure reason

    PhotoRepository* m_readRepo = nullptr;  // main-thread connection
    quint64          m_instanceId = 0;
    std::atomic<quint64> m_writeEpoch{0};
    QTimer*          m_watchTimer = nullptr;
    int              m_thumbnailWorkers = 4;
    QTimer*          m_thumbnailTimer = nullptr;
    std::atomic<bool> m_thumbnailEnabled{false};
    QFutureWatcher<ThumbnailWarmBatch>* m_thumbnailWarmPass = nullptr;
    std::shared_ptr<std::atomic_bool> m_thumbnailWarmStop;
    std::shared_ptr<std::atomic<qint64>> m_thumbnailWrites = std::make_shared<std::atomic<qint64>>(0);
    std::shared_ptr<ThumbnailSupport> m_thumbnailSupport;
    std::shared_ptr<EditedThumbnails> m_editedThumbnails;
    std::atomic<bool> m_uploadsAllowed{false};
    std::atomic<qint64> m_thumbnailChecked{0};
    std::atomic<qint64> m_thumbnailCached{-1};
    qint64 m_thumbnailLastWrites = 0;
    qint64 m_thumbnailCountedAt = 0;
    std::atomic<bool> m_thumbnailCaughtUp{false};

    bool           m_realtime = false;     // default: no background watching
    int            m_debounceMs = 2000;
    QThread*       m_watcherThread = nullptr;
    FolderWatcher* m_watcher = nullptr;
    QTimer*        m_realtimeRetry = nullptr;
    QVector<IndexScope> m_pendingRealtime; // scopes queued for a pass

    // Summary cache (protected by m_summaryMutex): see PhotoModule::summary().
    mutable QMutex      m_summaryMutex;
    // catalog counts for /index/status, cached like the summary (catalogCounts())
    mutable QMutex      m_countsMutex;
    mutable QJsonObject m_countsCache;
    mutable qint64      m_countsAtMs = 0;
    mutable quint64     m_countsEpoch = 0;
    mutable QJsonObject m_summaryCache;
    mutable qint64      m_summaryAtMs = 0;

    // Bounded LRU cache (max 16 entries) for libraryFacets / librarySubfolders.
    struct LibraryCacheEntry {
        quint64     writeEpoch = 0;
        qint64      dataVersion = 0;
        QString     key;
        QJsonObject value;
    };
    mutable QMutex                       m_libraryCacheMutex;
    mutable std::list<LibraryCacheEntry> m_libraryCache;

    // Bounded LRU cache (max 8 entries) of ordered IDs by filter so pages 2..N of
    // /api/v1/library can be served in O(pageSize) without sorting the full database again.
    struct LibraryIdCacheEntry {
        quint64                              writeEpoch = 0;
        qint64                               dataVersion = 0;
        QString                              key;
        std::shared_ptr<const LibraryIdList> list;
    };
    mutable QMutex                         m_libraryIdCacheMutex;
    mutable std::list<LibraryIdCacheEntry> m_libraryIdCache;

    // Bounded LRU cache (max 2 entries, ~1 MB) of pre-serialized JSON pages, allowing
    // page N+1 to be built while the client transfers/parses page N.
    struct LibraryPageCacheEntry {
        quint64    writeEpoch = 0;
        qint64     dataVersion = 0;
        QString    filterKey;
        int        page = 1;
        int        pageSize = 50;
        bool       skipTotal = false;
        bool       hasMore = false;
        QByteArray json;
    };
    mutable QMutex                           m_libraryPageCacheMutex;
    mutable std::list<LibraryPageCacheEntry> m_libraryPageCache;
    mutable QString                          m_prefetchInFlightKey;
    mutable QThreadPool                      m_prefetchPool;

    // Cache of the persistent catalog revision (invalidated by writeEpoch/dataVersion).
    mutable QMutex  m_catalogRevMutex;
    mutable quint64 m_catalogRevEpoch = 0;
    mutable qint64  m_catalogRevDataVer = -1;
    mutable QString m_catalogRevValue;

    mutable QMutex m_stateMutex;         // protects the flag and observable state
    bool           m_indexing = false;
    QString        m_startedAt;          // readable ISO UTC (existing API)
    qint64         m_startedAtEpoch = 0; // same instant as epoch seconds (activity contract)
    QString        m_lastError;
    int            m_passCounter = 0;
    QFuture<void>  m_pass;
    std::shared_ptr<std::atomic_bool> m_passCancel;

    // Current pass progress, populated by the Indexer callback (pass thread) and read by
    // observableState() (HTTP thread), protected by m_stateMutex.
    int     m_progFoldersTotal = 0;
    int     m_progFoldersDone  = 0;
    qint64  m_progFilesSeen    = 0;
    qint64  m_progFilesTotal   = -1;
    bool    m_progFilesTotalFinal = false;
    QString m_progPhase;
    QString m_progCurrentFolder;
    int     m_lastFoldersTotal = 0;
    std::atomic<bool> m_started{false};
    std::unique_ptr<FaceService> m_faceService;
};

} // namespace morfphoto
