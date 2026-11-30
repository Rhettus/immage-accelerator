/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include "morfphoto/PhotoTypes.h"

#include <QObject>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QMutex>
#include <QPair>
#include <QSet>
#include <QString>
#include <QVector>

#include <atomic>

class QSocketNotifier;
class QTimer;

// -----------------------------------------------------------------------------
// FolderWatcher: uses inotify to report selections whose contents have changed.
//
// It does not touch the database or perform indexing. It only reports WHICH
// selections need a pass; PhotoModule starts the usual incremental pass.
//
// Intended to run on its own QThread: adding watches over a large tree takes time
// and must not block the HTTP thread. Linux only; elsewhere the object is inactive
// (state "unsupported").
// -----------------------------------------------------------------------------
namespace morfphoto {

struct WatchTarget {
    int     folderId  = 0;
    QString path;
    bool    recursive = true;
};

class FolderWatcher : public QObject {
    Q_OBJECT
public:
    FolderWatcher(int debounceMs, int probeTimeoutMs, QObject* parent = nullptr);
    ~FolderWatcher() override;

    // Replace the watched selections. Call from the watcher thread.
    void setTargets(const QVector<WatchTarget>& targets);

    // Ignored directories (hidden `.` entries or NAS/OS metadata).
    static bool isIgnoredDirectoryName(const QString& name);

    // Interrupt an active traversal. Can be called from any thread.
    void requestStop() { m_stop = true; }

    // { state, watches, detail }. Can be called from any thread.
    QJsonObject statusJson() const;

signals:
    void scopesChanged(const QVector<IndexScope>& scopes);

private:
    void onReadable();
    void handleEvent(int wd, quint32 mask, const QString& name);
    void armTarget(const WatchTarget& target);
    void rearm();
    void addTree(const QString& path, bool recursive);
    bool addWatch(const QString& path);
    void removeTree(const QString& path);
    QVector<int> foldersFor(const QString& directory, bool recursiveOnly) const;
    void markDirty(const QVector<IndexScope>& scopes);
    void flush();
    void publishStatus();

    int m_debounceMs;
    int m_probeTimeoutMs;
    int m_fd = -1;
    std::atomic_bool m_stop{false};

    QSocketNotifier* m_notifier = nullptr;
    QTimer*          m_debounce = nullptr;
    QTimer*          m_rearm    = nullptr;

    QVector<WatchTarget>  m_targets;
    QHash<int, QString>   m_wdToPath;
    QHash<QString, int>   m_pathToWd;
    QHash<QString, QPair<quint64, quint64>> m_rootIds;   // (device, inode) for each watched root
    QSet<QString>         m_skipped;                     // network mounts: inotify cannot see changes there
    bool                  m_limitReached = false;

    QVector<IndexScope> m_dirty;
    QElapsedTimer m_firstDirty;

    mutable QMutex m_statusMutex;
    QString m_state = QStringLiteral("idle");
    QString m_detail;
    int     m_watchCount = 0;
};

} // namespace morfphoto
