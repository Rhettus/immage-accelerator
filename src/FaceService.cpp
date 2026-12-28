/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/FaceService.h"

#include <atomic>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlQuery>

namespace morfphoto {

namespace {

constexpr int kPollIntervalMs   = 10000;
constexpr int kIdleUnloadMs     = 60000;

std::atomic<uint64_t> g_catalogRoSeq{0};

QVector<FaceCatalogEntry> readCatalogPhotos(const QString& catalogDbPath, bool* ok) {
    QVector<FaceCatalogEntry> out;
    if (ok) *ok = false;
    if (catalogDbPath.isEmpty() || !QFileInfo::exists(catalogDbPath))
        return out;

    const QString conn = QStringLiteral("morfphoto_faces_cat_%1").arg(++g_catalogRoSeq);
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(catalogDbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open()) {
            QSqlQuery pragma(db);
            pragma.exec(QStringLiteral("PRAGMA busy_timeout = 5000"));
            QSqlQuery q(db);
            const bool ran = q.exec(QStringLiteral(
                "SELECT f.id, f.path, f.size, f.mtime "
                "FROM files f JOIN folders d ON d.id = f.folder_id "
                "WHERE f.state = 'present' AND f.file_type IS NOT 'video' "
                "  AND d.enabled = 1 AND d.deleted_at IS NULL "
                "ORDER BY f.id"));
            if (ran) {
                if (ok) *ok = true;
                while (q.next()) {
                    out.push_back(FaceCatalogEntry{
                        q.value(0).toLongLong(),
                        q.value(1).toString(),
                        q.value(2).toLongLong(),
                        q.value(3).toLongLong(),
                    });
                }
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);
    return out;
}

bool lookupCatalogEntry(const QString& catalogDbPath, const QString& serverPath, FaceCatalogEntry* out) {
    if (catalogDbPath.isEmpty() || !QFileInfo::exists(catalogDbPath))
        return false;
    const QString conn = QStringLiteral("morfphoto_faces_cat1_%1").arg(++g_catalogRoSeq);
    bool found = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(catalogDbPath);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open()) {
            QSqlQuery pragma(db);
            pragma.exec(QStringLiteral("PRAGMA busy_timeout = 5000"));
            QSqlQuery q(db);
            q.prepare(QStringLiteral(
                "SELECT f.id, f.path, f.size, f.mtime "
                "FROM files f JOIN folders d ON d.id = f.folder_id "
                "WHERE f.path = ? AND f.state = 'present' AND f.file_type IS NOT 'video' "
                "  AND d.enabled = 1 AND d.deleted_at IS NULL"));
            q.addBindValue(serverPath);
            if (q.exec() && q.next()) {
                found = true;
                if (out) {
                    *out = FaceCatalogEntry{
                        q.value(0).toLongLong(),
                        q.value(1).toString(),
                        q.value(2).toLongLong(),
                        q.value(3).toLongLong(),
                    };
                }
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);
    return found;
}

int previewEdgeFor(int detectSize) {
    return detectSize > 1600 ? 2400 : 1600;
}

struct ForegroundGuard {
    std::atomic<int>& counter;
    explicit ForegroundGuard(std::atomic<int>& c) : counter(c) { counter.fetch_add(1, std::memory_order_acq_rel); }
    ~ForegroundGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
};

} // namespace

// When CLIP is enabled, let it finish warming before running face detection so
// they do not compete for NAS CPU/RAM and faces immediately get CLIP person_share.
// Disabled, idle, retrying, or errored CLIP never blocks face detection.
bool clipIsBusy(const QString& clipDir) {
    if (clipDir.isEmpty())
        return false;
    QFile f(QDir(clipDir).filePath(QStringLiteral("status.json")));
    if (!f.open(QIODevice::ReadOnly))
        return true; // CLIP enabled and still starting up
    const QJsonDocument doc = QJsonDocument::fromJson(f.read(4096));
    if (!doc.isObject())
        return false;
    const QString st = doc.object().value(QStringLiteral("state")).toString();
    return st == QLatin1String("starting") || st == QLatin1String("warming");
}

class FaceService::WorkerThread : public QThread {
public:
    explicit WorkerThread(FaceService* svc) : m_svc(svc) {}
protected:
    void run() override { m_svc->runLoop(); }
private:
    FaceService* m_svc;
};

FaceService::FaceService(FaceServiceConfig config, PreviewFn previewFn, IsIndexingFn isIndexingFn)
    : m_config(std::move(config)),
      m_previewFn(std::move(previewFn)),
      m_isIndexingFn(std::move(isIndexingFn)),
      m_modelVersion(faceModelVersion(m_config.recognizer, m_config.detectSize)),
      m_engine(std::make_unique<FaceOrtEngine>(m_config.facesDir, m_config.recognizer, m_config.threads)) {
    const QStringList promptPaths = {
        QDir(m_config.facesDir).filePath(QStringLiteral("face_prompts.f32")),
        QStringLiteral("/usr/local/share/morfphoto/face_prompts.f32"),
    };
    for (const QString& p : promptPaths) {
        if (faceLoadPrompts(p, &m_prompts))
            break;
    }
}

FaceService::~FaceService() {
    stop();
}

bool FaceService::start() {
    QString err;
    const QString dbPath = QDir(m_config.facesDir).filePath(QStringLiteral("faces.db"));
    if (!m_store.open(dbPath, m_modelVersion, &err)) {
        setState(QStringLiteral("error"), QStringLiteral("store_open"), err);
        return false;
    }
    m_stopping.store(false, std::memory_order_release);
    m_thread = std::make_unique<WorkerThread>(this);
    m_thread->start(QThread::LowPriority);
    return true;
}

void FaceService::stop() {
    m_stopping.store(true, std::memory_order_release);
    {
        QMutexLocker lock(&m_stateMutex);
        m_wake.wakeAll();
    }
    if (m_thread) {
        m_thread->wait(10000);
        m_thread.reset();
    }
    {
        QMutexLocker lock(&m_engineMutex);
        if (m_engine)
            m_engine->unload();
    }
    m_store.close();
}

void FaceService::setState(const QString& state, const QString& phase, const QString& lastError) {
    QMutexLocker lock(&m_stateMutex);
    m_state = state;
    m_phase = phase;
    m_lastError = lastError;
}

QJsonObject FaceService::statusJson() const {
    const FaceStoreStats st = m_store.stats();
    QMutexLocker lock(&m_stateMutex);
    QJsonObject o;
    o["state"] = m_state;
    o["enabled"] = true;
    o["phase"] = m_phase;
    o["model_version"] = m_modelVersion;
    o["recognizer"] = faceRecognizerName(m_config.recognizer);
    o["detect_size"] = m_config.detectSize;
    o["indexed"] = st.indexed;
    o["eligible"] = m_eligible;
    o["failed"] = m_failed;
    o["faces_found"] = st.facesFound;
    o["high_water"] = st.highWater;
    o["catalog_id"] = st.catalogId;
    o["has_person_share"] = !m_prompts.isEmpty() && !m_config.clipDir.isEmpty();
    o["has_eyes"] = false;
    if (!m_lastError.isEmpty())
        o["last_error"] = m_lastError;
    return o;
}

bool FaceService::isIndexing() const {
    QMutexLocker lock(&m_stateMutex);
    return m_state == QLatin1String("indexing");
}

QJsonObject FaceService::changesJson(qint64 sinceSeq, int limit) const {
    return m_store.changesSince(sinceSeq, limit);
}

bool FaceService::processPhoto(const FaceCatalogEntry& entry, QString* error) {
    const QByteArray raw = m_previewFn ? m_previewFn(entry.path, previewEdgeFor(m_config.detectSize)) : QByteArray{};
    if (raw.isEmpty()) {
        if (error) *error = QStringLiteral("preview unavailable");
        return false;
    }
    const QImage img = faceDecodePreview(raw, m_config.detectSize);
    if (img.isNull()) {
        if (error) *error = QStringLiteral("could not decode preview");
        return false;
    }

    const auto share = FaceStore::lookupClipPersonShare(m_config.clipDir, entry.photoId, m_prompts);

    QString companionPath;
    QVector<DetectedFace> faces;
    if (m_store.findCompanion(entry.path, img.width(), img.height(), &companionPath, &faces)) {
        return m_store.storePhoto(entry.photoId, entry.path, entry.size, entry.mtime,
                                  img.width(), img.height(), faces, share, companionPath,
                                  nullptr, error);
    }

    const bool tiled = m_config.detectSize > 1024;
    {
        QMutexLocker elock(&m_engineMutex);
        if (!m_engine->detectAndEmbed(img, tiled, &faces, error))
            return false;
    }

    return m_store.storePhoto(entry.photoId, entry.path, entry.size, entry.mtime,
                              img.width(), img.height(), faces, share, QString(),
                              nullptr, error);
}

QJsonObject FaceService::photoJson(const QString& serverPath, bool* found, QString* error) {
    if (found) *found = false;
    bool stored = false;
    QJsonObject existing = m_store.getPhoto(serverPath, &stored);
    if (stored && existing.value(QStringLiteral("model")).toString() == m_modelVersion) {
        if (found) *found = true;
        return existing;
    }

    FaceCatalogEntry entry;
    if (!lookupCatalogEntry(m_config.catalogDbPath, serverPath, &entry))
        return {};

    ForegroundGuard fg(m_foregroundActive);
    if (!processPhoto(entry, error))
        return {};

    return m_store.getPhoto(serverPath, found);
}

QByteArray FaceService::cropJpeg(const QString& serverPath, double x, double y, double w, double h,
                                 int size, QByteArray* etagOut) {
    ForegroundGuard fg(m_foregroundActive);
    const QByteArray raw = m_previewFn ? m_previewFn(serverPath, previewEdgeFor(m_config.detectSize)) : QByteArray{};
    if (raw.isEmpty())
        return {};
    const QByteArray jpeg = faceCropJpeg(raw, x, y, w, h, size);
    if (!jpeg.isEmpty() && etagOut) {
        const QByteArray digest = QCryptographicHash::hash(jpeg, QCryptographicHash::Sha256).toHex().left(16);
        *etagOut = QByteArray("\"") + digest + QByteArray("\"");
    }
    return jpeg;
}

bool FaceService::passCatalog() {
    bool ok = false;
    const QVector<FaceCatalogEntry> rows = readCatalogPhotos(m_config.catalogDbPath, &ok);
    if (!ok) {
        setState(QStringLiteral("starting"), QStringLiteral("waiting_catalog"));
        return false;
    }

    QSet<QString> present;
    present.reserve(rows.size());
    for (const auto& r : rows)
        present.insert(r.path);
    m_store.markDeleted(present);

    qint64 indexed = 0;
    qint64 failed = 0;
    QVector<FaceCatalogEntry> pending;
    m_store.diffCatalog(rows, &indexed, &failed, &pending);
    {
        QMutexLocker lock(&m_stateMutex);
        m_eligible = rows.size();
        m_failed = failed;
    }

    // Backfill CLIP person_share for any photos scanned before CLIP was available.
    if (!m_prompts.isEmpty() && !m_config.clipDir.isEmpty() && !clipIsBusy(m_config.clipDir)) {
        const auto missing = m_store.photosMissingPersonShare(256);
        for (const auto& item : missing) {
            if (m_stopping.load(std::memory_order_acquire))
                break;
            if (const auto share = FaceStore::lookupClipPersonShare(m_config.clipDir, item.second, m_prompts))
                m_store.updatePersonShare(item.first, *share);
        }
    }

    if (pending.isEmpty()) {
        setState(QStringLiteral("idle"), QStringLiteral("waiting"));
        return false;
    }

    if (clipIsBusy(m_config.clipDir)) {
        setState(QStringLiteral("paused"), QStringLiteral("waiting_clip"));
        return false;
    }

    // Verify ONNX runtime + models before chewing through the catalog.
    {
        QMutexLocker elock(&m_engineMutex);
        QString err;
        if (!m_engine->ensureLoaded(&err)) {
            setState(QStringLiteral("error"), QStringLiteral("model_load"), err);
            return false;
        }
    }

    setState(QStringLiteral("indexing"), QStringLiteral("backfill"));
    QElapsedTimer clipCheckTimer;
    clipCheckTimer.start();
    bool worked = false;
    for (const auto& entry : pending) {
        if (m_stopping.load(std::memory_order_acquire))
            break;
        if (m_foregroundActive.load(std::memory_order_acquire) > 0 ||
            (m_isIndexingFn && m_isIndexingFn())) {
            setState(QStringLiteral("paused"), QStringLiteral("paused"));
            return worked;
        }
        if (clipCheckTimer.elapsed() >= 5000) {
            clipCheckTimer.restart();
            if (clipIsBusy(m_config.clipDir)) {
                setState(QStringLiteral("paused"), QStringLiteral("waiting_clip"));
                return worked;
            }
        }
        QString err;
        if (processPhoto(entry, &err)) {
            worked = true;
        } else {
            m_store.recordFailure(entry.path, entry.size, entry.mtime, err);
            QMutexLocker lock(&m_stateMutex);
            ++m_failed;
        }
    }
    return worked;
}

void FaceService::runLoop() {
    QElapsedTimer idleTimer;
    idleTimer.start();

    while (!m_stopping.load(std::memory_order_acquire)) {
        const bool worked = passCatalog();
        if (worked) {
            idleTimer.restart();
            continue;
        }
        if (idleTimer.elapsed() >= kIdleUnloadMs) {
            QMutexLocker elock(&m_engineMutex);
            if (m_engine && m_engine->isLoaded())
                m_engine->unload();
        }
        QMutexLocker lock(&m_stateMutex);
        if (!m_stopping.load(std::memory_order_acquire))
            m_wake.wait(&m_stateMutex, kPollIntervalMs);
    }
}

} // namespace morfphoto
