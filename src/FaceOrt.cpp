/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/FaceOrt.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <onnxruntime_c_api.h>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLibrary>
#include <QStringList>

namespace morfphoto {

namespace {

constexpr int kOrtMinApiVersion = 18;

const char* const kYunetRelPath   = "face_detection_yunet/face_detection_yunet_2023mar.onnx";
const char* const kYunetSha256    = "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4";
const char* const kSfaceRelPath   = "face_recognition_sface/face_recognition_sface_2021dec.onnx";
const char* const kSfaceSha256    = "0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79";
const char* const kArcfaceRelPath = "w600k_r50.onnx";
const char* const kArcfaceSha256  = "4c06341c33c2ca1f86781dab0e829f88ad5b64be9fba56e56bc9ebdefc619e43";

constexpr std::array<const char*, 12> kYunetOutputNames = {
    "cls_8", "cls_16", "cls_32",
    "obj_8", "obj_16", "obj_32",
    "bbox_8", "bbox_16", "bbox_32",
    "kps_8", "kps_16", "kps_32",
};

struct OrtProcessRuntime {
    std::mutex     mu;
    QLibrary       lib;
    const OrtApi*  api = nullptr;
    OrtEnv*        env = nullptr;
    QString        loadError;
    bool           attempted = false;

    bool init(QString* error) {
        std::lock_guard<std::mutex> lock(mu);
        if (api && env)
            return true;
        if (attempted) {
            if (error) *error = loadError;
            return false;
        }
        attempted = true;

        QStringList candidates;
        const QString explicitLib = qEnvironmentVariable("MORFPHOTO_ONNXRUNTIME_LIB").trimmed();
        if (!explicitLib.isEmpty())
            candidates.push_back(explicitLib);

#if defined(Q_OS_WIN)
        candidates << QStringLiteral("onnxruntime.dll") << QStringLiteral("onnxruntime");
#elif defined(Q_OS_MACOS)
        candidates << QStringLiteral("libonnxruntime.dylib") << QStringLiteral("onnxruntime");
#else
        candidates << QStringLiteral("libonnxruntime.so.1")
                   << QStringLiteral("libonnxruntime.so")
                   << QStringLiteral("onnxruntime");
        // Auto-discover the library already shipped in the Docker CLIP venv, if present.
        QDir clipLib(QStringLiteral("/opt/morfphoto-clip/lib"));
        if (clipLib.exists()) {
            for (const QString& pyDir : clipLib.entryList(QStringList{QStringLiteral("python*")}, QDir::Dirs | QDir::NoDotAndDotDot)) {
                QDir capi(clipLib.filePath(pyDir + QStringLiteral("/site-packages/onnxruntime/capi")));
                if (capi.exists()) {
                    for (const QString& so : capi.entryList(QStringList{QStringLiteral("libonnxruntime.so*")}, QDir::Files))
                        candidates.push_back(capi.filePath(so));
                }
            }
        }
#endif

        using OrtGetApiBaseFn = const OrtApiBase* (ORT_API_CALL*)();
        OrtGetApiBaseFn getApiBase = nullptr;
        for (const QString& candidate : candidates) {
            lib.setFileName(candidate);
            if (!lib.load())
                continue;
            getApiBase = reinterpret_cast<OrtGetApiBaseFn>(lib.resolve("OrtGetApiBase"));
            if (getApiBase)
                break;
            lib.unload();
        }
        if (!getApiBase) {
            loadError = QStringLiteral("ONNX Runtime library not found (set MORFPHOTO_ONNXRUNTIME_LIB or install libonnxruntime)");
            if (error) *error = loadError;
            return false;
        }

        const OrtApiBase* base = getApiBase();
        if (!base) {
            loadError = QStringLiteral("OrtGetApiBase returned null");
            if (error) *error = loadError;
            return false;
        }

        const int maxVer = static_cast<int>(ORT_API_VERSION);
        for (int v = maxVer; v >= kOrtMinApiVersion && !api; --v)
            api = base->GetApi(static_cast<uint32_t>(v));
        if (!api) {
            loadError = QStringLiteral("No compatible ONNX Runtime C API version found");
            if (error) *error = loadError;
            return false;
        }

        OrtStatus* st = api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "morfphoto-faces", &env);
        if (st) {
            loadError = QString::fromUtf8(api->GetErrorMessage(st));
            api->ReleaseStatus(st);
            api = nullptr;
            if (error) *error = loadError;
            return false;
        }
        return true;
    }
};

OrtProcessRuntime& ortRuntime() {
    static OrtProcessRuntime rt;
    return rt;
}

bool checkStatus(const OrtApi* api, OrtStatus* st, QString* error) {
    if (!st)
        return true;
    if (error)
        *error = QString::fromUtf8(api->GetErrorMessage(st));
    api->ReleaseStatus(st);
    return false;
}

QString findModelFile(const QString& root, const QString& relPath) {
    const QDir base(root);
    const QString fileName = QFileInfo(relPath).fileName();
    const QStringList candidates = {
        base.filePath(QStringLiteral("models/") + relPath),
        base.filePath(relPath),
        base.filePath(fileName),
    };
    for (const QString& p : candidates) {
        if (QFileInfo::exists(p) && QFileInfo(p).isFile())
            return p;
    }
    return {};
}

bool createSession(const OrtApi* api, OrtEnv* env, const QString& path, int threads,
                   OrtSession** outSession, QByteArray* inputNameOut, QByteArray* firstOutputOut,
                   QString* error) {
    OrtSessionOptions* opts = nullptr;
    if (!checkStatus(api, api->CreateSessionOptions(&opts), error))
        return false;

    auto releaseOpts = [&]() {
        if (opts) api->ReleaseSessionOptions(opts);
    };

    if (!checkStatus(api, api->SetIntraOpNumThreads(opts, std::clamp(threads, 1, 16)), error) ||
        !checkStatus(api, api->SetInterOpNumThreads(opts, 1), error) ||
        !checkStatus(api, api->DisableMemPattern(opts), error) ||
        !checkStatus(api, api->DisableCpuMemArena(opts), error)) {
        releaseOpts();
        return false;
    }

    OrtSession* session = nullptr;
#if defined(Q_OS_WIN)
    const std::wstring wpath = path.toStdWString();
    OrtStatus* st = api->CreateSession(env, wpath.c_str(), opts, &session);
#else
    const QByteArray u8 = QFile::encodeName(path);
    OrtStatus* st = api->CreateSession(env, u8.constData(), opts, &session);
#endif
    releaseOpts();
    if (!checkStatus(api, st, error))
        return false;

    OrtAllocator* alloc = nullptr;
    if (!checkStatus(api, api->GetAllocatorWithDefaultOptions(&alloc), error)) {
        api->ReleaseSession(session);
        return false;
    }

    char* inName = nullptr;
    if (!checkStatus(api, api->SessionGetInputName(session, 0, alloc, &inName), error)) {
        api->ReleaseSession(session);
        return false;
    }
    *inputNameOut = QByteArray(inName);
    if (OrtStatus* freeSt = api->AllocatorFree(alloc, inName))
        api->ReleaseStatus(freeSt);

    if (firstOutputOut) {
        char* outName = nullptr;
        if (!checkStatus(api, api->SessionGetOutputName(session, 0, alloc, &outName), error)) {
            api->ReleaseSession(session);
            return false;
        }
        *firstOutputOut = QByteArray(outName);
        if (OrtStatus* freeSt = api->AllocatorFree(alloc, outName))
            api->ReleaseStatus(freeSt);
    }

    *outSession = session;
    return true;
}

} // namespace

QString faceRecognizerName(FaceRecognizer r) {
    return r == FaceRecognizer::Arcface ? QStringLiteral("arcface") : QStringLiteral("sface");
}

bool faceParseRecognizer(const QString& raw, FaceRecognizer* out) {
    const QString v = raw.trimmed().toLower();
    if (v.isEmpty() || v == QStringLiteral("sface")) {
        if (out) *out = FaceRecognizer::Sface;
        return true;
    }
    if (v == QStringLiteral("arcface")) {
        if (out) *out = FaceRecognizer::Arcface;
        return true;
    }
    return false;
}

bool faceParseDetectSize(const QString& raw, int* out) {
    const QString v = raw.trimmed();
    if (v.isEmpty()) {
        if (out) *out = 1024;
        return true;
    }
    bool ok = false;
    const int n = v.toInt(&ok);
    if (!ok || (n != 1024 && n != 1600 && n != 2048))
        return false;
    if (out) *out = n;
    return true;
}

QString faceModelVersion(FaceRecognizer r, int detectSize) {
    const QString base = r == FaceRecognizer::Arcface
        ? QStringLiteral("yunet-2023mar+arcface-w600k_r50")
        : QStringLiteral("yunet-2023mar+sface-2021dec");
    if (detectSize == 1024)
        return base;
    return base + QStringLiteral("+d") + QString::number(detectSize);
}

int faceEmbeddingDims(FaceRecognizer r) {
    return r == FaceRecognizer::Arcface ? kFaceArcfaceDims : kFaceSfaceDims;
}

bool faceVerifyFileSha256(const QString& path, const QByteArray& expectedHex, QString* error) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Could not open model file: ") + path;
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&f)) {
        if (error) *error = QStringLiteral("Could not read model file: ") + path;
        return false;
    }
    const QByteArray actual = hash.result().toHex();
    if (actual != expectedHex.toLower()) {
        if (error) *error = QStringLiteral("Checksum mismatch for ") + QFileInfo(path).fileName();
        return false;
    }
    return true;
}

struct FaceOrtEngine::Impl {
    const OrtApi*  api = nullptr;
    OrtMemoryInfo* memInfo = nullptr;
    OrtSession*    detSession = nullptr;
    OrtSession*    recSession = nullptr;
    QByteArray     detInputName;
    QByteArray     recInputName;
    QByteArray     recOutputName;

    void release() {
        if (!api) return;
        if (detSession) { api->ReleaseSession(detSession); detSession = nullptr; }
        if (recSession) { api->ReleaseSession(recSession); recSession = nullptr; }
        if (memInfo)    { api->ReleaseMemoryInfo(memInfo); memInfo = nullptr; }
    }
    ~Impl() { release(); }

    bool runDetector(const QVector<float>& input, const FaceLetterbox& lb, int imgW, int imgH,
                     QVector<FaceBox>* outFaces, QString* error) {
        const int64_t shape[4] = {1, 3, kFaceDetEdge, kFaceDetEdge};
        OrtValue* inTensor = nullptr;
        if (!checkStatus(api,
                api->CreateTensorWithDataAsOrtValue(
                    memInfo,
                    const_cast<float*>(input.constData()),
                    static_cast<size_t>(input.size()) * sizeof(float),
                    shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor),
                error)) {
            return false;
        }

        const char* inNames[1] = {detInputName.constData()};
        std::array<OrtValue*, 12> outTensors{};
        OrtStatus* st = api->Run(
            detSession, nullptr,
            inNames, &inTensor, 1,
            kYunetOutputNames.data(), 12, outTensors.data());
        api->ReleaseValue(inTensor);
        if (!checkStatus(api, st, error)) {
            for (OrtValue* v : outTensors)
                if (v) api->ReleaseValue(v);
            return false;
        }

        auto releaseOutputs = [&]() {
            for (OrtValue* v : outTensors)
                if (v) api->ReleaseValue(v);
        };

        FaceDetOutputs detOut;
        for (int i = 0; i < 12; ++i) {
            float* ptr = nullptr;
            if (!checkStatus(api, api->GetTensorMutableData(outTensors[i], reinterpret_cast<void**>(&ptr)), error)) {
                releaseOutputs();
                return false;
            }
            OrtTensorTypeAndShapeInfo* info = nullptr;
            if (!checkStatus(api, api->GetTensorTypeAndShape(outTensors[i], &info), error)) {
                releaseOutputs();
                return false;
            }
            size_t count = 0;
            OrtStatus* countSt = api->GetTensorShapeElementCount(info, &count);
            api->ReleaseTensorTypeAndShapeInfo(info);
            if (!checkStatus(api, countSt, error)) {
                releaseOutputs();
                return false;
            }
            const int grp = i / 3;
            const int lvl = i % 3;
            if (grp == 0)      { detOut.cls[lvl]  = ptr; detOut.clsLen[lvl]  = count; }
            else if (grp == 1) { detOut.obj[lvl]  = ptr; detOut.objLen[lvl]  = count; }
            else if (grp == 2) { detOut.bbox[lvl] = ptr; detOut.bboxLen[lvl] = count; }
            else               { detOut.kps[lvl]  = ptr; detOut.kpsLen[lvl]  = count; }
        }

        *outFaces = faceFromOutputs(detOut, lb, imgW, imgH);
        releaseOutputs();
        return true;
    }

    bool runRecognizer(const QVector<float>& input, int expectedDims,
                       QVector<float>* outVec, QString* error) {
        const int64_t shape[4] = {1, 3, kFaceEmbedEdge, kFaceEmbedEdge};
        OrtValue* inTensor = nullptr;
        if (!checkStatus(api,
                api->CreateTensorWithDataAsOrtValue(
                    memInfo,
                    const_cast<float*>(input.constData()),
                    static_cast<size_t>(input.size()) * sizeof(float),
                    shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &inTensor),
                error)) {
            return false;
        }
        const char* inNames[1] = {recInputName.constData()};
        const char* outNames[1] = {recOutputName.constData()};
        OrtValue* outTensor = nullptr;
        OrtStatus* st = api->Run(recSession, nullptr, inNames, &inTensor, 1, outNames, 1, &outTensor);
        api->ReleaseValue(inTensor);
        if (!checkStatus(api, st, error)) {
            if (outTensor) api->ReleaseValue(outTensor);
            return false;
        }
        float* ptr = nullptr;
        OrtTensorTypeAndShapeInfo* info = nullptr;
        size_t count = 0;
        const bool ok =
            checkStatus(api, api->GetTensorMutableData(outTensor, reinterpret_cast<void**>(&ptr)), error) &&
            checkStatus(api, api->GetTensorTypeAndShape(outTensor, &info), error);
        if (ok) {
            OrtStatus* cst = api->GetTensorShapeElementCount(info, &count);
            api->ReleaseTensorTypeAndShapeInfo(info);
            if (!checkStatus(api, cst, error)) {
                api->ReleaseValue(outTensor);
                return false;
            }
            if (static_cast<int>(count) != expectedDims) {
                if (error) *error = QStringLiteral("Unexpected face embedding dimensions");
                api->ReleaseValue(outTensor);
                return false;
            }
            outVec->resize(expectedDims);
            std::memcpy(outVec->data(), ptr, static_cast<size_t>(expectedDims) * sizeof(float));
        }
        api->ReleaseValue(outTensor);
        return ok;
    }
};

FaceOrtEngine::FaceOrtEngine(QString modelRoot, FaceRecognizer recognizer, int threads)
    : m_impl(std::make_unique<Impl>()),
      m_modelRoot(std::move(modelRoot)),
      m_recognizer(recognizer),
      m_threads(std::clamp(threads, 1, 16)) {}

FaceOrtEngine::~FaceOrtEngine() = default;

bool FaceOrtEngine::isLoaded() const {
    return m_impl && m_impl->detSession && m_impl->recSession;
}

void FaceOrtEngine::unload() {
    if (m_impl)
        m_impl->release();
}

bool FaceOrtEngine::ensureLoaded(QString* error) {
    if (isLoaded())
        return true;
    auto& rt = ortRuntime();
    if (!rt.init(error))
        return false;

    const QString detPath = findModelFile(m_modelRoot, QString::fromLatin1(kYunetRelPath));
    if (detPath.isEmpty()) {
        if (error) *error = QStringLiteral("Missing YuNet model under ") + m_modelRoot;
        return false;
    }
    if (!faceVerifyFileSha256(detPath, QByteArray(kYunetSha256), error))
        return false;

    const QString recRel = m_recognizer == FaceRecognizer::Arcface
        ? QString::fromLatin1(kArcfaceRelPath)
        : QString::fromLatin1(kSfaceRelPath);
    const QByteArray recSha = m_recognizer == FaceRecognizer::Arcface
        ? QByteArray(kArcfaceSha256)
        : QByteArray(kSfaceSha256);
    const QString recPath = findModelFile(m_modelRoot, recRel);
    if (recPath.isEmpty()) {
        if (error) *error = QStringLiteral("Missing recognizer model ") + recRel + QStringLiteral(" under ") + m_modelRoot;
        return false;
    }
    if (!faceVerifyFileSha256(recPath, recSha, error))
        return false;

    m_impl->api = rt.api;
    if (!checkStatus(rt.api, rt.api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &m_impl->memInfo), error)) {
        m_impl->release();
        return false;
    }
    if (!createSession(rt.api, rt.env, detPath, m_threads, &m_impl->detSession, &m_impl->detInputName, nullptr, error) ||
        !createSession(rt.api, rt.env, recPath, m_threads, &m_impl->recSession, &m_impl->recInputName, &m_impl->recOutputName, error)) {
        m_impl->release();
        return false;
    }
    return true;
}

bool FaceOrtEngine::detectAndEmbed(const QImage& img, bool tiled,
                                   QVector<DetectedFace>* out, QString* error) {
    if (!out)
        return false;
    out->clear();
    if (img.isNull() || img.width() <= 0 || img.height() <= 0) {
        if (error) *error = QStringLiteral("Empty image");
        return false;
    }
    if (!ensureLoaded(error))
        return false;

    FaceLetterbox lb;
    const QVector<float> detIn = faceDetectorInput(img, &lb);
    QVector<FaceBox> found;
    if (!m_impl->runDetector(detIn, lb, img.width(), img.height(), &found, error))
        return false;

    if (tiled) {
        for (const QRect& tile : faceTileRects(img.width(), img.height(), kFaceTileOverlap)) {
            const QImage sub = img.copy(tile);
            FaceLetterbox tlb;
            const QVector<float> tin = faceDetectorInput(sub, &tlb);
            QVector<FaceBox> subFaces;
            if (!m_impl->runDetector(tin, tlb, sub.width(), sub.height(), &subFaces, error))
                return false;
            for (const FaceBox& sf : subFaces) {
                const auto mapped = faceFromTile(sf, tile, img.width(), img.height());
                if (mapped && faceValid(*mapped, img.width(), img.height()))
                    found.push_back(*mapped);
            }
        }
        found = faceNms(std::move(found));
    }

    const int dims = faceEmbeddingDims(m_recognizer);
    out->reserve(found.size());
    for (const FaceBox& f : found) {
        bool aligned = false;
        const QVector<float> bgr = faceEmbeddingInput(img, f, &aligned);
        const QVector<float> recIn = m_recognizer == FaceRecognizer::Arcface
            ? faceArcfaceInput(bgr)
            : bgr;
        QVector<float> emb;
        if (!m_impl->runRecognizer(recIn, dims, &emb, error))
            return false;
        float rawNorm = 0.0f;
        if (!faceL2Normalise(emb.data(), dims, &rawNorm)) {
            if (error) *error = QStringLiteral("Invalid face embedding");
            return false;
        }
        DetectedFace df;
        df.x = f.x;
        df.y = f.y;
        df.w = f.w;
        df.h = f.h;
        df.score = f.score;
        for (int i = 0; i < 5; ++i) {
            df.lm[2 * i] = f.lm[i].x;
            df.lm[2 * i + 1] = f.lm[i].y;
        }
        df.frontal = faceFrontalScore(f);
        df.roll = faceRollDegrees(f, img.width(), img.height());
        df.aligned = aligned;
        if (m_recognizer == FaceRecognizer::Sface)
            df.strength = rawNorm;
        df.emb = QByteArray(reinterpret_cast<const char*>(emb.constData()),
                            static_cast<qsizetype>(dims) * static_cast<qsizetype>(sizeof(float)));
        out->push_back(std::move(df));
    }
    return true;
}

} // namespace morfphoto
