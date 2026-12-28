/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <memory>
#include <QImage>
#include <QString>
#include <QVector>
#include "morfphoto/FaceDetect.h"

namespace morfphoto {

enum class FaceRecognizer {
    Sface,
    Arcface,
};

QString        faceRecognizerName(FaceRecognizer r);
bool           faceParseRecognizer(const QString& raw, FaceRecognizer* out);
bool           faceParseDetectSize(const QString& raw, int* out);
QString        faceModelVersion(FaceRecognizer r, int detectSize);
int            faceEmbeddingDims(FaceRecognizer r);

// SHA-256 verification helper exposed for tests.
bool           faceVerifyFileSha256(const QString& path, const QByteArray& expectedHex, QString* error = nullptr);

// Dynamically loads libonnxruntime via QLibrary, verifies pinned model SHA-256s,
// runs YuNet + SFace/ArcFace with low-RAM session options (no mem pattern, no CPU arena),
// and supports explicit unload() when idle so NAS memory returns to the OS.
class FaceOrtEngine {
public:
    FaceOrtEngine(QString modelRoot, FaceRecognizer recognizer, int threads);
    ~FaceOrtEngine();

    FaceOrtEngine(const FaceOrtEngine&) = delete;
    FaceOrtEngine& operator=(const FaceOrtEngine&) = delete;

    bool ensureLoaded(QString* error = nullptr);
    void unload();
    bool isLoaded() const;

    bool detectAndEmbed(const QImage& img, bool tiled, QVector<DetectedFace>* out, QString* error = nullptr);

    FaceRecognizer recognizer() const { return m_recognizer; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    QString        m_modelRoot;
    FaceRecognizer m_recognizer;
    int            m_threads;
};

} // namespace morfphoto
