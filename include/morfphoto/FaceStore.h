/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <optional>
#include <QJsonObject>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QVector>
#include "morfphoto/FaceDetect.h"

namespace morfphoto {

struct FaceCatalogEntry {
    qint64  photoId = 0;
    QString path;
    qint64  size = 0;
    qint64  mtime = 0;
};

struct FaceStoreStats {
    qint64  indexed = 0;
    qint64  facesFound = 0;
    qint64  highWater = 0;
    QString catalogId;
};

// Isolated SQLite WAL database ($MORFPHOTO_FACES_DIR/faces.db) storing detected faces,
// embeddings, CLIP person_share, and a monotonic seq delta feed for Immage clients.
class FaceStore {
public:
    FaceStore();
    ~FaceStore();

    FaceStore(const FaceStore&) = delete;
    FaceStore& operator=(const FaceStore&) = delete;

    bool open(const QString& dbPath, const QString& modelVersion, QString* error = nullptr);
    void close();
    bool isOpen() const;

    QString modelVersion() const { return m_modelVersion; }
    QString catalogId() const;
    qint64  highWater() const;

    // Diffs catalog entries against stored face_photos + failed_photos for current modelVersion.
    void diffCatalog(const QVector<FaceCatalogEntry>& rows,
                     qint64* indexedOut, qint64* failedOut,
                     QVector<FaceCatalogEntry>* pendingOut) const;

    // Looks for an already-scanned RAW+JPEG companion (same dir + lowercase stem, aspect within 1%).
    bool findCompanion(const QString& serverPath, int width, int height,
                       QString* companionPathOut, QVector<DetectedFace>* facesOut) const;

    bool storePhoto(qint64 photoId, const QString& serverPath, qint64 size, qint64 mtime,
                    int width, int height, const QVector<DetectedFace>& faces,
                    std::optional<float> personShare, const QString& companionOf,
                    qint64* seqOut = nullptr, QString* error = nullptr);

    bool recordFailure(const QString& serverPath, qint64 size, qint64 mtime,
                       const QString& errorMsg);

    int  markDeleted(const QSet<QString>& presentPaths);

    // Photos already scanned for the current model whose CLIP person_share is still NULL.
    QVector<std::pair<QString, qint64>> photosMissingPersonShare(int limit = 256) const;
    bool updatePersonShare(const QString& serverPath, float personShare);

    QJsonObject changesSince(qint64 sinceSeq, int limit = 500) const;
    QJsonObject getPhoto(const QString& serverPath, bool* found) const;
    FaceStoreStats stats() const;

    // Read-only lookup of a photo's CLIP embedding from $MORFPHOTO_CLIP_DIR/embeddings.db
    // to compute person_share (returns nullopt if CLIP DB or prompts are unavailable).
    static std::optional<float> lookupClipPersonShare(const QString& clipDir, qint64 photoId,
                                                      const QVector<float>& prompts);

private:
    QString metaGetLocked(const QString& key) const;
    bool    metaSetLocked(const QString& key, const QString& value);
    qint64  nextSeqLocked();
    QJsonObject serializePhotoLocked(const QString& serverPath, qint64 mtime, qint64 size,
                                     int width, int height, const QString& model,
                                     std::optional<float> personShare, const QString& companionOf,
                                     qint64 seq, bool deleted) const;

    mutable QMutex m_mutex;
    uint64_t m_storeId = 0;
    QString  m_dbPath;
    QString  m_modelVersion;
    bool     m_open = false;
};

} // namespace morfphoto
