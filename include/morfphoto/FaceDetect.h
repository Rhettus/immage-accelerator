/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <array>
#include <optional>
#include <QByteArray>
#include <QImage>
#include <QRect>
#include <QString>
#include <QVector>

namespace morfphoto {

// Exact constants matching Immage's faces_detect.rs and faces_doubt.rs.
inline constexpr int   kFaceDetEdge             = 640;
inline constexpr float kFaceDetScore            = 0.65f;
inline constexpr float kFaceNmsIou              = 0.30f;
inline constexpr float kFaceMinBoxPx            = 16.0f;
inline constexpr float kFaceMinAspect           = 0.30f;
inline constexpr float kFaceMaxAspect           = 1.90f;
inline constexpr float kFaceMinEyeFraction      = 0.07f;
inline constexpr float kFaceAlignMinEyeFraction = 0.12f;
inline constexpr int   kFaceEmbedEdge           = 112;
inline constexpr int   kFaceSfaceDims           = 128;
inline constexpr int   kFaceArcfaceDims         = 512;
inline constexpr int   kFaceTileOverlap         = 160;
inline constexpr float kFaceTileEdgeMargin      = 2.0f;

inline constexpr int   kClipDims                = 512;
inline constexpr int   kClipPeoplePrompts       = 8;
inline constexpr int   kClipTotalPrompts        = 18;
inline constexpr float kClipLogitScale          = 100.0f;

struct FacePoint {
    float x = 0.0f;
    float y = 0.0f;
};

// A detected face; every coordinate is normalised to the picture (0..1, top-left origin).
struct FaceBox {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float score = 0.0f;
    // right eye, left eye, nose, right mouth corner, left mouth corner
    std::array<FacePoint, 5> lm{};
};

struct FaceLetterbox {
    float scale = 1.0f;
    int   offX  = 0;
    int   offY  = 0;
    int   w     = 0;
    int   h     = 0;
};

struct FaceDetOutputs {
    std::array<const float*, 3> cls{};
    std::array<size_t, 3>       clsLen{};
    std::array<const float*, 3> obj{};
    std::array<size_t, 3>       objLen{};
    std::array<const float*, 3> bbox{};
    std::array<size_t, 3>       bboxLen{};
    std::array<const float*, 3> kps{};
    std::array<size_t, 3>       kpsLen{};
};

struct FaceSimilarity {
    double a  = 1.0;
    double b  = 0.0;
    double tx = 0.0;
    double ty = 0.0;

    std::pair<double, double> apply(double px, double py) const {
        return {a * px - b * py + tx, b * px + a * py + ty};
    }
    std::optional<FaceSimilarity> invert() const;
};

struct DetectedFace {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float score = 0.0f;
    std::array<float, 10> lm{};
    float frontal = 0.0f;
    float roll = 0.0f;
    bool  aligned = false;
    std::optional<float> strength; // pre-normalisation L2 norm (SFace only)
    QByteArray emb;                // little-endian float32 unit vector
};

FaceLetterbox faceLetterboxFor(int w, int h);
QImage        faceDecodePreview(const QByteArray& rawBytes, int maxEdge);
QVector<float> faceDetectorInput(const QImage& img, FaceLetterbox* lbOut);
QVector<FaceBox> faceDecodeOutputs(const FaceDetOutputs& out, const FaceLetterbox& lb,
                                   int imgW, int imgH, float minScore = kFaceDetScore);
float         faceIou(const FaceBox& a, const FaceBox& b);
QVector<FaceBox> faceNms(QVector<FaceBox> faces);
float         faceEyeDistancePx(const FaceBox& f, int imgW, int imgH);
bool          faceValid(const FaceBox& f, int imgW, int imgH);
QVector<FaceBox> faceFromOutputs(const FaceDetOutputs& out, const FaceLetterbox& lb,
                                 int imgW, int imgH);
float         faceFrontalScore(const FaceBox& f);
float         faceRollDegrees(const FaceBox& f, int imgW, int imgH);

QVector<QRect> faceTileRects(int w, int h, int overlap = kFaceTileOverlap);
std::optional<FaceBox> faceFromTile(const FaceBox& f, const QRect& tile, int imgW, int imgH);

std::optional<FaceSimilarity> faceFitSimilarity(const std::array<std::pair<double, double>, 5>& src,
                                                const std::array<std::pair<double, double>, 5>& dst);
QVector<float> faceEmbeddingInput(const QImage& img, const FaceBox& f, bool* alignedOut);
QVector<float> faceArcfaceInput(const QVector<float>& bgr0to255);
bool          faceL2Normalise(float* data, int dims, float* rawNormOut = nullptr);
float         faceCosine(const float* a, const float* b, int dims);

QByteArray    faceCropJpeg(const QByteArray& rawBytes, double x, double y, double w, double h, int size);

// CLIP person_share (faces_doubt.rs): loads 18 x 512 little-endian float32 prompts.
bool          faceLoadPrompts(const QString& path, QVector<float>* out);
std::optional<float> facePersonShare(const float* clipVec, int dims, const QVector<float>& prompts);

} // namespace morfphoto
