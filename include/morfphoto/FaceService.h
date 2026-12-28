/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <QByteArray>
#include <QJsonObject>
#include <QMutex>
#include <QString>
#include <QThread>
#include <QVector>
#include <QWaitCondition>
#include "morfphoto/FaceOrt.h"
#include "morfphoto/FaceStore.h"

namespace morfphoto {

struct FaceServiceConfig {
    QString        facesDir;       // $MORFPHOTO_FACES_DIR (required to enable)
    QString        catalogDbPath;  // photos.db (opened read-only by worker)
    QString        clipDir;        // optional $MORFPHOTO_CLIP_DIR for person_share
    FaceRecognizer recognizer = FaceRecognizer::Sface;
    int            detectSize = 1024;
    int            threads    = 1;
};

// Background face indexing + on-demand query/crop service owned by PhotoModule.
// Runs in a single low-priority thread, yields to catalog indexing and foreground
// face requests, and unloads ONNX sessions after 60 s idle to keep NAS RAM low.
// True while the CLIP worker is starting or indexing photos.
bool clipIsBusy(const QString& clipDir);

class FaceService {
public:
    using PreviewFn    = std::function<QByteArray(const QString&, int)>;
    using IsIndexingFn = std::function<bool()>;

    FaceService(FaceServiceConfig config, PreviewFn previewFn, IsIndexingFn isIndexingFn);
    ~FaceService();

    FaceService(const FaceService&) = delete;
    FaceService& operator=(const FaceService&) = delete;

    bool start();
    void stop();

    QJsonObject statusJson() const;
    bool isIndexing() const;
    QJsonObject changesJson(qint64 sinceSeq, int limit) const;
    QJsonObject photoJson(const QString& serverPath, bool* found, QString* error);
    QByteArray  cropJpeg(const QString& serverPath, double x, double y, double w, double h,
                         int size, QByteArray* etagOut);

private:
    class WorkerThread;
    void runLoop();
    bool passCatalog();
    bool processPhoto(const FaceCatalogEntry& entry, QString* error);
    void setState(const QString& state, const QString& phase, const QString& lastError = {});

    FaceServiceConfig m_config;
    PreviewFn         m_previewFn;
    IsIndexingFn      m_isIndexingFn;
    QString           m_modelVersion;
    QVector<float>    m_prompts;

    FaceStore                      m_store;
    std::unique_ptr<FaceOrtEngine> m_engine;
    QMutex                         m_engineMutex; // guards m_engine only; never held with m_stateMutex

    mutable QMutex    m_stateMutex;
    QWaitCondition    m_wake;
    QString           m_state = QStringLiteral("starting");
    QString           m_phase = QStringLiteral("init");
    QString           m_lastError;
    qint64            m_eligible = 0;
    qint64            m_failed = 0;

    std::atomic<bool> m_stopping{false};
    std::atomic<int>  m_foregroundActive{0};
    std::unique_ptr<WorkerThread> m_thread;
};

} // namespace morfphoto
