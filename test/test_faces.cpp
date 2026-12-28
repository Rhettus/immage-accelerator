/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <cmath>
#include <cstring>
#include <iostream>
#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QThread>

#include "morfphoto/FaceDetect.h"
#include "morfphoto/FaceOrt.h"
#include "morfphoto/FaceStore.h"

using namespace morfphoto;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "FAIL [" << __LINE__ << "]: " << (msg) << std::endl;      \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

FaceBox makeFace(float x, float y, float w, float h, float score) {
    FaceBox f;
    f.x = x; f.y = y; f.w = w; f.h = h; f.score = score;
    const float mx = x + w * 0.5f;
    const float my = y + h * 0.4f;
    f.lm = {{
        {mx - w * 0.2f, my},
        {mx + w * 0.2f, my},
        {mx, y + h * 0.6f},
        {mx - w * 0.15f, y + h * 0.8f},
        {mx + w * 0.15f, y + h * 0.8f},
    }};
    return f;
}

void testLetterboxAndDetectorInput() {
    const FaceLetterbox lb = faceLetterboxFor(1024, 512);
    CHECK(lb.w == 640 && lb.h == 320 && lb.offX == 0 && lb.offY == 160, "landscape letterbox");
    CHECK(std::abs(lb.scale - 0.625f) < 1e-6f, "letterbox scale");

    const FaceLetterbox tall = faceLetterboxFor(300, 600);
    CHECK(tall.w == 320 && tall.h == 640 && tall.offX == 160 && tall.offY == 0, "portrait letterbox");

    QImage img(64, 32, QImage::Format_RGB888);
    img.fill(QColor(10, 20, 30));
    FaceLetterbox outLb;
    const QVector<float> t = faceDetectorInput(img, &outLb);
    CHECK(t.size() == 3 * 640 * 640, "detector tensor size");
    CHECK(outLb.offY == 160, "detector letterbox offY");
    CHECK(t[0] == 0.0f, "letterbox zero padding");
    const int center = 320 * 640 + 320;
    CHECK(std::abs(t[center] - 30.0f) < 1e-3f &&
          std::abs(t[640 * 640 + center] - 20.0f) < 1e-3f &&
          std::abs(t[2 * 640 * 640 + center] - 10.0f) < 1e-3f,
          "detector BGR plane order 0..255");
}

void testDecodeNmsAndValidity() {
    const std::array<size_t, 3> sizes = {6400, 1600, 400};
    std::array<QVector<float>, 3> cls, obj, bbox, kps;
    for (int l = 0; l < 3; ++l) {
        cls[l].fill(0.0f, static_cast<qsizetype>(sizes[l]));
        obj[l].fill(0.0f, static_cast<qsizetype>(sizes[l]));
        bbox[l].fill(0.0f, static_cast<qsizetype>(sizes[l] * 4));
        kps[l].fill(0.0f, static_cast<qsizetype>(sizes[l] * 10));
    }
    // stride 16, row 10, col 20
    const int idx = 10 * 40 + 20;
    cls[1][idx] = 0.9f;
    obj[1][idx] = 0.9f;
    bbox[1][idx * 4 + 0] = 0.5f;
    bbox[1][idx * 4 + 1] = 0.5f;
    bbox[1][idx * 4 + 2] = std::log(4.0f);
    bbox[1][idx * 4 + 3] = std::log(4.0f);
    const float k[10] = {-1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, -0.5f, 2.0f, 0.5f, 2.0f};
    for (int j = 0; j < 10; ++j)
        kps[1][idx * 10 + j] = k[j];

    FaceDetOutputs det;
    for (int l = 0; l < 3; ++l) {
        det.cls[l] = cls[l].constData(); det.clsLen[l] = sizes[l];
        det.obj[l] = obj[l].constData(); det.objLen[l] = sizes[l];
        det.bbox[l] = bbox[l].constData(); det.bboxLen[l] = sizes[l] * 4;
        det.kps[l] = kps[l].constData(); det.kpsLen[l] = sizes[l] * 10;
    }
    const FaceLetterbox lb = faceLetterboxFor(1280, 1280);
    const QVector<FaceBox> faces = faceDecodeOutputs(det, lb, 1280, 1280, kFaceDetScore);
    CHECK(faces.size() == 1, "decoded 1 face");
    if (faces.size() == 1) {
        const FaceBox& f = faces[0];
        CHECK(std::abs(f.x - 592.0f / 1280.0f) < 1e-5f && std::abs(f.w - 128.0f / 1280.0f) < 1e-5f, "decoded x/w");
        CHECK(std::abs(f.y - 272.0f / 1280.0f) < 1e-5f && std::abs(f.h - 128.0f / 1280.0f) < 1e-5f, "decoded y/h");
        CHECK(std::abs(f.score - 0.9f) < 1e-6f, "decoded score");
    }

    const FaceBox a = makeFace(0.1f, 0.1f, 0.2f, 0.2f, 0.9f);
    const FaceBox b = makeFace(0.11f, 0.11f, 0.2f, 0.2f, 0.8f);
    const FaceBox c = makeFace(0.6f, 0.6f, 0.2f, 0.2f, 0.7f);
    const QVector<FaceBox> kept = faceNms({b, c, a});
    CHECK(kept.size() == 2 && kept[0].score == 0.9f && kept[1].score == 0.7f, "nms keeps best non-overlapping");

    const FaceBox ok = makeFace(0.4f, 0.4f, 0.1f, 0.12f, 0.9f);
    CHECK(faceValid(ok, 1000, 1000), "valid face passes");
    CHECK(!faceValid(ok, 100, 100), "10px box rejected");
}

void testTilesPoseAndAlignment() {
    CHECK(faceTileRects(640, 480, 160).isEmpty(), "small image has no tiles");
    const QVector<QRect> tiles = faceTileRects(1600, 1067, 160);
    CHECK(tiles.size() == 6, "1600x1067 has 6 tiles");

    FaceBox tf = makeFace(0.5f, 0.5f, 0.1f, 0.1f, 0.9f);
    const auto mapped = faceFromTile(tf, QRect(320, 160, 640, 640), 1600, 1000);
    CHECK(mapped.has_value() && std::abs(mapped->x - 640.0f / 1600.0f) < 1e-6f, "tile map back");
    FaceBox cut = tf;
    cut.x = 0.0f;
    CHECK(!faceFromTile(cut, QRect(320, 160, 640, 640), 1600, 1000).has_value(), "inner edge cut dropped");
    CHECK(faceFromTile(cut, QRect(0, 160, 640, 640), 1600, 1000).has_value(), "outer edge kept");

    const FaceBox f = makeFace(0.4f, 0.4f, 0.2f, 0.2f, 0.9f);
    CHECK(std::abs(faceFrontalScore(f) - 1.0f) < 1e-6f, "frontal score 1");
    CHECK(faceRollDegrees(f, 1000, 1000) < 1e-3f, "level roll 0");

    // ArcFace channel swap + scaling
    const int plane = kFaceEmbedEdge * kFaceEmbedEdge;
    QVector<float> bgr(3 * plane, 0.0f);
    bgr[0] = 255.0f;         // B
    bgr[plane] = 127.5f;     // G
    bgr[2 * plane] = 0.0f;   // R
    const QVector<float> af = faceArcfaceInput(bgr);
    CHECK(std::abs(af[0] - (-1.0f)) < 1e-5f &&
          std::abs(af[plane] - 0.0f) < 1e-5f &&
          std::abs(af[2 * plane] - 1.0f) < 1e-5f,
          "arcface RGB (v-127.5)/127.5");
}

void testPersonShareAndCrop() {
    QVector<float> prompts(kClipTotalPrompts * kClipDims, 0.0f);
    prompts[0 * kClipDims + 0] = 1.0f;   // people prompt 0 along axis 0
    prompts[10 * kClipDims + 1] = 1.0f;  // other prompt 10 along axis 1

    QVector<float> personVec(kClipDims, 0.0f);
    personVec[0] = 1.0f;
    const auto ps1 = facePersonShare(personVec.constData(), kClipDims, prompts);
    CHECK(ps1.has_value() && *ps1 > 0.99f, "person vector gives high person_share");

    QVector<float> foodVec(kClipDims, 0.0f);
    foodVec[1] = 1.0f;
    const auto ps2 = facePersonShare(foodVec.constData(), kClipDims, prompts);
    CHECK(ps2.has_value() && *ps2 < 0.01f, "non-person vector gives low person_share");

    // JPEG crop round trip
    QImage img(400, 300, QImage::Format_RGB888);
    img.fill(QColor(80, 120, 160));
    QByteArray jpg;
    QBuffer buf(&jpg);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "JPEG", 90);
    const QByteArray crop = faceCropJpeg(jpg, 0.3, 0.2, 0.2, 0.3, 128);
    CHECK(!crop.isEmpty(), "crop jpeg produced");
    const QImage decoded = faceDecodePreview(crop, 0);
    CHECK(decoded.width() == 128 && decoded.height() == 128, "crop jpeg dimensions 128x128");
}

void testFaceStoreDeltaAndCompanion() {
    QTemporaryDir tmp;
    CHECK(tmp.isValid(), "temp dir");
    const QString dbPath = tmp.filePath(QStringLiteral("faces.db"));
    const QString model = faceModelVersion(FaceRecognizer::Sface, 1024);
    CHECK(model == QStringLiteral("yunet-2023mar+sface-2021dec"), "sface 1024 version tag");
    CHECK(faceModelVersion(FaceRecognizer::Sface, 1600) == QStringLiteral("yunet-2023mar+sface-2021dec+d1600"),
          "sface 1600 version tag");

    FaceStore store;
    QString err;
    CHECK(store.open(dbPath, model, &err), "open FaceStore");

    DetectedFace df;
    df.x = 0.2f; df.y = 0.2f; df.w = 0.3f; df.h = 0.3f; df.score = 0.92f;
    df.frontal = 0.95f; df.roll = 1.5f; df.aligned = true; df.strength = 8.4f;
    QVector<float> emb(kFaceSfaceDims, 0.0f);
    emb[0] = 1.0f;
    df.emb = QByteArray(reinterpret_cast<const char*>(emb.constData()), kFaceSfaceDims * 4);

    qint64 seq1 = 0;
    CHECK(store.storePhoto(1, QStringLiteral("/photos/a/IMG_001.ORF"), 1000, 1700000000,
                           1024, 768, {df}, 0.85f, QString(), &seq1, &err),
          "store primary RAW");
    CHECK(seq1 == 1, "first seq is 1");

    // Companion lookup for IMG_001.JPG with same aspect
    QString compPath;
    QVector<DetectedFace> compFaces;
    CHECK(store.findCompanion(QStringLiteral("/photos/a/IMG_001.JPG"), 1024, 768, &compPath, &compFaces),
          "find RAW+JPG companion");
    CHECK(compPath == QStringLiteral("/photos/a/IMG_001.ORF") && compFaces.size() == 1,
          "companion copies face");

    qint64 seq2 = 0;
    CHECK(store.storePhoto(2, QStringLiteral("/photos/a/IMG_001.JPG"), 500, 1700000000,
                           1024, 768, compFaces, 0.85f, compPath, &seq2, &err),
          "store companion JPG");
    CHECK(seq2 == 2, "second seq is 2");

    // Delta feed
    const QJsonObject page1 = store.changesSince(0, 1);
    CHECK(page1["has_more"].toBool() == true, "page1 has_more");
    CHECK(page1["items"].toArray().size() == 1, "page1 has 1 item");
    const QJsonObject page2 = store.changesSince(1, 10);
    CHECK(page2["has_more"].toBool() == false, "page2 no more");
    CHECK(page2["items"].toArray().size() == 1, "page2 has 1 item");
    CHECK(page2["items"].toArray()[0].toObject()["companion_of"].toString() == QStringLiteral("/photos/a/IMG_001.ORF"),
          "page2 preserves companion_of");

    // Deletion bumps seq and clears faces
    const int deleted = store.markDeleted({QStringLiteral("/photos/a/IMG_001.ORF")});
    CHECK(deleted == 1, "1 photo marked deleted");
    const QJsonObject delPage = store.changesSince(2, 10);
    CHECK(delPage["items"].toArray().size() == 1 &&
          delPage["items"].toArray()[0].toObject()["deleted"].toBool() == true,
          "deletion emitted in delta feed");

    // Backfilling NULL person_share updates the row and bumps seq
    CHECK(store.storePhoto(3, QStringLiteral("/photos/a/IMG_002.JPG"), 600, 1700000001,
                           1024, 768, {}, std::nullopt, QString(), nullptr, &err),
          "store photo with null person_share");
    const auto missing = store.photosMissingPersonShare(10);
    CHECK(missing.size() == 1 && missing[0].first == QStringLiteral("/photos/a/IMG_002.JPG"),
          "photosMissingPersonShare finds null row");
    const qint64 beforeHw = store.highWater();
    CHECK(store.updatePersonShare(QStringLiteral("/photos/a/IMG_002.JPG"), 0.12f),
          "updatePersonShare succeeds");
    CHECK(store.highWater() == beforeHw + 1, "updatePersonShare bumps seq");
    CHECK(store.photosMissingPersonShare(10).isEmpty(), "no longer missing person_share");
    const QJsonObject sharePage = store.changesSince(beforeHw, 10);
    CHECK(sharePage["items"].toArray().size() == 1 &&
          std::abs(sharePage["items"].toArray()[0].toObject()["person_share"].toDouble() - 0.12) < 1e-4,
          "delta feed emits updated person_share");

    // Cross-thread access (worker QThread reading/writing a store opened on the main thread)
    bool workerOk = false;
    qint64 workerHighWater = 0;
    QThread* worker = QThread::create([&]() {
        DetectedFace wf = df;
        wf.x = 0.3f;
        QString werr;
        if (store.storePhoto(99, QStringLiteral("/photos/2026/thread.jpg"), 555, 1700000100,
                             1000, 800, {wf}, 0.55f, QString(), nullptr, &werr)) {
            const FaceStoreStats st = store.stats();
            workerHighWater = st.highWater;
            workerOk = (st.indexed >= 1 && st.facesFound >= 1);
        }
    });
    worker->start();
    worker->wait(5000);
    delete worker;
    CHECK(workerOk && workerHighWater > 0, "FaceStore works safely from a worker QThread");

    // Switching model version rotates catalog_id
    const QString oldCatalog = store.catalogId();
    store.close();
    CHECK(store.open(dbPath, faceModelVersion(FaceRecognizer::Arcface, 1024), &err), "reopen with arcface");
    CHECK(store.catalogId() != oldCatalog, "model change rotates catalog_id");
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testLetterboxAndDetectorInput();
    testDecodeNmsAndValidity();
    testTilesPoseAndAlignment();
    testPersonShareAndCrop();
    testFaceStoreDeltaAndCompanion();
    if (g_failures == 0) {
        std::cout << "All face tests passed." << std::endl;
        return 0;
    }
    std::cerr << g_failures << " test(s) failed." << std::endl;
    return 1;
}
