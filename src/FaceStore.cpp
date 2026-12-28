/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/FaceStore.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QThreadStorage>
#include <QUuid>

namespace morfphoto {

namespace {

constexpr int kFaceSchemaVersion = 1;
const char* const kClipRevisionPrefix = "6b7c523703ae26e39be4b03774966f8571c7f523:";

std::atomic<uint64_t> g_connSeq{0};

QString makeFingerprint(const QString& path, qint64 size, qint64 mtime) {
    return path + QLatin1Char('\0') + QString::number(size) + QLatin1Char('\0') + QString::number(mtime);
}

std::pair<QString, QString> companionKey(const QString& serverPath) {
    const QFileInfo fi(serverPath);
    return {fi.path(), fi.completeBaseName().toLower()};
}

bool sameShape(int w1, int h1, int w2, int h2) {
    if (w1 <= 0 || h1 <= 0 || w2 <= 0 || h2 <= 0)
        return false;
    const double r1 = static_cast<double>(w1) / static_cast<double>(h1);
    const double r2 = static_cast<double>(w2) / static_cast<double>(h2);
    return std::abs(r1 - r2) <= 0.01 * std::max(r1, r2);
}

bool execStmt(QSqlDatabase& db, const QString& sql, QString* error = nullptr) {
    QSqlQuery q(db);
    if (!q.exec(sql)) {
        if (error) *error = q.lastError().text();
        return false;
    }
    return true;
}

struct ThreadDbMap {
    QHash<uint64_t, QString> conns;
    ~ThreadDbMap() {
        for (const QString& c : std::as_const(conns)) {
            {
                QSqlDatabase db = QSqlDatabase::database(c, false);
                if (db.isOpen())
                    db.close();
            }
            QSqlDatabase::removeDatabase(c);
        }
    }
};

QThreadStorage<ThreadDbMap> g_threadDbs;

QSqlDatabase threadDbFor(uint64_t storeId, const QString& dbPath) {
    if (storeId == 0 || dbPath.isEmpty())
        return {};
    auto& map = g_threadDbs.localData().conns;
    auto it = map.constFind(storeId);
    if (it != map.constEnd()) {
        QSqlDatabase existing = QSqlDatabase::database(it.value(), false);
        if (existing.isOpen())
            return existing;
    }
    const QString conn = QStringLiteral("morfphoto_faces_%1_%2").arg(storeId).arg(++g_connSeq);
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
    db.setDatabaseName(dbPath);
    if (!db.open()) {
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(conn);
        return {};
    }
    execStmt(db, QStringLiteral("PRAGMA busy_timeout = 5000"));
    execStmt(db, QStringLiteral("PRAGMA foreign_keys = ON"));
    execStmt(db, QStringLiteral("PRAGMA temp_store = MEMORY"));
    map.insert(storeId, conn);
    return db;
}

void closeThreadDbFor(uint64_t storeId) {
    if (storeId == 0 || !g_threadDbs.hasLocalData())
        return;
    auto& map = g_threadDbs.localData().conns;
    auto it = map.find(storeId);
    if (it == map.end())
        return;
    const QString conn = it.value();
    map.erase(it);
    {
        QSqlDatabase db = QSqlDatabase::database(conn, false);
        if (db.isOpen())
            db.close();
    }
    QSqlDatabase::removeDatabase(conn);
}

} // namespace

FaceStore::FaceStore() = default;

FaceStore::~FaceStore() {
    close();
}

bool FaceStore::open(const QString& dbPath, const QString& modelVersion, QString* error) {
    QMutexLocker lock(&m_mutex);
    if (m_open)
        return true;

    const QFileInfo fi(dbPath);
    if (!fi.dir().exists() && !QDir().mkpath(fi.path())) {
        if (error) *error = QStringLiteral("Could not create faces directory: ") + fi.path();
        return false;
    }

    m_storeId = ++g_connSeq;
    m_dbPath = dbPath;
    m_modelVersion = modelVersion;

    const QString conn = QStringLiteral("morfphoto_faces_%1_%2").arg(m_storeId).arg(++g_connSeq);
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
    db.setDatabaseName(dbPath);
    if (!db.open()) {
        if (error) *error = db.lastError().text();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(conn);
        m_storeId = 0;
        return false;
    }

    const QStringList pragmas = {
        QStringLiteral("PRAGMA busy_timeout = 5000"),
        QStringLiteral("PRAGMA journal_mode = WAL"),
        QStringLiteral("PRAGMA synchronous = NORMAL"),
        QStringLiteral("PRAGMA foreign_keys = ON"),
        QStringLiteral("PRAGMA temp_store = MEMORY"),
    };
    for (const QString& p : pragmas) {
        if (!execStmt(db, p, error)) {
            db.close();
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(conn);
            m_storeId = 0;
            return false;
        }
    }
    g_threadDbs.localData().conns.insert(m_storeId, conn);

    const QStringList ddl = {
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS meta ("
            "  key TEXT PRIMARY KEY,"
            "  value TEXT NOT NULL"
            ") WITHOUT ROWID"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS face_photos ("
            "  server_path TEXT PRIMARY KEY,"
            "  photo_id INTEGER,"
            "  fingerprint TEXT NOT NULL,"
            "  mtime INTEGER NOT NULL,"
            "  size INTEGER NOT NULL,"
            "  width INTEGER NOT NULL,"
            "  height INTEGER NOT NULL,"
            "  model TEXT NOT NULL,"
            "  person_share REAL,"
            "  companion_of TEXT,"
            "  seq INTEGER NOT NULL,"
            "  deleted INTEGER NOT NULL DEFAULT 0,"
            "  updated_at INTEGER NOT NULL"
            ")"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS face_photos_seq ON face_photos(seq)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS face_photos_photo_id ON face_photos(photo_id)"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS faces ("
            "  id INTEGER PRIMARY KEY,"
            "  server_path TEXT NOT NULL REFERENCES face_photos(server_path) ON DELETE CASCADE,"
            "  x REAL NOT NULL, y REAL NOT NULL, w REAL NOT NULL, h REAL NOT NULL,"
            "  score REAL NOT NULL,"
            "  lm BLOB NOT NULL,"
            "  frontal REAL NOT NULL,"
            "  roll REAL NOT NULL,"
            "  aligned INTEGER NOT NULL,"
            "  strength REAL,"
            "  emb BLOB NOT NULL"
            ")"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS faces_server_path ON faces(server_path)"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS failed_photos ("
            "  server_path TEXT PRIMARY KEY,"
            "  fingerprint TEXT NOT NULL,"
            "  model TEXT NOT NULL,"
            "  error TEXT NOT NULL"
            ")"),
    };

    db.transaction();
    for (const QString& stmt : ddl) {
        if (!execStmt(db, stmt, error)) {
            db.rollback();
            db = QSqlDatabase();
            closeThreadDbFor(m_storeId);
            m_storeId = 0;
            return false;
        }
    }

    m_open = true;
    if (metaGetLocked(QStringLiteral("schema_version")).isEmpty())
        metaSetLocked(QStringLiteral("schema_version"), QString::number(kFaceSchemaVersion));

    const QString prevModel = metaGetLocked(QStringLiteral("model_version"));
    if (prevModel.isEmpty() || prevModel != m_modelVersion) {
        metaSetLocked(QStringLiteral("model_version"), m_modelVersion);
        metaSetLocked(QStringLiteral("catalog_id"), QUuid::createUuid().toString(QUuid::Id128));
        if (!prevModel.isEmpty())
            execStmt(db, QStringLiteral("DELETE FROM failed_photos"));
    } else if (metaGetLocked(QStringLiteral("catalog_id")).isEmpty()) {
        metaSetLocked(QStringLiteral("catalog_id"), QUuid::createUuid().toString(QUuid::Id128));
    }

    if (metaGetLocked(QStringLiteral("high_water")).isEmpty()) {
        QSqlQuery q(db);
        qint64 hw = 0;
        if (q.exec(QStringLiteral("SELECT COALESCE(MAX(seq), 0) FROM face_photos")) && q.next())
            hw = q.value(0).toLongLong();
        metaSetLocked(QStringLiteral("high_water"), QString::number(hw));
    }

    if (!db.commit()) {
        if (error) *error = db.lastError().text();
        m_open = false;
        db = QSqlDatabase();
        closeThreadDbFor(m_storeId);
        m_storeId = 0;
        return false;
    }
    return true;
}

void FaceStore::close() {
    QMutexLocker lock(&m_mutex);
    if (!m_open)
        return;
    closeThreadDbFor(m_storeId);
    m_storeId = 0;
    m_open = false;
}

bool FaceStore::isOpen() const {
    QMutexLocker lock(&m_mutex);
    return m_open;
}

QString FaceStore::metaGetLocked(const QString& key) const {
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"));
    q.addBindValue(key);
    if (q.exec() && q.next())
        return q.value(0).toString();
    return {};
}

bool FaceStore::metaSetLocked(const QString& key, const QString& value) {
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "INSERT INTO meta(key, value) VALUES (?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
    q.addBindValue(key);
    q.addBindValue(value);
    return q.exec();
}

qint64 FaceStore::nextSeqLocked() {
    const qint64 next = metaGetLocked(QStringLiteral("high_water")).toLongLong() + 1;
    metaSetLocked(QStringLiteral("high_water"), QString::number(next));
    return next;
}

QString FaceStore::catalogId() const {
    QMutexLocker lock(&m_mutex);
    if (!m_open) return {};
    return metaGetLocked(QStringLiteral("catalog_id"));
}

qint64 FaceStore::highWater() const {
    QMutexLocker lock(&m_mutex);
    if (!m_open) return 0;
    return metaGetLocked(QStringLiteral("high_water")).toLongLong();
}

void FaceStore::diffCatalog(const QVector<FaceCatalogEntry>& rows,
                            qint64* indexedOut, qint64* failedOut,
                            QVector<FaceCatalogEntry>* pendingOut) const {
    QMutexLocker lock(&m_mutex);
    qint64 indexed = 0;
    qint64 failed = 0;
    QVector<FaceCatalogEntry> pending;
    if (!m_open) {
        if (indexedOut) *indexedOut = 0;
        if (failedOut) *failedOut = 0;
        if (pendingOut) *pendingOut = rows;
        return;
    }

    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    struct Stored { QString fp; QString model; int deleted; };
    QHash<QString, Stored> stored;
    {
        QSqlQuery q(db);
        q.exec(QStringLiteral("SELECT server_path, fingerprint, model, deleted FROM face_photos"));
        while (q.next()) {
            stored.insert(q.value(0).toString(),
                          Stored{q.value(1).toString(), q.value(2).toString(), q.value(3).toInt()});
        }
    }
    QHash<QString, QString> failedMap;
    {
        QSqlQuery q(db);
        q.prepare(QStringLiteral("SELECT server_path, fingerprint FROM failed_photos WHERE model = ?"));
        q.addBindValue(m_modelVersion);
        q.exec();
        while (q.next())
            failedMap.insert(q.value(0).toString(), q.value(1).toString());
    }

    for (const auto& r : rows) {
        const QString fp = makeFingerprint(r.path, r.size, r.mtime);
        const auto it = stored.constFind(r.path);
        if (it != stored.constEnd() && it->fp == fp && it->model == m_modelVersion && it->deleted == 0) {
            ++indexed;
            continue;
        }
        const auto fit = failedMap.constFind(r.path);
        if (fit != failedMap.constEnd() && fit.value() == fp) {
            ++failed;
            continue;
        }
        pending.push_back(r);
    }

    if (indexedOut) *indexedOut = indexed;
    if (failedOut) *failedOut = failed;
    if (pendingOut) *pendingOut = std::move(pending);
}

bool FaceStore::findCompanion(const QString& serverPath, int width, int height,
                              QString* companionPathOut, QVector<DetectedFace>* facesOut) const {
    QMutexLocker lock(&m_mutex);
    if (!m_open)
        return false;

    const auto key = companionKey(serverPath);
    QString prefix = key.first;
    if (!prefix.endsWith(QLatin1Char('/')))
        prefix += QLatin1Char('/');

    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "SELECT server_path, width, height FROM face_photos "
        "WHERE server_path LIKE ? AND server_path != ? AND model = ? AND deleted = 0"));
    q.addBindValue(prefix + QLatin1Char('%'));
    q.addBindValue(serverPath);
    q.addBindValue(m_modelVersion);
    if (!q.exec())
        return false;

    while (q.next()) {
        const QString cand = q.value(0).toString();
        const int cw = q.value(1).toInt();
        const int ch = q.value(2).toInt();
        if (companionKey(cand) != key || !sameShape(width, height, cw, ch))
            continue;

        QVector<DetectedFace> faces;
        QSqlQuery fq(db);
        fq.prepare(QStringLiteral(
            "SELECT x, y, w, h, score, lm, frontal, roll, aligned, strength, emb "
            "FROM faces WHERE server_path = ? ORDER BY id"));
        fq.addBindValue(cand);
        if (!fq.exec())
            return false;
        while (fq.next()) {
            DetectedFace df;
            df.x = fq.value(0).toFloat();
            df.y = fq.value(1).toFloat();
            df.w = fq.value(2).toFloat();
            df.h = fq.value(3).toFloat();
            df.score = fq.value(4).toFloat();
            const QByteArray lmBlob = fq.value(5).toByteArray();
            if (lmBlob.size() == 10 * static_cast<qsizetype>(sizeof(float)))
                std::memcpy(df.lm.data(), lmBlob.constData(), static_cast<size_t>(lmBlob.size()));
            df.frontal = fq.value(6).toFloat();
            df.roll = fq.value(7).toFloat();
            df.aligned = fq.value(8).toInt() != 0;
            if (!fq.value(9).isNull())
                df.strength = fq.value(9).toFloat();
            df.emb = fq.value(10).toByteArray();
            faces.push_back(std::move(df));
        }
        if (companionPathOut) *companionPathOut = cand;
        if (facesOut) *facesOut = std::move(faces);
        return true;
    }
    return false;
}

bool FaceStore::storePhoto(qint64 photoId, const QString& serverPath, qint64 size, qint64 mtime,
                           int width, int height, const QVector<DetectedFace>& faces,
                           std::optional<float> personShare, const QString& companionOf,
                           qint64* seqOut, QString* error) {
    QMutexLocker lock(&m_mutex);
    if (!m_open)
        return false;

    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    if (!db.transaction()) {
        if (error) *error = db.lastError().text();
        return false;
    }

    const qint64 seq = nextSeqLocked();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const QString fp = makeFingerprint(serverPath, size, mtime);

    {
        QSqlQuery q(db);
        q.prepare(QStringLiteral(
            "INSERT INTO face_photos("
            "  server_path, photo_id, fingerprint, mtime, size, width, height,"
            "  model, person_share, companion_of, seq, deleted, updated_at"
            ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?) "
            "ON CONFLICT(server_path) DO UPDATE SET "
            "  photo_id = excluded.photo_id, fingerprint = excluded.fingerprint,"
            "  mtime = excluded.mtime, size = excluded.size,"
            "  width = excluded.width, height = excluded.height,"
            "  model = excluded.model, person_share = excluded.person_share,"
            "  companion_of = excluded.companion_of, seq = excluded.seq,"
            "  deleted = 0, updated_at = excluded.updated_at"));
        q.addBindValue(serverPath);
        q.addBindValue(photoId > 0 ? QVariant(photoId) : QVariant());
        q.addBindValue(fp);
        q.addBindValue(mtime);
        q.addBindValue(size);
        q.addBindValue(width);
        q.addBindValue(height);
        q.addBindValue(m_modelVersion);
        q.addBindValue(personShare ? QVariant(static_cast<double>(*personShare)) : QVariant());
        q.addBindValue(companionOf.isEmpty() ? QVariant() : QVariant(companionOf));
        q.addBindValue(seq);
        q.addBindValue(now);
        if (!q.exec()) {
            if (error) *error = q.lastError().text();
            db.rollback();
            return false;
        }
    }

    {
        QSqlQuery del(db);
        del.prepare(QStringLiteral("DELETE FROM faces WHERE server_path = ?"));
        del.addBindValue(serverPath);
        if (!del.exec()) {
            if (error) *error = del.lastError().text();
            db.rollback();
            return false;
        }
    }
    {
        QSqlQuery delFail(db);
        delFail.prepare(QStringLiteral("DELETE FROM failed_photos WHERE server_path = ?"));
        delFail.addBindValue(serverPath);
        delFail.exec();
    }

    if (!faces.isEmpty()) {
        QSqlQuery ins(db);
        ins.prepare(QStringLiteral(
            "INSERT INTO faces("
            "  server_path, x, y, w, h, score, lm, frontal, roll, aligned, strength, emb"
            ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"));
        for (const auto& f : faces) {
            const QByteArray lmBlob(reinterpret_cast<const char*>(f.lm.data()),
                                    static_cast<qsizetype>(f.lm.size() * sizeof(float)));
            ins.addBindValue(serverPath);
            ins.addBindValue(static_cast<double>(f.x));
            ins.addBindValue(static_cast<double>(f.y));
            ins.addBindValue(static_cast<double>(f.w));
            ins.addBindValue(static_cast<double>(f.h));
            ins.addBindValue(static_cast<double>(f.score));
            ins.addBindValue(lmBlob);
            ins.addBindValue(static_cast<double>(f.frontal));
            ins.addBindValue(static_cast<double>(f.roll));
            ins.addBindValue(f.aligned ? 1 : 0);
            ins.addBindValue(f.strength ? QVariant(static_cast<double>(*f.strength)) : QVariant());
            ins.addBindValue(f.emb);
            if (!ins.exec()) {
                if (error) *error = ins.lastError().text();
                db.rollback();
                return false;
            }
        }
    }

    if (!db.commit()) {
        if (error) *error = db.lastError().text();
        return false;
    }
    if (seqOut) *seqOut = seq;
    return true;
}

bool FaceStore::recordFailure(const QString& serverPath, qint64 size, qint64 mtime,
                              const QString& errorMsg) {
    QMutexLocker lock(&m_mutex);
    if (!m_open)
        return false;
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "INSERT INTO failed_photos(server_path, fingerprint, model, error) VALUES (?, ?, ?, ?) "
        "ON CONFLICT(server_path) DO UPDATE SET "
        "  fingerprint = excluded.fingerprint, model = excluded.model, error = excluded.error"));
    q.addBindValue(serverPath);
    q.addBindValue(makeFingerprint(serverPath, size, mtime));
    q.addBindValue(m_modelVersion);
    q.addBindValue(errorMsg.left(256));
    return q.exec();
}

int FaceStore::markDeleted(const QSet<QString>& presentPaths) {
    QMutexLocker lock(&m_mutex);
    if (!m_open)
        return 0;

    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QStringList removed;
    {
        QSqlQuery q(db);
        q.exec(QStringLiteral("SELECT server_path FROM face_photos WHERE deleted = 0"));
        while (q.next()) {
            const QString p = q.value(0).toString();
            if (!presentPaths.contains(p))
                removed.push_back(p);
        }
    }
    if (removed.isEmpty())
        return 0;

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    db.transaction();
    for (const QString& p : removed) {
        const qint64 seq = nextSeqLocked();
        QSqlQuery d1(db);
        d1.prepare(QStringLiteral("DELETE FROM faces WHERE server_path = ?"));
        d1.addBindValue(p);
        d1.exec();

        QSqlQuery u(db);
        u.prepare(QStringLiteral(
            "UPDATE face_photos SET deleted = 1, seq = ?, updated_at = ? WHERE server_path = ?"));
        u.addBindValue(seq);
        u.addBindValue(now);
        u.addBindValue(p);
        u.exec();
    }
    db.commit();
    return removed.size();
}

QVector<std::pair<QString, qint64>> FaceStore::photosMissingPersonShare(int limit) const {
    QMutexLocker lock(&m_mutex);
    QVector<std::pair<QString, qint64>> out;
    if (!m_open)
        return out;
    const int cap = std::clamp(limit, 1, 1000);
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "SELECT server_path, photo_id FROM face_photos "
        "WHERE deleted = 0 AND model = ? AND person_share IS NULL AND photo_id IS NOT NULL "
        "ORDER BY seq ASC LIMIT ?"));
    q.addBindValue(m_modelVersion);
    q.addBindValue(cap);
    if (q.exec()) {
        while (q.next())
            out.push_back({q.value(0).toString(), q.value(1).toLongLong()});
    }
    return out;
}

bool FaceStore::updatePersonShare(const QString& serverPath, float personShare) {
    QMutexLocker lock(&m_mutex);
    if (!m_open)
        return false;
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    if (!db.transaction())
        return false;
    const qint64 seq = nextSeqLocked();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "UPDATE face_photos SET person_share = ?, seq = ?, updated_at = ? "
        "WHERE server_path = ? AND deleted = 0"));
    q.addBindValue(static_cast<double>(personShare));
    q.addBindValue(seq);
    q.addBindValue(now);
    q.addBindValue(serverPath);
    if (!q.exec() || q.numRowsAffected() == 0) {
        db.rollback();
        return false;
    }
    return db.commit();
}

QJsonObject FaceStore::serializePhotoLocked(const QString& serverPath, qint64 mtime, qint64 size,
                                            int width, int height, const QString& model,
                                            std::optional<float> personShare, const QString& companionOf,
                                            qint64 seq, bool deleted) const {
    QJsonObject item;
    item["path"] = serverPath;
    item["mtime"] = mtime;
    item["size"] = size;
    item["width"] = width;
    item["height"] = height;
    item["model"] = model;
    item["person_share"] = personShare ? QJsonValue(static_cast<double>(*personShare)) : QJsonValue(QJsonValue::Null);
    item["companion_of"] = companionOf.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(companionOf);
    item["seq"] = seq;
    item["deleted"] = deleted;

    QJsonArray facesArr;
    if (!deleted) {
        QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
        QSqlQuery fq(db);
        fq.prepare(QStringLiteral(
            "SELECT id, x, y, w, h, score, lm, frontal, roll, aligned, strength, emb "
            "FROM faces WHERE server_path = ? ORDER BY id"));
        fq.addBindValue(serverPath);
        if (fq.exec()) {
            while (fq.next()) {
                QJsonObject fo;
                fo["id"] = fq.value(0).toLongLong();
                fo["x"] = fq.value(1).toDouble();
                fo["y"] = fq.value(2).toDouble();
                fo["w"] = fq.value(3).toDouble();
                fo["h"] = fq.value(4).toDouble();
                fo["score"] = fq.value(5).toDouble();

                QJsonArray lmArr;
                const QByteArray lmBlob = fq.value(6).toByteArray();
                if (lmBlob.size() == 10 * static_cast<qsizetype>(sizeof(float))) {
                    float lm[10];
                    std::memcpy(lm, lmBlob.constData(), sizeof(lm));
                    for (float v : lm)
                        lmArr.append(static_cast<double>(v));
                }
                fo["lm"] = lmArr;
                fo["frontal"] = fq.value(7).toDouble();
                fo["roll"] = fq.value(8).toDouble();
                fo["aligned"] = fq.value(9).toInt() != 0;
                fo["strength"] = fq.value(10).isNull()
                    ? QJsonValue(QJsonValue::Null)
                    : QJsonValue(fq.value(10).toDouble());
                fo["emb_b64"] = QString::fromLatin1(fq.value(11).toByteArray().toBase64());
                facesArr.append(fo);
            }
        }
    }
    item["faces"] = facesArr;
    return item;
}

QJsonObject FaceStore::changesSince(qint64 sinceSeq, int limit) const {
    QMutexLocker lock(&m_mutex);
    const qint64 since = std::max<qint64>(0, sinceSeq);
    const int cap = std::clamp(limit, 1, 1000);
    QJsonObject out;
    if (!m_open) {
        out["items"] = QJsonArray{};
        out["has_more"] = false;
        return out;
    }

    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "SELECT server_path, mtime, size, width, height, model, "
        "       person_share, companion_of, seq, deleted "
        "FROM face_photos WHERE seq > ? ORDER BY seq ASC LIMIT ?"));
    q.addBindValue(since);
    q.addBindValue(cap + 1);

    QJsonArray items;
    bool hasMore = false;
    if (q.exec()) {
        int count = 0;
        while (q.next()) {
            if (count == cap) {
                hasMore = true;
                break;
            }
            std::optional<float> ps;
            if (!q.value(6).isNull())
                ps = q.value(6).toFloat();
            items.append(serializePhotoLocked(
                q.value(0).toString(), q.value(1).toLongLong(), q.value(2).toLongLong(),
                q.value(3).toInt(), q.value(4).toInt(), q.value(5).toString(),
                ps, q.value(7).toString(), q.value(8).toLongLong(), q.value(9).toInt() != 0));
            ++count;
        }
    }

    out["catalog_id"] = metaGetLocked(QStringLiteral("catalog_id"));
    out["high_water"] = metaGetLocked(QStringLiteral("high_water")).toLongLong();
    out["model_version"] = m_modelVersion;
    out["has_more"] = hasMore;
    out["items"] = items;
    return out;
}

QJsonObject FaceStore::getPhoto(const QString& serverPath, bool* found) const {
    QMutexLocker lock(&m_mutex);
    if (found) *found = false;
    if (!m_open)
        return {};
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "SELECT server_path, mtime, size, width, height, model, "
        "       person_share, companion_of, seq, deleted "
        "FROM face_photos WHERE server_path = ? AND deleted = 0"));
    q.addBindValue(serverPath);
    if (!q.exec() || !q.next())
        return {};
    if (found) *found = true;
    std::optional<float> ps;
    if (!q.value(6).isNull())
        ps = q.value(6).toFloat();
    return serializePhotoLocked(
        q.value(0).toString(), q.value(1).toLongLong(), q.value(2).toLongLong(),
        q.value(3).toInt(), q.value(4).toInt(), q.value(5).toString(),
        ps, q.value(7).toString(), q.value(8).toLongLong(), false);
}

FaceStoreStats FaceStore::stats() const {
    QMutexLocker lock(&m_mutex);
    FaceStoreStats s;
    if (!m_open)
        return s;
    QSqlDatabase db = threadDbFor(m_storeId, m_dbPath);
    {
        QSqlQuery q(db);
        q.prepare(QStringLiteral("SELECT COUNT(*) FROM face_photos WHERE deleted = 0 AND model = ?"));
        q.addBindValue(m_modelVersion);
        if (q.exec() && q.next())
            s.indexed = q.value(0).toLongLong();
    }
    {
        QSqlQuery q(db);
        q.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM faces f "
            "JOIN face_photos p ON p.server_path = f.server_path "
            "WHERE p.deleted = 0 AND p.model = ?"));
        q.addBindValue(m_modelVersion);
        if (q.exec() && q.next())
            s.facesFound = q.value(0).toLongLong();
    }
    s.highWater = metaGetLocked(QStringLiteral("high_water")).toLongLong();
    s.catalogId = metaGetLocked(QStringLiteral("catalog_id"));
    return s;
}

std::optional<float> FaceStore::lookupClipPersonShare(const QString& clipDir, qint64 photoId,
                                                      const QVector<float>& prompts) {
    if (clipDir.isEmpty() || photoId <= 0 || prompts.size() != kClipTotalPrompts * kClipDims)
        return std::nullopt;
    const QString dbPath = QDir(clipDir).filePath(QStringLiteral("embeddings.db"));
    if (!QFileInfo::exists(dbPath))
        return std::nullopt;

    const QString conn = QStringLiteral("morfphoto_clip_ro_%1").arg(++g_connSeq);
    std::optional<float> result;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(dbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open()) {
            QSqlQuery pragma(db);
            pragma.exec(QStringLiteral("PRAGMA busy_timeout = 2000"));
            QSqlQuery q(db);
            q.prepare(QStringLiteral("SELECT version, vector FROM embedding WHERE photo_id = ?"));
            q.addBindValue(photoId);
            if (q.exec() && q.next()) {
                const QString ver = q.value(0).toString();
                const QByteArray blob = q.value(1).toByteArray();
                if (ver.startsWith(QLatin1String(kClipRevisionPrefix)) &&
                    blob.size() == static_cast<qsizetype>(kClipDims * sizeof(float))) {
                    float vec[kClipDims];
                    std::memcpy(vec, blob.constData(), sizeof(vec));
                    result = facePersonShare(vec, kClipDims, prompts);
                }
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);
    return result;
}

} // namespace morfphoto
