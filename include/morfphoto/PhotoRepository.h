/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QStringList>
#include <QVector>
#include <QJsonObject>
#include <QJsonArray>
#include <QSqlDatabase>
#include <QVariantMap>

#include "morfphoto/LibraryMetadata.h"
#include "morfphoto/PhotoTypes.h"

// -----------------------------------------------------------------------------
// PhotoRepository: SQLite access for the photo domain. All SQL queries live here and
// nowhere else. The rest of the code handles structs and JSON, never raw rows, so a
// schema change affects only this file.
//
// Concurrency: QSqlDatabase cannot be shared between threads. Each repository therefore
// owns its OWN named connection, and the indexing thread creates its own repository
// (a separate connection to the same file). SQLite WAL allows one connection to write
// while others read. Use each repository in the thread that opened it.
// -----------------------------------------------------------------------------
namespace morfphoto {

// Ordered IDs matching a library filter, cached by PhotoModule to serve every page in
// O(pageSize).
struct LibraryIdList {
    QVector<int>        ids;
    QHash<int, QString> nonDefaultMatched;   // file_id -> GROUP_CONCAT(version) si != "0"
};

class PhotoRepository {
public:
    explicit PhotoRepository(QString connectionName);
    ~PhotoRepository();

    // Opens the connection, sets PRAGMAs, and applies pending migrations.
    // In read-only mode, use QSQLITE_OPEN_READONLY without creating the directory or migrating.
    bool open(const QString& dbPath, bool readOnly = false);
    void close();
    bool isOpen() const;
    qint64 dataVersion();
    QString catalogRevision();
    QString openError() const { return m_openError; }  // details if open() failed

    // --- Batch transactions (indexing) ---
    bool beginTransaction();
    bool commitTransaction();
    void rollbackTransaction();

    // --- Folders (selections) ---
    int  addFolder(const QString& path, const QString& rootPath, const QVariant& label,
                   bool recursive, bool removable, const QVariant& volumeLabel,
                   const QString& addedAt);
    QVector<FolderRow> activeFolders();
    QVector<FolderRow> allFolders();
    void setFolderAutoDisabled(int folderId, bool autoDisabled);
    void setFolderScanned(int folderId, const QString& when);
    bool getFolder(int folderId, FolderRow* out = nullptr);
    QJsonArray listFoldersDetail();
    void setFolderEnabled(int folderId, bool enabled);
    // Removable-media settings for a selection (flag and volume label).
    void setFolderMedia(int folderId, bool removable, const QVariant& volumeLabel);
    // Exclude or restore a selection in analytics without erasing its data.
    void setFolderAnalyticsExcluded(int folderId, bool excluded);
    void softDeleteFolder(int folderId, const QString& now);
    void restoreFolder(int folderId);
    // Get a folder ID by its UNIQUE path, or -1 if absent. *deleted reports whether it
    // is currently retired (deleted_at is not NULL). Used to handle re-adding a known path.
    int  folderIdByPath(const QString& path, bool* deleted = nullptr);

    // --- Files: classification and indexing writes ---
    KnownFiles existingFilesInFolder(int folderId);
    KnownFiles existingFilesInScope(int folderId, const QString& path, bool recursive);
    int  insertFile(int folderId, const FileInfo& info, const ExifData& exif,
                    bool exifOk, const QString& now);   // ID of the created row
    void updateFile(int fileId, const FileInfo& info, const ExifData& exif,
                    bool exifOk, const QString& now);
    void touchSeen(int fileId, const QString& now);
    void touchSeen(const QVector<int>& fileIds, const QString& now);
    void markMissing(const QVector<int>& fileIds, const QString& now);

    // --- Per-directory photographic context (morfphoto-context/2) ---
    // Rebuildable projection of `.morfphoto.json` files, keyed by the real directory
    // (`files.directory`). No file means no row (the “unqualified” state).
    void upsertContext(const FolderContext& ctx);        // insert or replace the directory row
    void deleteContextRow(const QString& directory);     // remove the row (file is gone)
    // Known source mtime per directory for idempotent discovery (reread `.morfphoto.json`
    // only if it changes). Loaded once per pass.
    QHash<QString, qint64> knownContextMtimes();
    // Does the directory contain at least one PRESENT photo? Guard context writes so only
    // directories that are actually indexed can be qualified.
    bool directoryHasPhotos(const QString& directory);
    // List directories with present photos and their context (joined).
    // Empty `statusFilter` means all; otherwise "qualified", "unqualified", or "invalid".
    // Each entry: { directory, label, photo_count, date, status, context, subject, motif,
    // description, updated, warnings }. Drives PhotoHub's qualification screen.
    QJsonArray listContexts(const QString& statusFilter);
    // Context for ONE directory, or { directory, status:"unqualified" } if none exists.
    QJsonObject getContext(const QString& directory);

    // --- Library (EXIF + XMP combined; see LibraryMetadata.h) ---
    QHash<int, QString> libraryFingerprints(int folderId);   // file ID -> fingerprint
    QHash<int, QString> libraryFingerprintsInScope(int folderId, const QString& path, bool recursive);
    ExifData libraryBase(int fileId);                        // what the image itself contains
    void storeLibrary(int fileId, const QString& fingerprint, const LibraryFileLabels& labels,
                      const QVector<LibraryVersion>& versions);
    QJsonObject libraryList(const LibraryFilter& filter, int page, int pageSize,
                            const QString& cursor = QString(),
                            bool* cursorValid = nullptr,
                            bool skipTotal = false);
    LibraryIdList libraryIdList(const LibraryFilter& filter);
    QJsonObject libraryListFromCache(const LibraryIdList& cached, int page, int pageSize,
                                     const QString& cursor = QString(),
                                     bool* cursorValid = nullptr,
                                     bool skipTotal = false,
                                     bool* cacheMiss = nullptr);
    QJsonObject librarySubfolders(const QString& folder);
    QJsonObject libraryFacets(const LibraryFilter& filter);
    QJsonObject libraryPhoto(int fileId, bool* found);
    QJsonArray libraryPhotos(const QVector<int>& fileIds, bool withRaw);

    // --- Change feed (delta) for local mirrors ---
    // Catalog identity and highest assigned sequence, read in ONE transaction.
    bool changeState(QString* catalogId, qint64* highWater);
    // Changes strictly after (afterSeq, afterId), ordered by (change_seq, id), in one read
    // transaction. Returns an empty object if the database cannot be read. See
    // /api/v1/library/changes documentation.
    QJsonObject libraryChanges(qint64 afterSeq, qint64 afterId, int limit);

    // --- Indexing passes ---
    int  startRun(const QString& mode, const QString& trigger, const QString& startedAt);
    void finishRun(int runId, const QString& state, const RunCounts& counts,
                   const QString& finishedAt);
    void logError(int runId, const QVariant& path, const QString& stage,
                  const QString& message, const QString& when);

    // --- API reads ---
    QJsonObject summary();
    QJsonObject catalogCounts();
    // LIGHTWEIGHT counters for /status (three simple COUNT queries, no DISTINCT or subquery).
    QJsonObject statusCounts();
    QJsonObject listPhotos(const QVariantMap& filters, int page, int pageSize);
    // REPRESENTATIVE folder sample for previews: `count` paths distributed across the
    // whole day (not just the first N), with duplicates removed by filename stem so both
    // RAW and JPEG from one capture are not included. See the note in PhotoRepository.cpp.
    QStringList directorySample(const QString& directory, int count);
    QJsonObject getPhoto(int fileId, bool* found);
    QJsonArray  distinctCameras();
    QJsonArray  distinctLenses();
    QJsonArray  distinctFocals();
    QJsonArray  years();
    QJsonObject latestRun(bool* found = nullptr);
    QVector<QPair<qint64, QString>> thumbnailCandidates(qint64 afterId, int limit);
    qint64 lastPhotoId();

    // Compact export of analytical columns for all PRESENT photos for morfAnalytics. Uses a
    // columnar format and dictionaries for repeated strings (camera, lens, type), keeping
    // the response small even for 20,000+ photos. Values remain RAW, with no grouping;
    // NULL values are preserved to distinguish absent from null metadata.
    QJsonObject photoDataset();

    // --- Purge (PERMANENT deletion, distinct from soft removal) ---
    // Actually deletes database rows (cannot be restored). Each method returns the number
    // of deleted files. This is destructive and explicit; callers (API and PhotoHub)
    // confirm before invoking it.
    int purgeFolder(int folderId);            // files in the folder and the selection
    int purgeByYear(int year);                // files from a capture year
    int purgeByCamera(const QString& camera); // files from a camera
    int purgeAll();                           // reset files, selections, and history

private:
    bool applyMigrations();
    QJsonArray distinct(const QString& column, const QString& label);
    QJsonArray libraryItems(const QVector<int>& fileIds, const QHash<int, QString>& matched, bool withRaw);
    QSqlDatabase db() const;
    // Writes that assign a change sequence: if no batch transaction is open, start an
    // independent BEGIN IMMEDIATE so the sequence is assigned in the same transaction
    // that writes the row. beginOwn() distinguishes an existing batch transaction (Outer),
    // a newly opened transaction (Began), and failure to open one (Failed). On failure,
    // the caller must not write, or the sequence and row could commit separately.
    enum class Own { Outer, Began, Failed };
    bool beginImmediate();
    Own beginOwn();
    void endOwn(Own own, bool ok);

    QString m_connectionName;
    QString m_openError;
    bool m_inTransaction = false;
    bool m_hasFilesFts = false;
};

} // namespace morfphoto
