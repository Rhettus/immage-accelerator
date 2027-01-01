/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <map>
#include <mutex>

namespace morfphoto {

// Thumbnails of edited photos, rendered and uploaded by Immage. This server cannot
// render a darktable edit, so it only keeps them, and hands one out only while the
// photo, its sidecar and the sidecar's data file are those it was rendered from.
// That is checked on disk at every read: the index lags behind a save.
//
// One file per photo version: a line of JSON (what it was made of), then the JPEG.
// Callers pass a path already checked to be a photo under an allowed root.
class EditedThumbnails {
public:
    static constexpr int    kMaxUploadBytes = 1024 * 1024;
    static constexpr int    kMaxEdge = 2400;
    static constexpr int    kMaxVersion = 999999;
    static constexpr qint64 kMinFreeBytes = 512LL * 1024 * 1024;

    struct Upload {
        QString    path;
        int        version = 0;
        QByteArray sidecarHash;   // SHA-256 (hex) of the sidecar rendered from
        QByteArray dataHash;      // the same for its .dtdata file, "-" for none
        qint64     size = -1;     // the original's
        qint64     mtime = -1;    // the original's, in seconds
        int        renderer = 0;  // raised by Immage when its thumbnails change
        QByteArray jpeg;
    };

    struct Result {
        int        code = 404;    // HTTP status
        QByteArray etag;          // quoted; names the revision, whatever the picture's size
        QByteArray jpeg;
    };

    EditedThumbnails(QString directory, qint64 maxBytes, qint64 minFreeBytes = kMinFreeBytes);

    // 200 kept (or as good a one was), 409 the files on disk are others, 415 not a
    // usable JPEG, 507 no room.
    Result put(const Upload& upload);
    // `edge`: the long edge wanted. One more than twice as large is scaled down; a
    // smaller one is returned as it is. One made by an older renderer is a miss.
    Result get(const QString& path, int version, int edge, int minRenderer);

    static QString sidecarPath(const QString& path, int version);

    struct Change {
        qint64     seq = 0;
        QString    path;
        int        version = 0;
        QByteArray etag;
        int        renderer = 0;
    };
    struct Changes {
        QByteArray    feed;          // names this run of the server, whose numbers these are
        qint64        next = 0;
        bool          more = false;
        bool          room = false;  // under 90% of the budget: adding evicts nothing
        QList<Change> items;
    };
    // What is kept, in the order it came, after `since` of `feed` (another feed: from the
    // start). One may have gone stale: get() settles that.
    Changes changes(const QByteArray& feed, qint64 since, int limit);

private:
    void    scan();
    void    listed(const QString& key, Change change);   // m_mutex held, as for the next
    void    unlisted(const QString& key);
    QString fileFor(const QString& path, int version) const;
    void    evict(const QString& keep);

    const QString m_directory;
    const qint64  m_maxBytes;
    const qint64  m_minFreeBytes;
    // Guards writes, removals and m_bytes. Only local cache files are touched under it.
    std::mutex    m_mutex;
    qint64        m_bytes = -1;   // counted at the first upload
    // The feed: every upload of this run, and after scan() what was there before.
    const QByteArray         m_feed;
    qint64                   m_seq = 0;
    std::map<qint64, Change> m_changes;
    QHash<QString, qint64>   m_seqOf;
    // Held over the scan of the store, before m_mutex and never under it.
    std::mutex    m_scanMutex;
    bool          m_scanned = false;
};

} // namespace morfphoto
