/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/FaceDetect.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <QBuffer>
#include <QFile>
#include <QImageReader>

namespace morfphoto {

namespace {

constexpr std::array<std::pair<double, double>, 5> kArcFaceTemplate = {{
    {38.2946, 51.6963},
    {73.5318, 51.5014},
    {56.0252, 71.7366},
    {41.5493, 92.3655},
    {70.7299, 92.2041},
}};

constexpr std::array<int, 3> kStrides = {8, 16, 32};

inline std::array<float, 3> sampleBilinearRgb888(const QImage& rgb, double sx, double sy) {
    const int w = rgb.width();
    const int h = rgb.height();
    const double x = sx - 0.5;
    const double y = sy - 0.5;
    const double x0d = std::floor(x);
    const double y0d = std::floor(y);
    const float fx = static_cast<float>(x - x0d);
    const float fy = static_cast<float>(y - y0d);
    const int x0 = static_cast<int>(x0d);
    const int y0 = static_cast<int>(y0d);

    auto at = [&](int ix, int iy) -> const uchar* {
        const int cx = std::clamp(ix, 0, w - 1);
        const int cy = std::clamp(iy, 0, h - 1);
        return rgb.constScanLine(cy) + cx * 3;
    };

    const uchar* p00 = at(x0, y0);
    const uchar* p10 = at(x0 + 1, y0);
    const uchar* p01 = at(x0, y0 + 1);
    const uchar* p11 = at(x0 + 1, y0 + 1);
    std::array<float, 3> out{};
    for (int c = 0; c < 3; ++c) {
        const float top    = static_cast<float>(p00[c]) * (1.0f - fx) + static_cast<float>(p10[c]) * fx;
        const float bottom = static_cast<float>(p01[c]) * (1.0f - fx) + static_cast<float>(p11[c]) * fx;
        out[c] = top * (1.0f - fy) + bottom * fy;
    }
    return out;
}

} // namespace

std::optional<FaceSimilarity> FaceSimilarity::invert() const {
    const double d = a * a + b * b;
    if (d < 1e-12)
        return std::nullopt;
    const double ia = a / d;
    const double ib = -b / d;
    return FaceSimilarity{
        ia,
        ib,
        -(ia * tx - ib * ty),
        -(ib * tx + ia * ty),
    };
}

FaceLetterbox faceLetterboxFor(int w, int h) {
    const float scale = std::min(static_cast<float>(kFaceDetEdge) / static_cast<float>(w),
                                 static_cast<float>(kFaceDetEdge) / static_cast<float>(h));
    const int nw = std::clamp(static_cast<int>(std::lround(static_cast<double>(w) * scale)), 1, kFaceDetEdge);
    const int nh = std::clamp(static_cast<int>(std::lround(static_cast<double>(h) * scale)), 1, kFaceDetEdge);
    return FaceLetterbox{
        scale,
        (kFaceDetEdge - nw) / 2,
        (kFaceDetEdge - nh) / 2,
        nw,
        nh,
    };
}

QImage faceDecodePreview(const QByteArray& rawBytes, int maxEdge) {
    if (rawBytes.isEmpty())
        return {};
    QByteArray copy = rawBytes;
    QBuffer buf(&copy);
    buf.open(QIODevice::ReadOnly);
    QImageReader reader(&buf);
    reader.setAutoTransform(true);
    reader.setAllocationLimit(64); // 64 MiB cap protects low-RAM NAS
    QImage img = reader.read();
    if (img.isNull())
        return {};
    if (img.format() != QImage::Format_RGB888)
        img = img.convertToFormat(QImage::Format_RGB888);
    const int longEdge = std::max(img.width(), img.height());
    if (maxEdge > 0 && longEdge > maxEdge) {
        const double scale = static_cast<double>(maxEdge) / static_cast<double>(longEdge);
        const int nw = std::max(1, static_cast<int>(std::lround(img.width() * scale)));
        const int nh = std::max(1, static_cast<int>(std::lround(img.height() * scale)));
        img = img.scaled(nw, nh, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        if (img.format() != QImage::Format_RGB888)
            img = img.convertToFormat(QImage::Format_RGB888);
    }
    return img;
}

QVector<float> faceDetectorInput(const QImage& img, FaceLetterbox* lbOut) {
    const FaceLetterbox lb = faceLetterboxFor(img.width(), img.height());
    if (lbOut)
        *lbOut = lb;
    QImage small = img.scaled(lb.w, lb.h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    if (small.format() != QImage::Format_RGB888)
        small = small.convertToFormat(QImage::Format_RGB888);

    const int plane = kFaceDetEdge * kFaceDetEdge;
    QVector<float> out(3 * plane, 0.0f);
    float* bPlane = out.data();
    float* gPlane = out.data() + plane;
    float* rPlane = out.data() + 2 * plane;

    for (int y = 0; y < lb.h; ++y) {
        const uchar* row = small.constScanLine(y);
        const int dstRow = (y + lb.offY) * kFaceDetEdge + lb.offX;
        for (int x = 0; x < lb.w; ++x) {
            const int i = dstRow + x;
            rPlane[i] = static_cast<float>(row[x * 3 + 0]);
            gPlane[i] = static_cast<float>(row[x * 3 + 1]);
            bPlane[i] = static_cast<float>(row[x * 3 + 2]);
        }
    }
    return out;
}

QVector<FaceBox> faceDecodeOutputs(const FaceDetOutputs& out, const FaceLetterbox& lb,
                                   int imgW, int imgH, float minScore) {
    QVector<FaceBox> faces;
    if (imgW <= 0 || imgH <= 0 || lb.scale <= 0.0f)
        return faces;

    const float invW = 1.0f / (lb.scale * static_cast<float>(imgW));
    const float invH = 1.0f / (lb.scale * static_cast<float>(imgH));
    const float offX = static_cast<float>(lb.offX);
    const float offY = static_cast<float>(lb.offY);

    for (int level = 0; level < 3; ++level) {
        const int stride = kStrides[level];
        const int cols = kFaceDetEdge / stride;
        const size_t n = static_cast<size_t>(cols) * static_cast<size_t>(cols);
        if (!out.cls[level] || !out.obj[level] || !out.bbox[level] || !out.kps[level] ||
            out.clsLen[level] < n || out.objLen[level] < n ||
            out.bboxLen[level] < 4 * n || out.kpsLen[level] < 10 * n) {
            return {};
        }
        const float s = static_cast<float>(stride);
        for (size_t idx = 0; idx < n; ++idx) {
            const float cls = std::clamp(out.cls[level][idx], 0.0f, 1.0f);
            const float obj = std::clamp(out.obj[level][idx], 0.0f, 1.0f);
            const float score = std::sqrt(cls * obj);
            if (score < minScore)
                continue;
            const float r = static_cast<float>(idx / static_cast<size_t>(cols));
            const float c = static_cast<float>(idx % static_cast<size_t>(cols));
            const float* b = out.bbox[level] + idx * 4;
            const float cx = (c + b[0]) * s;
            const float cy = (r + b[1]) * s;
            const float bw = std::exp(b[2]) * s;
            const float bh = std::exp(b[3]) * s;

            const float x0 = (cx - bw * 0.5f - offX) * invW;
            const float y0 = (cy - bh * 0.5f - offY) * invH;
            const float x1 = (cx + bw * 0.5f - offX) * invW;
            const float y1 = (cy + bh * 0.5f - offY) * invH;

            FaceBox f;
            f.x = x0;
            f.y = y0;
            f.w = x1 - x0;
            f.h = y1 - y0;
            f.score = score;
            const float* k = out.kps[level] + idx * 10;
            for (int j = 0; j < 5; ++j) {
                f.lm[j] = {
                    ((k[2 * j] + c) * s - offX) * invW,
                    ((k[2 * j + 1] + r) * s - offY) * invH,
                };
            }
            faces.push_back(f);
        }
    }
    return faces;
}

float faceIou(const FaceBox& a, const FaceBox& b) {
    const float iw = std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x));
    const float ih = std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
    const float inter = iw * ih;
    const float uni = a.w * a.h + b.w * b.h - inter;
    return uni <= 0.0f ? 0.0f : inter / uni;
}

QVector<FaceBox> faceNms(QVector<FaceBox> faces) {
    std::sort(faces.begin(), faces.end(), [](const FaceBox& a, const FaceBox& b) {
        return a.score > b.score;
    });
    QVector<FaceBox> kept;
    kept.reserve(faces.size());
    for (const auto& f : faces) {
        bool overlap = false;
        for (const auto& k : kept) {
            if (faceIou(k, f) >= kFaceNmsIou) {
                overlap = true;
                break;
            }
        }
        if (!overlap)
            kept.push_back(f);
    }
    return kept;
}

float faceEyeDistancePx(const FaceBox& f, int imgW, int imgH) {
    const float dx = (f.lm[1].x - f.lm[0].x) * static_cast<float>(imgW);
    const float dy = (f.lm[1].y - f.lm[0].y) * static_cast<float>(imgH);
    return std::hypot(dx, dy);
}

bool faceValid(const FaceBox& f, int imgW, int imgH) {
    const float w = f.w * static_cast<float>(imgW);
    const float h = f.h * static_cast<float>(imgH);
    if (!std::isfinite(w) || !std::isfinite(h) || w < kFaceMinBoxPx || h < kFaceMinBoxPx)
        return false;
    const float aspect = w / h;
    if (aspect < kFaceMinAspect || aspect > kFaceMaxAspect)
        return false;
    return faceEyeDistancePx(f, imgW, imgH) >= kFaceMinEyeFraction * w;
}

QVector<FaceBox> faceFromOutputs(const FaceDetOutputs& out, const FaceLetterbox& lb,
                                 int imgW, int imgH) {
    const QVector<FaceBox> suppressed = faceNms(faceDecodeOutputs(out, lb, imgW, imgH, kFaceDetScore));
    QVector<FaceBox> result;
    result.reserve(suppressed.size());
    for (FaceBox f : suppressed) {
        if (!faceValid(f, imgW, imgH))
            continue;
        const float x1 = std::min(1.0f, f.x + f.w);
        const float y1 = std::min(1.0f, f.y + f.h);
        f.x = std::max(0.0f, f.x);
        f.y = std::max(0.0f, f.y);
        f.w = x1 - f.x;
        f.h = y1 - f.y;
        if (f.w > 0.0f && f.h > 0.0f)
            result.push_back(f);
    }
    return result;
}

float faceFrontalScore(const FaceBox& f) {
    const FacePoint re = f.lm[0];
    const FacePoint le = f.lm[1];
    const FacePoint nose = f.lm[2];
    const float eyeDist = std::hypot(le.x - re.x, le.y - re.y);
    if (eyeDist <= 1e-6f)
        return 0.0f;
    const float mid = (re.x + le.x) * 0.5f;
    return std::clamp(1.0f - 1.35f * std::abs(nose.x - mid) / eyeDist, 0.0f, 1.0f);
}

float faceRollDegrees(const FaceBox& f, int imgW, int imgH) {
    const float dx = (f.lm[1].x - f.lm[0].x) * static_cast<float>(imgW);
    const float dy = (f.lm[1].y - f.lm[0].y) * static_cast<float>(imgH);
    constexpr float kRadToDeg = 57.29577951308232f;
    return std::abs(std::atan2(dy, dx) * kRadToDeg);
}

QVector<QRect> faceTileRects(int w, int h, int overlap) {
    QVector<QRect> out;
    if (w <= kFaceDetEdge && h <= kFaceDetEdge)
        return out;
    auto starts = [&](int len) -> QVector<int> {
        if (len <= kFaceDetEdge)
            return {0};
        const int step = kFaceDetEdge - overlap;
        const int n = (len - kFaceDetEdge + step - 1) / step + 1;
        QVector<int> s;
        s.reserve(n);
        for (int i = 0; i < n; ++i)
            s.push_back(i == n - 1 ? len - kFaceDetEdge : i * step);
        return s;
    };
    const QVector<int> xs = starts(w);
    const QVector<int> ys = starts(h);
    const int tw = std::min(kFaceDetEdge, w);
    const int th = std::min(kFaceDetEdge, h);
    for (int y : ys) {
        for (int x : xs)
            out.push_back(QRect(x, y, tw, th));
    }
    return out;
}

std::optional<FaceBox> faceFromTile(const FaceBox& f, const QRect& tile, int imgW, int imgH) {
    const int tx = tile.x();
    const int ty = tile.y();
    const int tw = tile.width();
    const int th = tile.height();
    const float x0 = f.x * static_cast<float>(tw);
    const float y0 = f.y * static_cast<float>(th);
    const float x1 = (f.x + f.w) * static_cast<float>(tw);
    const float y1 = (f.y + f.h) * static_cast<float>(th);
    const bool cut =
        (tx > 0 && x0 < kFaceTileEdgeMargin) ||
        (ty > 0 && y0 < kFaceTileEdgeMargin) ||
        (tx + tw < imgW && x1 > static_cast<float>(tw) - kFaceTileEdgeMargin) ||
        (ty + th < imgH && y1 > static_cast<float>(th) - kFaceTileEdgeMargin);
    if (cut)
        return std::nullopt;

    FaceBox g;
    g.x = (static_cast<float>(tx) + f.x * static_cast<float>(tw)) / static_cast<float>(imgW);
    g.y = (static_cast<float>(ty) + f.y * static_cast<float>(th)) / static_cast<float>(imgH);
    g.w = f.w * static_cast<float>(tw) / static_cast<float>(imgW);
    g.h = f.h * static_cast<float>(th) / static_cast<float>(imgH);
    g.score = f.score;
    for (int i = 0; i < 5; ++i) {
        g.lm[i] = {
            (static_cast<float>(tx) + f.lm[i].x * static_cast<float>(tw)) / static_cast<float>(imgW),
            (static_cast<float>(ty) + f.lm[i].y * static_cast<float>(th)) / static_cast<float>(imgH),
        };
    }
    return g;
}

std::optional<FaceSimilarity> faceFitSimilarity(const std::array<std::pair<double, double>, 5>& src,
                                                const std::array<std::pair<double, double>, 5>& dst) {
    double sx = 0.0, sy = 0.0, dx = 0.0, dy = 0.0;
    for (int i = 0; i < 5; ++i) {
        sx += src[i].first;
        sy += src[i].second;
        dx += dst[i].first;
        dy += dst[i].second;
    }
    sx /= 5.0; sy /= 5.0; dx /= 5.0; dy /= 5.0;
    double numA = 0.0, numB = 0.0, den = 0.0;
    for (int i = 0; i < 5; ++i) {
        const double px = src[i].first - sx;
        const double py = src[i].second - sy;
        const double qx = dst[i].first - dx;
        const double qy = dst[i].second - dy;
        numA += px * qx + py * qy;
        numB += px * qy - py * qx;
        den  += px * px + py * py;
    }
    if (den < 1e-12)
        return std::nullopt;
    const double a = numA / den;
    const double b = numB / den;
    return FaceSimilarity{a, b, dx - (a * sx - b * sy), dy - (b * sx + a * sy)};
}

QVector<float> faceEmbeddingInput(const QImage& img, const FaceBox& f, bool* alignedOut) {
    const QImage rgb = img.format() == QImage::Format_RGB888
        ? img : img.convertToFormat(QImage::Format_RGB888);
    const double iw = static_cast<double>(rgb.width());
    const double ih = static_cast<double>(rgb.height());
    const double boxW = static_cast<double>(f.w) * iw;

    bool landmarksOk = true;
    for (const auto& p : f.lm) {
        if (p.x < 0.0f || p.x > 1.0f || p.y < 0.0f || p.y > 1.0f) {
            landmarksOk = false;
            break;
        }
    }
    const bool aligned = landmarksOk &&
        static_cast<double>(faceEyeDistancePx(f, rgb.width(), rgb.height())) >=
            static_cast<double>(kFaceAlignMinEyeFraction) * boxW;

    std::optional<FaceSimilarity> toSrc;
    if (aligned) {
        std::array<std::pair<double, double>, 5> src{};
        for (int i = 0; i < 5; ++i)
            src[i] = {static_cast<double>(f.lm[i].x) * iw, static_cast<double>(f.lm[i].y) * ih};
        if (const auto fit = faceFitSimilarity(src, kArcFaceTemplate))
            toSrc = fit->invert();
    }

    if (alignedOut)
        *alignedOut = toSrc.has_value();

    const int plane = kFaceEmbedEdge * kFaceEmbedEdge;
    QVector<float> out(3 * plane, 0.0f);
    float* bPlane = out.data();
    float* gPlane = out.data() + plane;
    float* rPlane = out.data() + 2 * plane;

    const double bx = static_cast<double>(f.x) * iw;
    const double by = static_cast<double>(f.y) * ih;
    const double bh = static_cast<double>(f.h) * ih;
    constexpr double kMargin = 0.10;
    const double cx0 = bx - boxW * kMargin;
    const double cy0 = by - bh * kMargin;
    const double cw  = boxW * (1.0 + 2.0 * kMargin);
    const double ch  = bh * (1.0 + 2.0 * kMargin);

    for (int v = 0; v < kFaceEmbedEdge; ++v) {
        const double py = static_cast<double>(v) + 0.5;
        for (int u = 0; u < kFaceEmbedEdge; ++u) {
            const double px = static_cast<double>(u) + 0.5;
            double sx = 0.0, sy = 0.0;
            if (toSrc) {
                std::tie(sx, sy) = toSrc->apply(px, py);
            } else {
                sx = cx0 + px / static_cast<double>(kFaceEmbedEdge) * cw;
                sy = cy0 + py / static_cast<double>(kFaceEmbedEdge) * ch;
            }
            const auto sample = sampleBilinearRgb888(rgb, sx, sy);
            const int i = v * kFaceEmbedEdge + u;
            bPlane[i] = sample[2];
            gPlane[i] = sample[1];
            rPlane[i] = sample[0];
        }
    }
    return out;
}

QVector<float> faceArcfaceInput(const QVector<float>& bgr0to255) {
    const int plane = kFaceEmbedEdge * kFaceEmbedEdge;
    if (bgr0to255.size() != 3 * plane)
        return {};
    QVector<float> out(3 * plane);
    for (int c = 0; c < 3; ++c) {
        const float* src = bgr0to255.constData() + (2 - c) * plane;
        float* dst = out.data() + c * plane;
        for (int i = 0; i < plane; ++i)
            dst[i] = (src[i] - 127.5f) / 127.5f;
    }
    return out;
}

bool faceL2Normalise(float* data, int dims, float* rawNormOut) {
    if (!data || dims <= 0)
        return false;
    double sum = 0.0;
    for (int i = 0; i < dims; ++i)
        sum += static_cast<double>(data[i]) * static_cast<double>(data[i]);
    const float norm = static_cast<float>(std::sqrt(sum));
    if (rawNormOut)
        *rawNormOut = norm;
    if (!std::isfinite(norm) || norm < 1e-9f)
        return false;
    for (int i = 0; i < dims; ++i)
        data[i] /= norm;
    return true;
}

float faceCosine(const float* a, const float* b, int dims) {
    double sum = 0.0;
    for (int i = 0; i < dims; ++i)
        sum += static_cast<double>(a[i]) * static_cast<double>(b[i]);
    return static_cast<float>(sum);
}

QByteArray faceCropJpeg(const QByteArray& rawBytes, double x, double y, double w, double h, int size) {
    if (rawBytes.isEmpty())
        return {};
    const int edge = std::clamp(size, 32, 512);
    QByteArray copy = rawBytes;
    QBuffer inBuf(&copy);
    inBuf.open(QIODevice::ReadOnly);
    QImageReader reader(&inBuf);
    reader.setAutoTransform(true);
    reader.setAllocationLimit(64);
    QImage img = reader.read();
    if (img.isNull())
        return {};

    const double iw = static_cast<double>(img.width());
    const double ih = static_cast<double>(img.height());
    const double cx = (x + w * 0.5) * iw;
    const double cy = (y + h * 0.5) * ih;
    double side = std::max(w * iw, h * ih) * 1.5;
    side = std::clamp(side, 16.0, std::min(iw, ih));
    const double x0 = std::clamp(cx - side * 0.5, 0.0, iw - side);
    const double y0 = std::clamp(cy - side * 0.5, 0.0, ih - side);

    const int rx = static_cast<int>(std::lround(x0));
    const int ry = static_cast<int>(std::lround(y0));
    const int rw = std::clamp(static_cast<int>(std::lround(side)), 1, img.width() - rx);
    const int rh = std::clamp(static_cast<int>(std::lround(side)), 1, img.height() - ry);

    const QImage cropped = img.copy(rx, ry, rw, rh)
                              .scaled(edge, edge, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    QByteArray out;
    QBuffer outBuf(&out);
    outBuf.open(QIODevice::WriteOnly);
    if (!cropped.save(&outBuf, "JPEG", 88))
        return {};
    return out;
}

bool faceLoadPrompts(const QString& path, QVector<float>* out) {
    if (!out)
        return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray raw = f.readAll();
    const qsizetype expected = static_cast<qsizetype>(kClipTotalPrompts) * kClipDims * sizeof(float);
    if (raw.size() != expected)
        return false;
    out->resize(kClipTotalPrompts * kClipDims);
    std::memcpy(out->data(), raw.constData(), static_cast<size_t>(expected));
    return true;
}

std::optional<float> facePersonShare(const float* clipVec, int dims, const QVector<float>& prompts) {
    if (!clipVec || dims != kClipDims || prompts.size() != kClipTotalPrompts * kClipDims)
        return std::nullopt;
    std::array<float, kClipTotalPrompts> logits{};
    float top = -std::numeric_limits<float>::infinity();
    for (int i = 0; i < kClipTotalPrompts; ++i) {
        logits[i] = kClipLogitScale * faceCosine(clipVec, prompts.constData() + i * kClipDims, kClipDims);
        if (logits[i] > top)
            top = logits[i];
    }
    double peopleSum = 0.0;
    double totalSum = 0.0;
    for (int i = 0; i < kClipTotalPrompts; ++i) {
        const double w = std::exp(static_cast<double>(logits[i] - top));
        totalSum += w;
        if (i < kClipPeoplePrompts)
            peopleSum += w;
    }
    if (totalSum <= 0.0 || !std::isfinite(totalSum))
        return std::nullopt;
    return static_cast<float>(peopleSum / totalSum);
}

} // namespace morfphoto
