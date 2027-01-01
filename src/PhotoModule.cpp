/*
 * Immage Accelerator
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/PhotoModule.h"
#include "morfphoto/EditedThumbnails.h"
#include "morfphoto/FaceService.h"
#include "morfphoto/PhotoRepository.h"
#include "morfphoto/ExifExtractor.h"
#include "morfphoto/PhotoScanner.h"
#include "morfphoto/ContextFile.h"
#include "morfphoto/FolderWatcher.h"
#include "morfphoto/Paths.h"

#include <QThread>
#include <QThreadStorage>
#include <QTimer>
#include <QtConcurrent>
#include <QtEndian>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutexLocker>
#include <QWaitCondition>
#include <QHostInfo>
#include <QFile>
#include <QImageReader>
#include <QImageWriter>
#include <QPainter>
#include <QBuffer>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QProcess>
#include <QTransform>
#include <QCryptographicHash>
#include <QLockFile>
#include <QSaveFile>
#include <QStorageInfo>
#include <QUrl>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QLoggingCategory>

#include <future>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace morfphoto {

namespace {
QString nowIso() { return QDateTime::currentDateTimeUtc().toString(Qt::ISODate); }
constexpr qint64 kMinThumbnailFreeBytes = 512 * 1024 * 1024;

constexpr int kThumbnailEdge = 400;
constexpr qint64 kMaxThumbnailJpegBytes = 1024 * 1024;
constexpr auto kThumbnailCacheVersion = "grid-400-v1";
constexpr auto kRawThumbnailCacheVersion = "grid-400-raw-v2";
// Close an ExifTool preview process unused this long: each holds about 20 MB.
constexpr int kPreviewProcessIdleMs = 60000;
const QString kRawOrientationTag = QStringLiteral("-IFD0:Orientation#");
constexpr auto kJpegThumbnailCacheVersion = "grid-400-jpeg-v2";
// Plain raster stills (TIFF, PNG, BMP) once kept a small embedded preview or
// nothing, so they use their own entry names instead of the RAW ones.
constexpr auto kRasterThumbnailCacheVersion = "grid-400-raster-v1";
// Names the warm pass checkpoint file, which stores the last photo id reached
// and only restarts from 0 when the catalog shrinks. Clients read /thumbnail/cached
// only, so a photo the pass already walked past would never be generated. Change
// this name whenever a release must catch up existing photos; cached files are
// cheap hits, unlike bumping a cache version, which would discard them.
// The old checkpoint file is left in place: it is a few bytes and harmless.
constexpr auto kThumbnailWarmVersion = "grid-400-raw-v2-raster-v1";
// Peak decode of a large 16-bit scan is several times its file size.
// MORFPHOTO_RASTER_LIMIT_MB lowers it; larger images then get no thumbnail.
int rasterAllocationLimitMb() {
    constexpr int kDefault = 1024;
    bool ok = false;
    const int limit = qEnvironmentVariableIntValue("MORFPHOTO_RASTER_LIMIT_MB", &ok);
    return ok && limit > 0 && limit < kDefault ? limit : kDefault;
}

QImage readGridImage(QImageReader& reader, int edge) {
    const QSize size = reader.size();
    if (size.isEmpty())
        return {};
    if (qMax(size.width(), size.height()) > edge)
        reader.setScaledSize(size.scaled(edge, edge, Qt::KeepAspectRatio)
                                 .expandedTo(QSize(1, 1)));
    reader.setAutoTransform(true);
    const QImage image = reader.read();
    return qMax(image.width(), image.height()) <= edge ? image : QImage{};
}

QByteArray encodeGridImage(const QImage& image) {
    if (image.isNull())
        return {};
    QByteArray jpeg;
    QBuffer output(&jpeg);
    output.open(QIODevice::WriteOnly);
    QImageWriter writer(&output, "jpeg");
    writer.setQuality(85);
    return writer.write(image) ? jpeg : QByteArray();
}

QImage orientRawPreview(QImage image, int orientation) {
    switch (orientation) {
    case 2: return image.mirrored(true, false);
    case 3: return image.transformed(QTransform().rotate(180));
    case 4: return image.mirrored(false, true);
    case 5: return image.mirrored(true, false).transformed(QTransform().rotate(-90));
    case 6: return image.transformed(QTransform().rotate(90));
    case 7: return image.mirrored(true, false).transformed(QTransform().rotate(90));
    case 8: return image.transformed(QTransform().rotate(-90));
    default: return image;
    }
}

QByteArray gridThumbnail(QByteArray source, int* thumbnailEdge, int edge,
                         const std::function<int()>& rawOrientation) {
    QBuffer input(&source);
    input.open(QIODevice::ReadOnly);
    QImageReader reader(&input, "jpeg");
    const QSize original = reader.size();
    const bool hasPreviewTransform = reader.transformation() != QImageIOHandler::TransformationNone;
    QImage image = readGridImage(reader, edge);
    if (image.isNull())
        return {};
    *thumbnailEdge = qMax(image.width(), image.height());
    const int orientation = hasPreviewTransform ? 1 : rawOrientation();
    if (orientation >= 2 && orientation <= 8)
        return encodeGridImage(orientRawPreview(std::move(image), orientation));
    if (qMax(original.width(), original.height()) <= edge && source.size() <= kMaxThumbnailJpegBytes)
        return source;
    return encodeGridImage(image);
}

// Raw pixels of a TIFF, PNG or BMP. Camera RAW files are classified before
// this, so TIFF-based RAWs such as NEF or DNG never reach it.
bool isRasterStill(const QString& suffix) {
    const QString extension = QLatin1Char('.') + suffix;
    const QString type = fileTypeFor(extension);
    return type == QLatin1String("tiff") || type == QLatin1String("png")
        || extension.compare(QLatin1String(".bmp"), Qt::CaseInsensitive) == 0;
}

// Decodes the first image (page) of a raster file. The result is 8-bit RGB or
// gray: 16-bit and float pixels are narrowed by Qt, alpha is flattened on white.
QByteArray readRasterGridThumbnail(const QString& path, int targetEdge, int* thumbnailEdge) {
    QImageReader reader(path);
    reader.setAllocationLimit(rasterAllocationLimitMb());
    QImage image = readGridImage(reader, targetEdge);
    if (image.isNull())
        return {};
    if (image.hasAlphaChannel()) {
        QImage flat(image.size(), QImage::Format_RGB888);
        flat.fill(Qt::white);
        QPainter painter(&flat);
        painter.drawImage(0, 0, image);
        painter.end();
        image = std::move(flat);
    } else if (image.format() != QImage::Format_RGB32 && image.format() != QImage::Format_RGB888
               && image.format() != QImage::Format_Grayscale8) {
        image = image.convertToFormat(QImage::Format_RGB888);
    }
    *thumbnailEdge = qMax(image.width(), image.height());
    return encodeGridImage(image);
}

// TIFF offsets are relative to the start of a classic TIFF-based RAW file.
QByteArray readRawGridThumbnail(const QString& path, int targetEdge, int* previewEdge) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix != QLatin1String("cr2") && suffix != QLatin1String("dng")
        && suffix != QLatin1String("nef") && suffix != QLatin1String("arw"))
        return {};

    constexpr qint64 prefixBytes = 64 * 1024;
    constexpr qint64 maxPreviewBytes = 16 * 1024 * 1024;
    constexpr qsizetype maxDirectories = 16;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray prefix = file.read(prefixBytes);
    const bool littleEndian = prefix.startsWith("II");
    if (prefix.size() < 8 || (!littleEndian && !prefix.startsWith("MM")))
        return {};

    const auto u16 = [&](const char* data) {
        return littleEndian ? qFromLittleEndian<quint16>(data) : qFromBigEndian<quint16>(data);
    };
    const auto u32 = [&](const char* data) {
        return littleEndian ? qFromLittleEndian<quint32>(data) : qFromBigEndian<quint32>(data);
    };
    const qint64 fileSize = file.size();
    const auto readRange = [&](qint64 offset, qint64 length) -> QByteArray {
        if (offset > fileSize || length > fileSize - offset)
            return {};
        if (offset <= prefix.size() && length <= prefix.size() - offset)
            return QByteArray::fromRawData(prefix.constData() + offset, length);
        return file.seek(offset) ? file.read(length) : QByteArray{};
    };
    if (u16(prefix.constData() + 2) != 42)
        return {};

    const bool canon = prefix.size() >= 16 && suffix == QLatin1String("cr2") && prefix.mid(8, 4) == QByteArray("CR\x02\x00", 4);
    if (suffix == QLatin1String("cr2") && !canon)
        return {};

    QList<quint32> directories{u32(prefix.constData() + 4)};
    const auto addDirectory = [&](quint32 offset) {
        if (offset >= 8 && directories.size() < maxDirectories && !directories.contains(offset))
            directories.append(offset);
    };
    int orientation = 1;
    QByteArray best;
    qint64 previewBudget = maxPreviewBytes;
    for (qsizetype index = 0; index < directories.size(); ++index) {
        const qint64 directory = directories.at(index);
        if (directory < 8 || (canon && directory == u32(prefix.constData() + 12)))
            continue; // The CR2 header points to the RAW sensor IFD.
        const QByteArray header = readRange(directory, 2);
        if (header.size() != 2)
            continue;
        const int entries = u16(header.constData());
        if (entries > 512)
            continue;
        const int entryBytes = 12 * entries;
        const QByteArray fields = readRange(directory + 2, entryBytes + 4);
        if (fields.size() != entryBytes + 4)
            continue;

        quint32 compression = 0, photometric = 0;
        quint32 jpegOffset = 0, jpegLength = 0, stripOffset = 0, stripLength = 0;
        for (int offset = 0; offset < entryBytes; offset += 12) {
            const char* entry = fields.constData() + offset;
            const auto tag = u16(entry);
            const auto type = u16(entry + 2);
            const auto count = u32(entry + 4);
            if (tag == 330 && (type == 4 || type == 13) && count > 1 && count <= maxDirectories) {
                const QByteArray offsets = readRange(u32(entry + 8), 4 * count);
                for (qsizetype n = 0; n < offsets.size() / 4; ++n)
                    addDirectory(u32(offsets.constData() + 4 * n));
            }
            if (count != 1 || (type != 3 && type != 4 && !(tag == 330 && type == 13)))
                continue;
            const quint32 value = type == 3 ? u16(entry + 8) : u32(entry + 8);
            switch (tag) {
            case 259: compression = value; break;
            case 262: photometric = value; break;
            case 273: stripOffset = value; break;
            case 274:
                if (index == 0 && value >= 1 && value <= 8)
                    orientation = int(value);
                break;
            case 279: stripLength = value; break;
            case 330: addDirectory(value); break;
            case 513: jpegOffset = value; break;
            case 514: jpegLength = value; break;
            }
        }
        addDirectory(u32(fields.constData() + entryBytes));

        // Accept a complete JPEG strip from a color preview or the primary CR2 IFD.
        const auto readPreview = [&](qint64 offset, qint64 length) {
            if (offset < 8 || length < 2 || length > previewBudget)
                return;
            previewBudget -= length;
            QByteArray source = readRange(offset, length);
            if (source.size() != length || !source.startsWith("\xff\xd8"))
                return;
            // gridThumbnail can return the input, so give it owned storage.
            source.detach();
            int edge = 0;
            QByteArray jpeg = gridThumbnail(std::move(source), &edge, targetEdge, [&] { return orientation; });
            if (!jpeg.isEmpty() && edge > *previewEdge) {
                *previewEdge = edge;
                best = std::move(jpeg);
            }
        };
        readPreview(jpegOffset, jpegLength);
        if (*previewEdge < targetEdge && (compression == 6 || compression == 7)
            && ((canon && index == 0) || photometric == 2 || photometric == 6))
            readPreview(stripOffset, stripLength);
        if (*previewEdge >= targetEdge)
            break;
    }
    return best;
}

// Find a selection by ID in a list already loaded.
QJsonObject findById(const QJsonArray& folders, int id) {
    for (const QJsonValue& v : folders) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("id")).toInt() == id)
            return o;
    }
    return {};
}

std::atomic<quint64> s_moduleInstanceCounter{0};

void appendFilterField(QString& out, const QString& value) {
    out += QString::number(value.size()) + QLatin1Char(':') + value + QLatin1Char('|');
}

void appendFilterList(QString& out, const QStringList& list) {
    out += QString::number(list.size()) + QLatin1Char('[');
    for (const QString& item : list)
        appendFilterField(out, item);
    out += QLatin1Char(']');
}

QString serializeLibraryFilter(const LibraryFilter& f) {
    QString out;
    out.reserve(128);
    out += QStringLiteral("F:");
    out += QString::number(f.minRating) + QLatin1Char('|');
    appendFilterField(out, f.rejected);
    appendFilterField(out, f.edited);
    out += QString::number(f.labels) + QLatin1Char('|');
    out += f.unlabeled ? QStringLiteral("1|") : QStringLiteral("0|");
    appendFilterList(out, f.kinds);
    appendFilterList(out, f.cameras);
    appendFilterList(out, f.bodies);
    appendFilterList(out, f.lenses);
    appendFilterList(out, f.keywords);
    appendFilterList(out, f.iso);
    appendFilterList(out, f.aperture);
    appendFilterList(out, f.focal);
    appendFilterList(out, f.shutter);
    appendFilterField(out, f.takenFrom);
    appendFilterField(out, f.takenTo);
    appendFilterField(out, f.folderPath);
    out += f.recursive ? QStringLiteral("1|") : QStringLiteral("0|");
    appendFilterField(out, f.filename);
    return out;
}

// ExifTool -stay_open process pinned to its own QThread so QProcess never
// crosses thread boundaries across QtConcurrent/HttpServer workers.
class PersistentExifProcess {
public:
    explicit PersistentExifProcess(QString binary)
        : m_binary(std::move(binary)) {}

    ~PersistentExifProcess() {
        shutdown();
    }

    bool start() {
        QMutexLocker lock(&m_mutex);
        if (m_thread)
            return m_running;
        m_shutdown = false;
        m_thread = QThread::create([this]() { runLoop(); });
        m_thread->start();
        while (!m_started && !m_shutdown)
            m_doneCond.wait(&m_mutex);
        return m_running;
    }

    // Reserve an idle process for one extract(). False if it has closed itself; once
    // this returns true it no longer closes for being idle before that extract().
    bool claim() {
        QMutexLocker lock(&m_mutex);
        if (!m_running || m_shutdown)
            return false;
        m_claimed = true;
        return true;
    }

    // Its thread has ended, so destroying it does not wait for ExifTool to exit.
    bool finished() const { return m_thread && m_thread->isFinished(); }

    QByteArray extract(const QString& tag, const QString& path, int timeoutMs, bool* processOk) {
        if (processOk)
            *processOk = false;
        if (path.contains(QLatin1Char('\n')) || path.contains(QLatin1Char('\r')))
            return {};
        QMutexLocker lock(&m_mutex);
        if (!m_thread || !m_running || m_shutdown)
            return {};
        m_reqTag = tag;
        m_reqPath = path;
        m_reqTimeoutMs = timeoutMs;
        m_respBytes.clear();
        m_respProcessOk = false;
        m_hasRequest = true;
        m_reqDone = false;
        m_reqCond.wakeOne();
        while (!m_reqDone)
            m_doneCond.wait(&m_mutex);
        if (processOk)
            *processOk = m_respProcessOk;
        return std::move(m_respBytes);
    }

    void shutdown() {
        QThread* t = nullptr;
        {
            QMutexLocker lock(&m_mutex);
            m_shutdown = true;
            m_reqCond.wakeOne();
            t = m_thread;
        }
        if (t) {
            t->wait();
            delete t;
            QMutexLocker lock(&m_mutex);
            m_thread = nullptr;
            m_running = false;
        }
    }

private:
    void runLoop() {
        QProcess proc;
        proc.setProcessChannelMode(QProcess::SeparateChannels);
        proc.start(m_binary, {QStringLiteral("-stay_open"), QStringLiteral("True"),
                              QStringLiteral("-@"), QStringLiteral("-")});
        const bool ok = proc.waitForStarted(5000);
        {
            QMutexLocker lock(&m_mutex);
            m_running = ok;
            m_started = true;
            m_doneCond.wakeAll();
        }
        if (!ok)
            return;

        quint64 counter = 0;
        while (true) {
            QString tag;
            QString path;
            int timeoutMs = 8000;
            {
                QMutexLocker lock(&m_mutex);
                QDeadlineTimer idle(kPreviewProcessIdleMs);
                while (!m_hasRequest && !m_shutdown) {
                    if (m_claimed)
                        m_reqCond.wait(&m_mutex);
                    else if (!m_reqCond.wait(&m_mutex, idle) && !m_hasRequest && !m_claimed)
                        m_shutdown = true;
                }
                if (m_shutdown) {
                    m_running = false;
                    break;
                }
                tag = std::move(m_reqTag);
                path = std::move(m_reqPath);
                timeoutMs = m_reqTimeoutMs;
                m_hasRequest = false;
            }

            bool procHealthy = false;
            QByteArray result = executeOne(proc, ++counter, tag, path, timeoutMs, &procHealthy);

            {
                QMutexLocker lock(&m_mutex);
                m_respBytes = std::move(result);
                m_respProcessOk = procHealthy;
                m_claimed = false;
                if (!procHealthy)
                    m_running = false;
                m_reqDone = true;
                m_doneCond.wakeAll();
            }
            if (!procHealthy)
                break;
        }

        if (proc.state() == QProcess::Running) {
            proc.write("-stay_open\nFalse\n");
            proc.waitForBytesWritten(3000);
            if (!proc.waitForFinished(3000)) {
                proc.kill();
                proc.waitForFinished(1000);
            }
        }
    }

    static QByteArray executeOne(QProcess& proc, quint64 seq, const QString& tag,
                                 const QString& path, int timeoutMs, bool* procHealthy) {
        *procHealthy = false;
        if (proc.state() != QProcess::Running)
            return {};

        const QByteArray marker = "{ready" + QByteArray::number(seq) + "}";
        QByteArray payload;
        payload += "-json\n-b\n";
        payload += tag.toUtf8() + "\n";
        payload += path.toUtf8() + "\n";
        payload += "-execute" + QByteArray::number(seq) + "\n";

        if (proc.write(payload) != payload.size() || !proc.waitForBytesWritten(timeoutMs)) {
            proc.kill();
            proc.waitForFinished(1000);
            return {};
        }

        QElapsedTimer timer;
        timer.start();
        QByteArray buf;
        int at = -1;
        while ((at = ExifExtractor::markerPos(buf, marker)) < 0) {
            if (proc.bytesAvailable() > 0) {
                buf += proc.readAllStandardOutput();
                continue;
            }
            if (proc.state() != QProcess::Running) {
                buf += proc.readAllStandardOutput();
                at = ExifExtractor::markerPos(buf, marker);
                break;
            }
            const qint64 remaining = timeoutMs - timer.elapsed();
            if (remaining <= 0 || !proc.waitForReadyRead(static_cast<int>(remaining))) {
                proc.kill();
                proc.waitForFinished(1000);
                return {};
            }
            buf += proc.readAllStandardOutput();
        }
        if (at < 0 || proc.state() != QProcess::Running) {
            proc.kill();
            proc.waitForFinished(1000);
            return {};
        }

        *procHealthy = true;
        proc.readAllStandardError();

        const QByteArray jsonBytes = buf.left(at).trimmed();
        if (jsonBytes.isEmpty())
            return {};

        QJsonParseError pe{};
        const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &pe);
        if (pe.error != QJsonParseError::NoError || !doc.isArray() || doc.array().isEmpty())
            return {};

        const QJsonObject obj = doc.array().first().toObject();
        if (tag == kRawOrientationTag)
            return obj.value(QStringLiteral("Orientation")).toVariant().toString().toLatin1();
        const QString keyName = tag.startsWith(QLatin1Char('-')) ? tag.mid(1) : tag;
        QJsonValue val = obj.value(keyName);
        if (val.isUndefined()) {
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                if (it.key().compare(keyName, Qt::CaseInsensitive) == 0) {
                    val = it.value();
                    break;
                }
            }
        }
        if (!val.isString())
            return {};
        const QString s = val.toString();
        if (s.startsWith(QLatin1String("base64:")))
            return QByteArray::fromBase64(s.mid(7).toLatin1());
        return {};
    }

    QString m_binary;
    QMutex m_mutex;
    QWaitCondition m_reqCond;
    QWaitCondition m_doneCond;
    QThread* m_thread = nullptr;
    bool m_started = false;
    bool m_running = false;
    bool m_shutdown = false;
    bool m_claimed = true;   // a new process is started for a request
    bool m_hasRequest = false;
    bool m_reqDone = false;
    QString m_reqTag;
    QString m_reqPath;
    int m_reqTimeoutMs = 8000;
    QByteArray m_respBytes;
    bool m_respProcessOk = false;
};

class ExifToolPreviewPool {
public:
    ExifToolPreviewPool(QString binary, bool stayOpen, int maxIdle)
        : m_binary(std::move(binary))
        , m_stayOpen(stayOpen)
        , m_maxIdle(qBound(2, maxIdle, 6)) {}

    ~ExifToolPreviewPool() {
        close();
    }

    void close() {
        std::vector<std::unique_ptr<PersistentExifProcess>> toClose;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_closed = true;
            toClose.swap(m_idle);
        }
        toClose.clear();
    }

    bool isClosed() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_closed;
    }

    QByteArray extract(const QString& tag, const QString& path, int timeoutMs) {
        if (path.contains(QLatin1Char('\n')) || path.contains(QLatin1Char('\r')))
            return {};
        if (!m_stayOpen)
            return extractOnce(tag, path, timeoutMs);

        // Processes that closed themselves; destroyed on return, outside the lock.
        std::vector<std::unique_ptr<PersistentExifProcess>> expired;
        std::unique_ptr<PersistentExifProcess> proc;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_closed)
                return {};
            // Most recently used first, so the ones a quieter spell does not need expire.
            while (!proc && !m_idle.empty()) {
                proc = std::move(m_idle.back());
                m_idle.pop_back();
                if (!proc->claim())
                    expired.push_back(std::move(proc));
            }
        }
        if (!proc) {
            proc = std::make_unique<PersistentExifProcess>(m_binary);
            if (!proc->start())
                return {};
        }

        bool procOk = false;
        QByteArray bytes = proc->extract(tag, path, timeoutMs, &procOk);
        if (procOk) {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto it = m_idle.begin(); it != m_idle.end();) {
                if ((*it)->finished()) {
                    expired.push_back(std::move(*it));
                    it = m_idle.erase(it);
                } else {
                    ++it;
                }
            }
            if (!m_closed && static_cast<int>(m_idle.size()) < m_maxIdle)
                m_idle.push_back(std::move(proc));
        }
        return bytes;
    }

private:
    QByteArray extractOnce(const QString& tag, const QString& path, int timeoutMs) {
        QProcess process;
        process.start(m_binary, {QStringLiteral("-b"), tag, QStringLiteral("--"), path});
        if (!process.waitForStarted(timeoutMs) || !process.waitForFinished(timeoutMs)) {
            process.kill();
            process.waitForFinished(1000);
            return {};
        }
        return process.readAllStandardOutput();
    }

    QString m_binary;
    bool m_stayOpen = true;
    int m_maxIdle = 4;
    std::mutex m_mutex;
    bool m_closed = false;
    std::vector<std::unique_ptr<PersistentExifProcess>> m_idle;
};
} // namespace

struct ThumbnailSupport {
    ThumbnailSupport(QString binary, bool stayOpen, int maxIdle)
        : previewPool(std::move(binary), stayOpen, maxIdle) {}

    ~ThumbnailSupport() {
        close();
    }

    void close() {
        previewPool.close();
    }

    bool isClosed() {
        return previewPool.isClosed();
    }

    void clearDirCache() {
        std::lock_guard<std::mutex> lock(dirCanonicalMutex);
        dirCanonicalCache.clear();
    }

    bool cachedProbeAccessible(const QString& rootPath, int probeMs) {
        constexpr qint64 kProbeTtlMs = 5000;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        {
            std::lock_guard<std::mutex> lock(probeMutex);
            const auto it = probeCache.constFind(rootPath);
            if (it != probeCache.constEnd() && now >= it.value().first &&
                (now - it.value().first) < kProbeTtlMs)
                return it.value().second;
        }
        const bool ok = probeAccessible(rootPath, probeMs);
        const qint64 doneAt = QDateTime::currentMSecsSinceEpoch();
        {
            std::lock_guard<std::mutex> lock(probeMutex);
            probeCache.insert(rootPath, {doneAt, ok});
        }
        return ok;
    }

    bool cachedIsDirWithinRoots(const QString& dir, const QStringList& normalizedRoots) {
        {
            std::lock_guard<std::mutex> lock(dirCanonicalMutex);
            const auto it = dirCanonicalCache.constFind(dir);
            if (it != dirCanonicalCache.constEnd())
                return it.value();
        }
        const bool within = isPathWithinNormalizedRoots(normalizePath(dir), normalizedRoots);
        {
            std::lock_guard<std::mutex> lock(dirCanonicalMutex);
            if (dirCanonicalCache.size() > 4096)
                dirCanonicalCache.clear();
            dirCanonicalCache.insert(dir, within);
        }
        return within;
    }

    std::mutex probeMutex;
    QHash<QString, std::pair<qint64, bool>> probeCache;

    std::mutex dirCanonicalMutex;
    QHash<QString, bool> dirCanonicalCache;

    ExifToolPreviewPool previewPool;
};

PhotoModule::PhotoModule(const QString& id, const QJsonObject& params, QObject* parent)
    : IModule(id, QStringLiteral("photo"), parent) {
    // Use the configured database path or fall back to the service state directory.
    m_dbPath = params.value(QStringLiteral("db_path")).toString();
    if (m_dbPath.isEmpty())
        m_dbPath = Paths::stateDir(QStringLiteral("morfphoto")) + QStringLiteral("/photos.db");

    // Only explore configured and registered roots.
    for (const QJsonValue& v : params.value(QStringLiteral("roots")).toArray())
        m_roots << v.toString();

    const QJsonObject watch = params.value(QStringLiteral("watch")).toObject();
    m_intervalMs = watch.value(QStringLiteral("interval_ms")).toInt(m_intervalMs);
    m_scanOnStartup = watch.value(QStringLiteral("scan_on_startup")).toBool(m_scanOnStartup);
    // Allow a configurable deadline for accessibility probes of remote mounts.
    m_probeTimeoutMs = watch.value(QStringLiteral("availability_timeout_ms")).toInt(m_probeTimeoutMs);
    m_realtime   = watch.value(QStringLiteral("realtime")).toBool(false);
    m_debounceMs = watch.value(QStringLiteral("debounce_ms")).toInt(m_debounceMs);

    const QJsonObject exif = params.value(QStringLiteral("exiftool")).toObject();
    m_exiftoolBinary = exif.value(QStringLiteral("binary")).toString(QStringLiteral("exiftool"));
    m_stayOpen       = exif.value(QStringLiteral("stay_open")).toBool(true);
    const int configuredWorkers = exif.value(QStringLiteral("workers")).toInt(m_exifWorkers);
    bool hasEnvWorkers = false;
    const int envWorkers = qEnvironmentVariableIntValue("MORFPHOTO_EXIF_WORKERS", &hasEnvWorkers);
    const auto validWorkerCount = [](int count) { return count >= 1 && count <= 4; };
    if (hasEnvWorkers && validWorkerCount(envWorkers))
        m_exifWorkers = envWorkers;
    else if (validWorkerCount(configuredWorkers))
        m_exifWorkers = configuredWorkers;
    bool hasThumbnailWorkers = false;
    const int thumbnailWorkers = qEnvironmentVariableIntValue("MORFPHOTO_THUMBNAIL_WORKERS", &hasThumbnailWorkers);
    if (hasThumbnailWorkers && validWorkerCount(thumbnailWorkers))
        m_thumbnailWorkers = thumbnailWorkers;
    m_library = params.value(QStringLiteral("xmp")).toObject().value(QStringLiteral("enabled")).toBool(false);
    m_instanceId = s_moduleInstanceCounter.fetch_add(1, std::memory_order_relaxed) + 1;
    m_thumbnailSupport = std::make_shared<ThumbnailSupport>(m_exiftoolBinary, m_stayOpen, m_thumbnailWorkers);

    const QString thumbnailDir = qEnvironmentVariable("MORFPHOTO_THUMBNAIL_CACHE_DIR");
    bool hasEditedMb = false;
    const int editedMb = qEnvironmentVariableIntValue("MORFPHOTO_EDITED_THUMBNAILS_MAX_MB", &hasEditedMb);
    const qint64 editedBytes = (hasEditedMb && editedMb >= 0 ? qint64(editedMb) : 2048LL) * 1024 * 1024;
    if (QDir::isAbsolutePath(thumbnailDir) && editedBytes > 0)
        m_editedThumbnails = std::make_shared<EditedThumbnails>(thumbnailDir + QStringLiteral("/edited"), editedBytes);
    m_prefetchPool.setMaxThreadCount(1);
}

PhotoModule::~PhotoModule() {
    if (m_started.load(std::memory_order_acquire))
        stop();
    if (m_thumbnailSupport)
        m_thumbnailSupport->close();
}

PhotoRepository* PhotoModule::readRepo() const {
    if (QThread::currentThread() == thread())
        return m_readRepo;
    if (!m_started.load(std::memory_order_acquire) || m_dbPath.isEmpty())
        return nullptr;

    struct WorkerRepoHolder {
        std::unique_ptr<PhotoRepository> repo;
        QString openedDbPath;
        quint64 instanceId = 0;
    };
    static QThreadStorage<WorkerRepoHolder> tls;
    static std::atomic<quint64> s_connCounter{0};

    WorkerRepoHolder& holder = tls.localData();
    if (!holder.repo || holder.openedDbPath != m_dbPath || holder.instanceId != m_instanceId) {
        holder.repo.reset();
        holder.openedDbPath.clear();
        holder.instanceId = 0;
        const quint64 connId = s_connCounter.fetch_add(1, std::memory_order_relaxed) + 1;
        auto repo = std::make_unique<PhotoRepository>(QStringLiteral("morfphoto:read-%1").arg(connId));
        if (!repo->open(m_dbPath, /*readOnly=*/true))
            return nullptr;
        holder.repo = std::move(repo);
        holder.openedDbPath = m_dbPath;
        holder.instanceId = m_instanceId;
    }
    return holder.repo.get();
}

bool PhotoModule::start() {
    m_readRepo = new PhotoRepository(QStringLiteral("morfphoto:read"));
    if (!m_readRepo->open(m_dbPath)) {
        const QString e = m_readRepo->openError();
        delete m_readRepo;
        m_readRepo = nullptr;
        QMutexLocker lock(&m_stateMutex);
        m_lastError = QStringLiteral("db: ") + e;   // Reported via /modules and /api/v1/index/status
        return false;
    }

    if (!m_thumbnailSupport || m_thumbnailSupport->isClosed()) {
        QMutexLocker lock(&m_stateMutex);
        m_thumbnailSupport = std::make_shared<ThumbnailSupport>(m_exiftoolBinary, m_stayOpen, m_thumbnailWorkers);
    }

    // Load PhotoHub SMB mount points as allowed roots before reconciliation so
    // existing selections under these roots remain covered.
    m_sourceManager.load();
    for (const QString& mp : m_sourceManager.mountpoints())
        if (!m_roots.contains(mp))
            m_roots << mp;

    // Reconcile selections with allowed roots. Removing a root disables its
    // selections and retains their history.
    reconcileRoots();

    // Probe ExifTool once at startup so status can explain missing EXIF metadata.
    // Automatic file indexing works even when ExifTool is absent.
    {
        QString detail;
        const bool ready = ExifExtractor::probe(m_exiftoolBinary, &detail);
        QMutexLocker lock(&m_stateMutex);
        m_exiftoolReady  = ready;
        m_exiftoolDetail = detail;
    }

    // A positive interval enables periodic reconciliation. The first pass can
    // wait for the timer.
    if (m_intervalMs > 0) {
        m_watchTimer = new QTimer(this);
        m_watchTimer->setInterval(m_intervalMs);
        connect(m_watchTimer, &QTimer::timeout, this, [this]() {
            triggerIndex(IndexMode::Incremental, {}, QStringLiteral("watch"));
        });
        m_watchTimer->start();

        if (m_scanOnStartup)
            triggerIndex(IndexMode::Incremental, {}, QStringLiteral("watch"));
    }

    if (m_realtime)
        startWatcher();

    const bool hasCacheDir = !qEnvironmentVariableIsEmpty("MORFPHOTO_THUMBNAIL_CACHE_DIR");
    m_thumbnailEnabled.store(hasCacheDir, std::memory_order_release);
    m_started.store(true, std::memory_order_release);
    if (hasCacheDir) {
        m_thumbnailTimer = new QTimer(this);
        m_thumbnailTimer->setSingleShot(true);
        connect(m_thumbnailTimer, &QTimer::timeout, this, &PhotoModule::warmThumbnails);
        m_thumbnailTimer->start(1000);
    }

    const QString facesDir = qEnvironmentVariable("MORFPHOTO_FACES_DIR").trimmed();
    if (!facesDir.isEmpty()) {
        FaceServiceConfig fcfg;
        fcfg.facesDir = facesDir;
        fcfg.catalogDbPath = m_dbPath;
        fcfg.clipDir = qEnvironmentVariable("MORFPHOTO_CLIP_DIR").trimmed();
        faceParseRecognizer(qEnvironmentVariable("MORFPHOTO_FACES_RECOGNIZER"), &fcfg.recognizer);
        faceParseDetectSize(qEnvironmentVariable("MORFPHOTO_FACES_DETECT_SIZE"), &fcfg.detectSize);
        const int envThreads = qEnvironmentVariableIntValue("MORFPHOTO_FACES_THREADS");
        fcfg.threads = envThreads > 0 ? std::clamp(envThreads, 1, 16) : 1;

        m_faceService = std::make_unique<FaceService>(
            std::move(fcfg),
            [this](const QString& path, int edge) -> QByteArray {
                auto reader = thumbnailReader(/*requireCache=*/false, /*prewarm=*/false, edge);
                return reader ? reader(path) : QByteArray{};
            },
            [this]() -> bool {
                QMutexLocker lock(&m_stateMutex);
                return m_indexing;
            });
        m_faceService->start();
    }
    return true;
}

void PhotoModule::startWatcher() {
    m_realtimeRetry = new QTimer(this);
    m_realtimeRetry->setSingleShot(true);
    m_realtimeRetry->setInterval(1000);
    connect(m_realtimeRetry, &QTimer::timeout, this, &PhotoModule::submitRealtime);

    m_watcherThread = new QThread(this);
    m_watcher = new FolderWatcher(m_debounceMs, m_probeTimeoutMs);
    m_watcher->moveToThread(m_watcherThread);
    connect(m_watcherThread, &QThread::finished, m_watcher, &QObject::deleteLater);
    connect(m_watcher, &FolderWatcher::scopesChanged, this, [this](const QVector<IndexScope>& scopes) {
        for (const IndexScope& scope : scopes)
            mergeScope(m_pendingRealtime, scope);
        submitRealtime();
    });
    m_watcherThread->start();
    refreshWatcher();
}

void PhotoModule::stopWatcher() {
    if (!m_watcherThread)
        return;
    m_realtimeRetry->stop();
    m_watcher->requestStop();
    m_watcherThread->quit();
    if (!m_watcherThread->wait(15000)) {
        m_watcherThread->terminate();
        m_watcherThread->wait();
    }
    delete m_watcherThread;
    m_watcherThread = nullptr;
    m_watcher = nullptr;
}

void PhotoModule::refreshWatcher() {
    if (!m_watcher || !m_readRepo)
        return;
    QVector<WatchTarget> targets;
    for (const FolderRow& folder : m_readRepo->activeFolders())
        targets.push_back({folder.id, folder.path, folder.recursive});
    FolderWatcher* watcher = m_watcher;
    QMetaObject::invokeMethod(watcher, [watcher, targets]() { watcher->setTargets(targets); },
                              Qt::QueuedConnection);
}

void PhotoModule::submitRealtime() {
    if (m_pendingRealtime.isEmpty())
        return;
    // An active pass might have missed this change. Queue the scope for later.
    if (triggerIndexScopes(IndexMode::Incremental, m_pendingRealtime, QStringLiteral("inotify"))
            .value(QStringLiteral("accepted")).toBool())
        m_pendingRealtime.clear();
    else
        m_realtimeRetry->start();
}

void PhotoModule::stop() {
    m_started.store(false, std::memory_order_release);
    if (m_faceService) {
        m_faceService->stop();
        m_faceService.reset();
    }
    m_thumbnailEnabled.store(false, std::memory_order_release);
    m_prefetchPool.clear();
    m_prefetchPool.waitForDone();
    if (m_thumbnailTimer) {
        delete m_thumbnailTimer;
        m_thumbnailTimer = nullptr;
    }
    if (m_thumbnailWarmPass) {
        m_thumbnailWarmStop->store(true);
        m_thumbnailWarmPass->waitForFinished();
        delete m_thumbnailWarmPass;
        m_thumbnailWarmPass = nullptr;
        m_thumbnailWarmStop.reset();
    }
    if (m_thumbnailSupport)
        m_thumbnailSupport->close();
    stopWatcher();
    if (m_watchTimer) {
        m_watchTimer->stop();
        m_watchTimer->deleteLater();
        m_watchTimer = nullptr;
    }
    // Wait for any active pass to finish before closing the database.
    {
        std::shared_ptr<std::atomic_bool> cancel;
        {
            QMutexLocker lock(&m_stateMutex);
            cancel = m_passCancel;
        }
        if (cancel)
            cancel->store(true, std::memory_order_release);
    }
    if (m_pass.isRunning())
        m_pass.waitForFinished();
    if (m_readRepo) {
        m_readRepo->close();
        delete m_readRepo;
        m_readRepo = nullptr;
    }
}

void PhotoModule::warmThumbnails() {
    if (!m_started.load(std::memory_order_acquire) || m_thumbnailWarmPass)
        return;
    if (!m_exiftoolReady) {
        m_thumbnailTimer->start(10000);
        return;
    }
    {
        QMutexLocker lock(&m_stateMutex);
        if (m_indexing) {
            m_thumbnailTimer->start(1000);
            return;
        }
    }
    // On a small machine, heavy background jobs take turns.
    if (qEnvironmentVariableIntValue("MORFPHOTO_LOW_MEMORY") == 1
        && (clipIsBusy(qEnvironmentVariable("MORFPHOTO_CLIP_DIR").trimmed())
            || (m_faceService && m_faceService->isIndexing()))) {
        m_thumbnailTimer->start(5000);
        return;
    }

    m_thumbnailWarmStop = std::make_shared<std::atomic_bool>(false);
    m_thumbnailWarmPass = new QFutureWatcher<ThumbnailWarmBatch>(this);
    connect(m_thumbnailWarmPass, &QFutureWatcher<ThumbnailWarmBatch>::finished, this, [this] {
        const auto result = m_thumbnailWarmPass->result();
        m_thumbnailWarmPass->deleteLater();
        m_thumbnailWarmPass = nullptr;
        m_thumbnailWarmStop.reset();
        m_thumbnailChecked.fetch_add(result.checked, std::memory_order_relaxed);
        const qint64 currentWrites = m_thumbnailWrites->load(std::memory_order_relaxed);
        if (result.cached >= 0) {
            const qint64 writesDuringWarm = qMax<qint64>(0, currentWrites - result.writesAtCount);
            m_thumbnailCached.store(result.cached + writesDuringWarm, std::memory_order_relaxed);
            m_thumbnailCountedAt = QDateTime::currentMSecsSinceEpoch();
        } else {
            const qint64 prevCached = m_thumbnailCached.load(std::memory_order_relaxed);
            const qint64 delta = currentWrites - m_thumbnailLastWrites;
            if (prevCached >= 0 && delta > 0)
                m_thumbnailCached.store(prevCached + delta, std::memory_order_relaxed);
        }
        m_thumbnailLastWrites = currentWrites;
        m_thumbnailCaughtUp.store(!result.more, std::memory_order_relaxed);
        if (m_thumbnailTimer)
            m_thumbnailTimer->start(result.more ? 250 : 10000);
    });
    const bool needCount = m_thumbnailCached.load(std::memory_order_relaxed) < 0 ||
                           (QDateTime::currentMSecsSinceEpoch() - m_thumbnailCountedAt >= 600000);
    auto future = QtConcurrent::run([dbPath = m_dbPath, stop = m_thumbnailWarmStop,
                                    read = thumbnailReader(true, true), workers = m_thumbnailWorkers,
                                    writes = m_thumbnailWrites, count = needCount,
                                    root = qEnvironmentVariable("MORFPHOTO_THUMBNAIL_CACHE_DIR")] {
        ThumbnailWarmBatch result;
        const QStorageInfo disk(root);
        if (!QDir::isAbsolutePath(root) || !QDir(root).exists())
            return result;
        if (count) {
            QDirIterator files(root, {QStringLiteral("*.jpg")}, QDir::Files | QDir::NoSymLinks,
                               QDirIterator::Subdirectories);
            qint64 cached = 0;
            while (!stop->load() && files.hasNext()) {
                files.next();
                ++cached;
            }
            if (stop->load())
                return result;
            result.cached = cached;
            result.writesAtCount = writes->load(std::memory_order_relaxed);
        }
        if (!disk.isValid() || disk.bytesAvailable() < kMinThumbnailFreeBytes)
            return result;
        PhotoRepository repo(QStringLiteral("morfphoto:thumbnail-warmer"));
        if (!repo.open(dbPath, /*readOnly=*/true))
            return result;
        const QString checkpoint = QDir(root).filePath(QStringLiteral(".warm-through-") + QString::fromLatin1(kThumbnailWarmVersion));
        qint64 cursor = 0;
        {
            QFile input(checkpoint);
            if (input.open(QIODevice::ReadOnly))
                cursor = qMax(qint64(0), input.read(32).toLongLong());
        }
        if (const qint64 lastId = repo.lastPhotoId(); lastId >= 0 && lastId < cursor)
            cursor = 0;
        const auto candidates = repo.thumbnailCandidates(cursor, 32 * workers);
        repo.close();
        std::atomic<qsizetype> next{0};
        const auto warm = [&] {
            while (!stop->load()) {
                const qsizetype index = next.fetch_add(1);
                if (index >= candidates.size())
                    return;
                read(candidates.at(index).second);
            }
        };
        // Use one SQLite reader. Workers process already-loaded paths and finish
        // their current reads before the checkpoint.
        std::vector<std::future<void>> readers;
        const qsizetype lanes = qMin<qsizetype>(workers, candidates.size());
        for (qsizetype lane = 1; lane < lanes; ++lane)
            readers.push_back(std::async(std::launch::async | std::launch::deferred, warm));
        warm();
        for (auto& reader : readers)
            reader.get();
        result.checked = qMin(next.load(), candidates.size());
        result.more = !candidates.isEmpty();
        if (result.checked > 0) {
            QSaveFile output(checkpoint);
            const QByteArray contents = QByteArray::number(candidates.at(result.checked - 1).first);
            if (!output.open(QIODevice::WriteOnly) || output.write(contents) != contents.size() ||
                !output.commit())
                result.more = false;
        }
        return result;
    });
    m_thumbnailWarmPass->setFuture(future);
}

// --- Indexing ---------------------------------------------------------------

QJsonObject PhotoModule::triggerIndex(IndexMode mode, const QVector<int>& folderIds,
                                      const QString& trigger) {
    return startPass(mode, folderIds, {}, trigger);
}

QJsonObject PhotoModule::triggerIndexScopes(IndexMode mode, const QVector<IndexScope>& scopes,
                                            const QString& trigger) {
    return startPass(mode, {}, scopes, trigger);
}

QJsonObject PhotoModule::startPass(IndexMode mode, const QVector<int>& folderIds,
                                   const QVector<IndexScope>& scopes, const QString& trigger) {
    std::shared_ptr<std::atomic_bool> cancel;
    {
        QMutexLocker lock(&m_stateMutex);
        if (m_indexing) {
            // Allow one active pass and reject overlapping requests.
            QJsonObject o;
            o["accepted"]   = false;
            o["state"]      = QStringLiteral("already_running");
            o["started_at"] = m_startedAt;
            return o;
        }
        cancel = std::make_shared<std::atomic_bool>(false);
        m_passCancel = cancel;
        m_indexing  = true;
        m_startedAt = nowIso();
        m_startedAtEpoch = QDateTime::currentSecsSinceEpoch();
        m_lastError.clear();
        // Clear progress before starting a pass so previous counts are hidden.
        m_progFoldersTotal = 0;
        m_progFoldersDone  = 0;
        m_progFilesSeen    = 0;
        m_progFilesTotal   = -1;
        m_progFilesTotalFinal = false;
        m_progPhase        = QStringLiteral("indexing");
        m_progCurrentFolder.clear();
    }

    if (m_thumbnailWarmStop)
        m_thumbnailWarmStop->store(true);
    m_pass = QtConcurrent::run([this, mode, folderIds, scopes, trigger, cancel]() {
        doPass(mode, folderIds, scopes, trigger, cancel);
    });

    QJsonObject o;
    o["accepted"] = true;
    o["state"]    = QStringLiteral("indexing");
    return o;
}

void PhotoModule::doPass(IndexMode mode, QVector<int> folderIds, QVector<IndexScope> scopes,
                         QString trigger, std::shared_ptr<std::atomic_bool> cancel) {
    int pass;
    QStringList roots;
    {
        QMutexLocker lock(&m_stateMutex);
        pass = ++m_passCounter;
        // Copy roots under lock because the HTTP thread can add a source as a
        // pass starts. The pass uses this snapshot.
        roots = m_roots;
    }
    QString error;
    {
        // The indexing thread owns its database connection and ExifTool process.
        PhotoRepository repo(QStringLiteral("morfphoto:index:%1").arg(pass));
        if (repo.open(m_dbPath)) {
            ExifExtractor extractor(m_exiftoolBinary, m_stayOpen);
            extractor.setLibraryTags(m_library);
            // With several readers every file goes through extractBatch(), whose lanes start
            // their own processes; opening this one too would leave it idle for the pass.
            if (m_exifWorkers <= 1)
                extractor.open();
            Indexer indexer(&repo, &extractor, roots, m_probeTimeoutMs);
            indexer.setLibraryEnabled(m_library);
            indexer.setExifWorkers(m_exifWorkers);
            indexer.setCancelToken(cancel);
            // Indexer reports from this thread. Copy progress under lock for
            // observableState() on the HTTP thread.
            indexer.setProgressCallback([this](const IndexProgress& p) {
                QMutexLocker lock(&m_stateMutex);
                m_progFoldersDone   = p.foldersDone;
                m_progFoldersTotal  = p.foldersTotal;
                m_progFilesSeen     = p.filesSeen;
                m_progFilesTotal    = p.filesTotal;
                m_progFilesTotalFinal = p.filesTotalFinal;
                m_progPhase         = p.phase;
                m_progCurrentFolder = p.currentFolder;
            });
            if (!scopes.isEmpty())
                indexer.runScopes(mode, scopes, trigger);
            else
                indexer.run(mode, folderIds, trigger);
            extractor.close();
            const QJsonObject st = indexer.state();
            if (!st.value(QStringLiteral("last_error")).isNull())
                error = st.value(QStringLiteral("last_error")).toString();
        } else {
            error = QStringLiteral("could not open the database for this pass");
        }
    }
    qint64 startEpoch = 0, filesSeen = 0;
    int    foldersTotal = 0;
    {
        QMutexLocker lock(&m_stateMutex);
        m_indexing = false;
        m_passCancel.reset();
        m_lastError = error;
        m_lastFoldersTotal = m_progFoldersTotal;
        startEpoch   = m_startedAtEpoch;
        filesSeen    = m_progFilesSeen;
        foldersTotal = m_progFoldersTotal;
    }
    m_writeEpoch.fetch_add(1, std::memory_order_release);

    // Report completed activity to morfAnalytics per activity/1 §6.
    // This is best-effort, outside the lock, with a short deadline on the
    // indexing worker after the pass.
    reportIndexActivity(startEpoch, filesSeen, foldersTotal, error);
}

QJsonObject PhotoModule::observableState() const {
    QMutexLocker lock(&m_stateMutex);
    QJsonObject o;
    o["state"]      = m_indexing ? QStringLiteral("indexing") : QStringLiteral("idle");
    o["started_at"] = m_indexing ? QJsonValue(m_startedAt) : QJsonValue(QJsonValue::Null);

    // The folder total provides a stable denominator and file counts show
    // progress within large folders. current_folder is null at startup.
    if (m_indexing) {
        QJsonObject prog;
        prog["phase"]          = m_progPhase.isEmpty()
                                     ? QStringLiteral("indexing")
                                     : m_progPhase;
        prog["folders_total"]  = m_progFoldersTotal;
        prog["folders_done"]   = m_progFoldersDone;
        prog["files_seen"]     = static_cast<double>(m_progFilesSeen);
        prog["current_folder"] = m_progCurrentFolder.isEmpty()
                                     ? QJsonValue(QJsonValue::Null)
                                     : QJsonValue(m_progCurrentFolder);
        prog["files_total_final"] = m_progFilesTotalFinal;
        if (m_progFilesTotal >= 0) {
            prog["files_total"] = static_cast<double>(m_progFilesTotal);
            if (m_progFilesTotal == 0) {
                prog["percent"] = m_progFilesTotalFinal ? 100.0 : 0.0;
            } else {
                double pct = 100.0 * double(m_progFilesSeen) / double(m_progFilesTotal);
                // Cap progress below 100% until the file total is final.
                if (!m_progFilesTotalFinal && pct > 99.0)
                    pct = 99.0;
                prog["percent"] = qRound(pct * 10.0) / 10.0;
            }
        } else {
            prog["files_total"] = QJsonValue(QJsonValue::Null);
            prog["percent"]     = QJsonValue(QJsonValue::Null);
        }
        o["progress"] = prog;
    }

    // Report whether periodic indexing is active and its frequency.
    // m_intervalMs is immutable after construction.
    QJsonObject watch;
    watch["auto"]        = (m_intervalMs > 0);
    watch["interval_ms"] = m_intervalMs;
    watch["scan_on_startup"] = m_intervalMs > 0 && m_scanOnStartup;
    if (m_watcher)
        watch["realtime"] = m_watcher->statusJson();
    o["watch"] = watch;

    // Report ExifTool availability. If missing, files are still indexed
    // and EXIF metadata is empty.
    QJsonObject exif;
    exif["available"] = m_exiftoolReady;
    exif["binary"]    = m_exiftoolBinary;
    exif["workers"]   = m_exifWorkers;
    exif["detail"]    = m_exiftoolDetail.isEmpty() ? QJsonValue(QJsonValue::Null)
                                                   : QJsonValue(m_exiftoolDetail);
    o["exiftool"] = exif;

    // Prioritize the last pass error. Otherwise report missing ExifTool so
    // its persistent extraction failure is visible.
    QString err = m_lastError;
    if (err.isEmpty() && !m_exiftoolReady)
        err = QStringLiteral("ExifTool not found (%1): photos are indexed but "
                             "EXIF metadata is unavailable. Install "
                             "libimage-exiftool-perl.").arg(m_exiftoolBinary);
    o["last_error"] = err.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(err);
    return o;
}

QJsonObject PhotoModule::activityJson() const {
    // Return active progress for activity/1 or an empty object when idle
    // so /status omits it. Use the same locked state as observableState().
    QMutexLocker lock(&m_stateMutex);
    if (!m_indexing)
        return {};
    QJsonObject a;
    a["type"]  = QStringLiteral("indexation");
    a["state"] = QStringLiteral("running");
    if (m_startedAtEpoch > 0)
        a["started_at"] = static_cast<double>(m_startedAtEpoch);
    a["current"] = static_cast<double>(m_progFilesSeen);
    if (m_progFilesTotal >= 0) {
        a["total"] = static_cast<double>(m_progFilesTotal);
        double pct;
        if (m_progFilesTotal == 0) {
            pct = m_progFilesTotalFinal ? 100.0 : 0.0;
        } else {
            pct = 100.0 * double(m_progFilesSeen) / double(m_progFilesTotal);
            // Cap progress below 100% until the file total is final.
            if (!m_progFilesTotalFinal && pct > 99.0)
                pct = 99.0;
        }
        a["progress_percent"] = qRound(pct * 10.0) / 10.0;
    }
    if (!m_progCurrentFolder.isEmpty())
        a["detail"] = m_progCurrentFolder;
    return a;
}

void PhotoModule::reportIndexActivity(qint64 startEpoch, qint64 filesSeen,
                                      int foldersTotal, const QString& error) const {
    // Prefer the environment URL over the shared administrator file, as in
    // morfDeploy. Skip reporting if neither specifies a destination.
    QString url = qEnvironmentVariable("MORFANALYTICS_ACTIVITY_URL").trimmed();
    if (url.isEmpty()) {
        QFile f(QStringLiteral("/etc/morfsystem/monitor-activity-url"));
        if (f.exists() && f.open(QIODevice::ReadOnly | QIODevice::Text))
            url = QString::fromUtf8(f.readAll()).trimmed();
    }
    if (url.isEmpty())
        return;

    const qint64 end   = QDateTime::currentSecsSinceEpoch();
    const qint64 start = startEpoch > 0 ? startEpoch : end;

    QJsonObject meta;
    meta["files"]   = static_cast<double>(filesSeen);
    meta["folders"] = foldersTotal;
    if (!error.isEmpty())
        meta["error"] = error;

    QJsonObject payload;
    payload["type"]     = QStringLiteral("indexation");
    payload["project"]  = QStringLiteral("morfPhoto");
    payload["machine"]  = QHostInfo::localHostName();
    payload["start_ts"] = static_cast<double>(start);
    payload["end_ts"]   = static_cast<double>(end);
    payload["status"]   = error.isEmpty() ? QStringLiteral("success")
                                          : QStringLiteral("failed");
    payload["metadata"] = meta;

    // Use a synchronous POST with a short timeout after indexing completes.
    // The local QNAM and QEventLoop suspend only the indexing thread.
    QNetworkAccessManager nam;
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
    QNetworkReply* reply = nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timer.start(3000);
    loop.exec();
    if (!reply->isFinished())
        reply->abort();                 // Give up at the deadline.

    if (reply->error() != QNetworkReply::NoError)
        qWarning().noquote() << "Immage Accelerator: could not report activity to morfAnalytics ("
                             << reply->errorString()
                             << ")";
    reply->deleteLater();
}

QJsonObject PhotoModule::catalogCounts(bool indexing) const {
    // A full count of the files table. Clients poll /index/status every few seconds,
    // and on a NAS whose disk is busy one count can take minutes, so reuse a recent
    // one: 10 s idle, 60 s while indexing, as summary() does, and never past the end
    // of a pass or another write (m_writeEpoch). The lock also makes concurrent polls
    // wait for one count instead of each running their own.
    const qint64 ttl = indexing ? 60000 : 10000;
    const quint64 epoch = m_writeEpoch.load(std::memory_order_acquire);
    QMutexLocker lock(&m_countsMutex);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_countsAtMs == 0 || now - m_countsAtMs > ttl || m_countsCache.isEmpty()
            || m_countsEpoch != epoch) {
        PhotoRepository* repo = readRepo();
        if (!repo)
            return m_countsCache;
        const QJsonObject fresh = repo->catalogCounts();
        if (!fresh.isEmpty()) {
            m_countsCache = fresh;
            m_countsAtMs = QDateTime::currentMSecsSinceEpoch();
            m_countsEpoch = epoch;
        }
    }
    return m_countsCache;
}

QJsonObject PhotoModule::indexStatus() const {
    QJsonObject o = observableState();
    const bool indexing = o.value(QStringLiteral("state")).toString() == QStringLiteral("indexing");
    o["catalog"] = catalogCounts(indexing);
    const auto clipRoot = qEnvironmentVariable("MORFPHOTO_CLIP_DIR");
    QJsonObject clipStatus{{"state", clipRoot.isEmpty() ? "disabled" : "starting"}};
    if (!clipRoot.isEmpty()) {
        QFile statusFile(QDir(clipRoot).filePath(QStringLiteral("status.json")));
        if (statusFile.open(QIODevice::ReadOnly)) {
            const auto status = QJsonDocument::fromJson(statusFile.read(4096));
            if (status.isObject())
                clipStatus = status.object();
        }
    }
    o["clip"] = clipStatus;
    o["faces"] = m_faceService
        ? m_faceService->statusJson()
        : QJsonObject{{QStringLiteral("state"), QStringLiteral("disabled")},
                      {QStringLiteral("enabled"), false}};
    const qint64 cachedThumbnails = m_thumbnailCached.load(std::memory_order_relaxed);
    o["thumbnails"] = QJsonObject{
        {"state", !m_thumbnailEnabled.load(std::memory_order_acquire) ? "disabled" : indexing ? "paused" :
                  m_thumbnailCaughtUp.load(std::memory_order_relaxed) ? "idle" : "warming"},
        {"workers", m_thumbnailWorkers},
        {"checked", m_thumbnailChecked.load(std::memory_order_relaxed)},
        {"generated", m_thumbnailWrites->load()},
        // the version of the edited-thumbnail routes, 0 while they take no uploads
        {"edited", m_editedThumbnails && m_uploadsAllowed.load() ? 1 : 0},
        {"cached", cachedThumbnails < 0 ? QJsonValue() : QJsonValue(cachedThumbnails)},
    };
    bool found = false;
    PhotoRepository* repo = readRepo();
    const QJsonObject runRaw = repo ? repo->latestRun(&found) : QJsonObject{};
    if (found) {
        QJsonObject run = runRaw;
        int lastFolders = 0;
        {
            QMutexLocker lock(&m_stateMutex);
            lastFolders = m_lastFoldersTotal;
        }
        if (lastFolders > 0 && !run.contains(QStringLiteral("folders_total")))
            run[QStringLiteral("folders_total")] = lastFolders;
        o["last_run"] = run;
    } else {
        o["last_run"] = QJsonValue(QJsonValue::Null);
    }
    o["catalog_revision"] = catalogRevision();
    // Mirrors can compare catalog identity and high-water mark to determine
    // whether they need to read the feed.
    QString catalogId;
    qint64 highWater = 0;
    if (repo && repo->changeState(&catalogId, &highWater)) {
        o["catalog_id"] = catalogId;
        o["high_water"] = highWater;
    }
    return o;
}

QString PhotoModule::catalogRevision() const {
    PhotoRepository* repo = readRepo();
    if (!repo)
        return {};
    const quint64 epoch = m_writeEpoch.load(std::memory_order_acquire);
    const qint64 dataVer = repo->dataVersion();
    {
        QMutexLocker lock(&m_catalogRevMutex);
        if (m_catalogRevEpoch == epoch && m_catalogRevDataVer == dataVer && !m_catalogRevValue.isEmpty())
            return m_catalogRevValue;
    }
    const QString rev = repo->catalogRevision();
    {
        QMutexLocker lock(&m_catalogRevMutex);
        m_catalogRevEpoch = epoch;
        m_catalogRevDataVer = dataVer;
        m_catalogRevValue = rev;
    }
    return rev;
}

// --- Reads ------------------------------------------------------------------

QJsonObject PhotoModule::summary() const {
    PhotoRepository* repo = readRepo();
    if (!repo)
        return {};
    // Cache the summary for 10 seconds while idle and 60 during indexing.
    // DISTINCT and directory joins caused repeated PhotoHub polls to pile up
    // and delay /status and morfMonitor.
    bool indexing;
    {
        QMutexLocker lock(&m_stateMutex);
        indexing = m_indexing;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 ttl = indexing ? 60000 : 10000;
    QMutexLocker summaryLock(&m_summaryMutex);
    if (m_summaryAtMs == 0 || now - m_summaryAtMs > ttl || m_summaryCache.isEmpty()) {
        m_summaryCache = repo->summary();
        m_summaryAtMs  = QDateTime::currentMSecsSinceEpoch();
    }
    return m_summaryCache;
}
QJsonObject PhotoModule::listPhotos(const QVariantMap& filters, int page, int pageSize) const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->listPhotos(filters, page, pageSize) : QJsonObject{};
}
QStringList PhotoModule::directorySample(const QString& directory, int count) const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->directorySample(directory, count) : QStringList{};
}
QJsonObject PhotoModule::getPhoto(int fileId, bool* found) const {
    PhotoRepository* repo = readRepo();
    if (!repo) { if (found) *found = false; return {}; }
    return repo->getPhoto(fileId, found);
}
QJsonArray PhotoModule::cameras() const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->distinctCameras() : QJsonArray{};
}
QJsonArray PhotoModule::lenses() const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->distinctLenses() : QJsonArray{};
}
QJsonArray PhotoModule::focals() const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->distinctFocals() : QJsonArray{};
}
QJsonArray PhotoModule::years() const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->years() : QJsonArray{};
}
QJsonObject PhotoModule::photoDataset() const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->photoDataset() : QJsonObject{};
}

// --- Library ----------------------------------------------------------------

QJsonObject PhotoModule::cachedLibraryQuery(PhotoRepository* repo, const QString& key,
                                             const std::function<QJsonObject()>& compute) const {
    const quint64 epoch = m_writeEpoch.load(std::memory_order_acquire);
    const qint64 dataVer = repo->dataVersion();
    {
        QMutexLocker lock(&m_libraryCacheMutex);
        for (auto it = m_libraryCache.begin(); it != m_libraryCache.end(); ++it) {
            if (it->writeEpoch == epoch && it->dataVersion == dataVer && it->key == key) {
                m_libraryCache.splice(m_libraryCache.begin(), m_libraryCache, it);
                return it->value;
            }
        }
    }
    const QJsonObject result = compute();
    {
        QMutexLocker lock(&m_libraryCacheMutex);
        for (auto it = m_libraryCache.begin(); it != m_libraryCache.end(); ++it) {
            if (it->writeEpoch == epoch && it->dataVersion == dataVer && it->key == key) {
                m_libraryCache.splice(m_libraryCache.begin(), m_libraryCache, it);
                return result;
            }
        }
        m_libraryCache.push_front({epoch, dataVer, key, result});
        if (m_libraryCache.size() > 16)
            m_libraryCache.pop_back();
    }
    return result;
}

QJsonObject PhotoModule::librarySubfolders(const QString& folder) const {
    PhotoRepository* repo = readRepo();
    if (!repo)
        return {};
    return cachedLibraryQuery(repo, QStringLiteral("S:") + folder,
                              [&]() { return repo->librarySubfolders(folder); });
}

std::shared_ptr<const LibraryIdList> PhotoModule::cachedLibraryIds(
    PhotoRepository* repo, quint64 epoch, qint64 dataVer, const QString& key,
    const LibraryFilter& filter) const {
    {
        QMutexLocker lock(&m_libraryIdCacheMutex);
        for (auto it = m_libraryIdCache.begin(); it != m_libraryIdCache.end(); ++it) {
            if (it->writeEpoch == epoch && it->dataVersion == dataVer && it->key == key) {
                m_libraryIdCache.splice(m_libraryIdCache.begin(), m_libraryIdCache, it);
                return it->list;
            }
        }
    }
    auto fresh = std::make_shared<LibraryIdList>(repo->libraryIdList(filter));
    {
        QMutexLocker lock(&m_libraryIdCacheMutex);
        for (auto it = m_libraryIdCache.begin(); it != m_libraryIdCache.end(); ++it) {
            if (it->writeEpoch == epoch && it->dataVersion == dataVer && it->key == key) {
                m_libraryIdCache.splice(m_libraryIdCache.begin(), m_libraryIdCache, it);
                return it->list;
            }
        }
        m_libraryIdCache.push_front({epoch, dataVer, key, fresh});
        if (m_libraryIdCache.size() > 8)
            m_libraryIdCache.pop_back();
    }
    return fresh;
}

void PhotoModule::scheduleLibraryPagePrefetch(quint64 epoch, qint64 dataVer,
                                              const QString& filterKey,
                                              std::shared_ptr<const LibraryIdList> ids,
                                              int nextPage, int pageSize, bool skipTotal) const {
    if (!m_started.load(std::memory_order_acquire) || !ids || nextPage < 1 || pageSize < 1)
        return;
    const qint64 nextOffset = static_cast<qint64>(nextPage - 1) * pageSize;
    if (nextOffset >= ids->ids.size())
        return;

    const QString prefetchKey = QStringLiteral("%1|%2|%3|%4|%5|%6")
                                    .arg(epoch).arg(dataVer).arg(filterKey)
                                    .arg(nextPage).arg(pageSize).arg(skipTotal ? 1 : 0);
    {
        QMutexLocker lock(&m_libraryPageCacheMutex);
        for (const auto& entry : m_libraryPageCache) {
            if (entry.writeEpoch == epoch && entry.dataVersion == dataVer
                && entry.filterKey == filterKey && entry.page == nextPage
                && entry.pageSize == pageSize && entry.skipTotal == skipTotal)
                return;
        }
        if (m_prefetchInFlightKey == prefetchKey)
            return;
        m_prefetchInFlightKey = prefetchKey;
    }

    m_prefetchPool.start([this, epoch, dataVer, filterKey, ids = std::move(ids),
                          nextPage, pageSize, skipTotal, prefetchKey]() {
        auto clearInFlight = [this, &prefetchKey]() {
            QMutexLocker lock(&m_libraryPageCacheMutex);
            if (m_prefetchInFlightKey == prefetchKey)
                m_prefetchInFlightKey.clear();
        };
        if (!m_started.load(std::memory_order_acquire)
            || m_writeEpoch.load(std::memory_order_acquire) != epoch) {
            clearInFlight();
            return;
        }
        PhotoRepository* bgRepo = readRepo();
        if (!bgRepo || bgRepo->dataVersion() != dataVer) {
            clearInFlight();
            return;
        }
        const QJsonObject obj = bgRepo->libraryListFromCache(
            *ids, nextPage, pageSize, QString(), nullptr, skipTotal);
        if (!m_started.load(std::memory_order_acquire)
            || m_writeEpoch.load(std::memory_order_acquire) != epoch) {
            clearInFlight();
            return;
        }
        const QByteArray json = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        const bool hasMore = obj.value(QStringLiteral("has_more")).toBool();
        {
            QMutexLocker lock(&m_libraryPageCacheMutex);
            if (m_prefetchInFlightKey == prefetchKey)
                m_prefetchInFlightKey.clear();
            for (auto it = m_libraryPageCache.begin(); it != m_libraryPageCache.end(); ++it) {
                if (it->writeEpoch == epoch && it->dataVersion == dataVer
                    && it->filterKey == filterKey && it->page == nextPage
                    && it->pageSize == pageSize && it->skipTotal == skipTotal) {
                    m_libraryPageCache.splice(m_libraryPageCache.begin(), m_libraryPageCache, it);
                    return;
                }
            }
            m_libraryPageCache.push_front(
                {epoch, dataVer, filterKey, nextPage, pageSize, skipTotal, hasMore, json});
            while (m_libraryPageCache.size() > 2)
                m_libraryPageCache.pop_back();
        }
    });
}

QJsonObject PhotoModule::libraryList(const LibraryFilter& filter, int page, int pageSize,
                                     const QString& cursor, bool* cursorValid,
                                     bool skipTotal) const {
    PhotoRepository* repo = readRepo();
    if (!repo) {
        if (cursorValid)
            *cursorValid = true;
        return QJsonObject{};
    }

    const quint64 epoch = m_writeEpoch.load(std::memory_order_acquire);
    const qint64 dataVer = repo->dataVersion();
    const QString key = serializeLibraryFilter(filter);

    if (cursor.isEmpty()) {
        const auto ids = cachedLibraryIds(repo, epoch, dataVer, key, filter);
        return repo->libraryListFromCache(*ids, page, pageSize, cursor, cursorValid, skipTotal);
    }

    std::shared_ptr<const LibraryIdList> cached;
    {
        QMutexLocker lock(&m_libraryIdCacheMutex);
        for (auto it = m_libraryIdCache.begin(); it != m_libraryIdCache.end(); ++it) {
            if (it->writeEpoch == epoch && it->dataVersion == dataVer && it->key == key) {
                m_libraryIdCache.splice(m_libraryIdCache.begin(), m_libraryIdCache, it);
                cached = it->list;
                break;
            }
        }
    }
    if (cached) {
        bool cacheMiss = false;
        const QJsonObject res = repo->libraryListFromCache(
            *cached, page, pageSize, cursor, cursorValid, skipTotal, &cacheMiss);
        if (!cacheMiss)
            return res;
    }

    return repo->libraryList(filter, page, pageSize, cursor, cursorValid, skipTotal);
}

QByteArray PhotoModule::libraryListJson(const LibraryFilter& filter, int page, int pageSize,
                                        const QString& cursor, bool* cursorValid,
                                        bool skipTotal) const {
    PhotoRepository* repo = readRepo();
    if (!repo) {
        if (cursorValid)
            *cursorValid = true;
        return QByteArrayLiteral("{}");
    }

    if (!cursor.isEmpty()) {
        const QJsonObject obj = libraryList(filter, page, pageSize, cursor, cursorValid, skipTotal);
        if (cursorValid && !*cursorValid)
            return {};
        return QJsonDocument(obj).toJson(QJsonDocument::Compact);
    }

    if (cursorValid)
        *cursorValid = true;

    const int boundedPage = qBound(1, page, 1000000);
    const int boundedPageSize = qMax(1, pageSize);
    const quint64 epoch = m_writeEpoch.load(std::memory_order_acquire);
    const qint64 dataVer = repo->dataVersion();
    const QString key = serializeLibraryFilter(filter);

    {
        QMutexLocker lock(&m_libraryPageCacheMutex);
        for (auto it = m_libraryPageCache.begin(); it != m_libraryPageCache.end(); ++it) {
            if (it->writeEpoch == epoch && it->dataVersion == dataVer
                && it->filterKey == key && it->page == boundedPage
                && it->pageSize == boundedPageSize && it->skipTotal == skipTotal) {
                const QByteArray hit = it->json;
                const bool hasMore = it->hasMore;
                m_libraryPageCache.splice(m_libraryPageCache.begin(), m_libraryPageCache, it);
                lock.unlock();
                if (hasMore) {
                    const auto ids = cachedLibraryIds(repo, epoch, dataVer, key, filter);
                    scheduleLibraryPagePrefetch(epoch, dataVer, key, ids,
                                                boundedPage + 1, boundedPageSize, skipTotal);
                }
                return hit;
            }
        }
    }

    const auto ids = cachedLibraryIds(repo, epoch, dataVer, key, filter);
    const QJsonObject obj = repo->libraryListFromCache(
        *ids, boundedPage, boundedPageSize, QString(), nullptr, skipTotal);
    const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    const bool hasMore = obj.value(QStringLiteral("has_more")).toBool();
    {
        QMutexLocker lock(&m_libraryPageCacheMutex);
        m_libraryPageCache.push_front(
            {epoch, dataVer, key, boundedPage, boundedPageSize, skipTotal, hasMore, bytes});
        while (m_libraryPageCache.size() > 2)
            m_libraryPageCache.pop_back();
    }
    if (hasMore) {
        scheduleLibraryPagePrefetch(epoch, dataVer, key, ids,
                                    boundedPage + 1, boundedPageSize, skipTotal);
    }
    return bytes;
}

QJsonObject PhotoModule::libraryFacets(const LibraryFilter& filter) const {
    PhotoRepository* repo = readRepo();
    if (!repo)
        return {};
    return cachedLibraryQuery(repo, serializeLibraryFilter(filter),
                              [&]() { return repo->libraryFacets(filter); });
}
QJsonObject PhotoModule::libraryPhoto(int fileId, bool* found) const {
    PhotoRepository* repo = readRepo();
    if (!repo) { if (found) *found = false; return {}; }
    return repo->libraryPhoto(fileId, found);
}

QJsonArray PhotoModule::libraryPhotos(const QVector<int>& fileIds, bool withRaw) const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->libraryPhotos(fileIds, withRaw) : QJsonArray{};
}

QJsonObject PhotoModule::libraryChanges(qint64 afterSeq, qint64 afterId, int limit) const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->libraryChanges(afterSeq, afterId, limit) : QJsonObject{};
}

bool PhotoModule::changeState(QString* catalogId, qint64* highWater) const {
    PhotoRepository* repo = readRepo();
    return repo && repo->changeState(catalogId, highWater);
}

// --- Photographic context (morfphoto-context/2) ------------------------------

QJsonArray PhotoModule::listContexts(const QString& status) const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->listContexts(status) : QJsonArray{};
}

QJsonObject PhotoModule::getContext(const QString& directory) const {
    PhotoRepository* repo = readRepo();
    if (!repo) return {};
    return repo->getContext(directory);
}

bool PhotoModule::putContext(const QString& directory, const QString& context,
                             const QString& subject, const QVariant& motif,
                             const QVariant& description, QJsonObject* out, QString* error) {
    if (!m_readRepo) { if (error) *error = QStringLiteral("database is not open"); return false; }

    // Write .morfphoto.json only within an allowed root.
    if (matchingRoot(directory).isEmpty()) {
        if (error) *error = QStringLiteral("directory %1 is not under an allowed root").arg(directory);
        return false;
    }
    // Require both context and subject to use the v2 vocabulary when writing.
    // Existing sidecars can contain unknown values.
    const QString ctx  = context.trimmed().toUpper();
    const QString subj = subject.trimmed().toUpper();
    if (!ContextFile::isKnownContext(ctx)) {
        if (error) *error = QStringLiteral("invalid context: %1").arg(context);
        return false;
    }
    if (!ContextFile::isKnownSubject(subj)) {
        if (error) *error = QStringLiteral("invalid subject: %1").arg(subject);
        return false;
    }
    // A directory must contain indexed, present photos to be qualified.
    if (!m_readRepo->directoryHasPhotos(directory)) {
        if (error) *error = QStringLiteral("unknown directory or no indexed photos: %1").arg(directory);
        return false;
    }
    // Probe availability before writing so an unavailable source returns
    // promptly instead of blocking the HTTP worker for the CIFS timeout.
    if (!probeAccessible(directory, m_probeTimeoutMs)) {
        if (error) *error = QStringLiteral("source is unreachable (asleep or disconnected?): "
                                           "could not write context in %1").arg(directory);
        return false;
    }

    // Preserve an existing created timestamp and refresh updated.
    const QString nowLocal = QDateTime::currentDateTime().toString(Qt::ISODate);
    const QJsonObject existing = m_readRepo->getContext(directory);
    const QJsonValue createdV = existing.value(QStringLiteral("created"));
    const QString created = (createdV.isString() && !createdV.toString().isEmpty())
        ? createdV.toString() : nowLocal;

    const QByteArray bytes = ContextFile::serialize(ctx, subj, motif, description,
                                                    created, nowLocal);
    QString werr;
    if (!ContextFile::write(directory, bytes, &werr)) {
        if (error) *error = QStringLiteral("could not write context: %1").arg(werr);
        return false;
    }

    // Update the projection immediately using the written file's mtime.
    const QString filePath = QDir(directory).filePath(ContextFile::fileName());
    FolderContext fc;
    fc.directory   = directory;
    fc.schema      = 2;
    fc.context     = ctx;
    fc.subject     = subj;
    fc.motif       = motif;
    fc.description = description;
    fc.created     = created;
    fc.updated     = nowLocal;
    fc.sourceMtime = QFileInfo(filePath).lastModified().toSecsSinceEpoch();
    fc.status      = QStringLiteral("ok");
    m_readRepo->upsertContext(fc);
    m_writeEpoch.fetch_add(1, std::memory_order_release);

    if (out) *out = m_readRepo->getContext(directory);
    return true;
}

std::function<QByteArray(const QString&)> PhotoModule::thumbnailReader(bool requireCache, bool prewarm, int targetEdge) const {
    const QString cacheRoot = qEnvironmentVariable("MORFPHOTO_THUMBNAIL_CACHE_DIR");
    qint64 shardBytes = 8LL * 1024 * 1024;
    bool hasMaxMb = false;
    const int maxMb = qEnvironmentVariableIntValue("MORFPHOTO_THUMBNAIL_MAX_MB", &hasMaxMb);
    if (hasMaxMb && maxMb > 0)
        shardBytes = qMax<qint64>(2LL * 1024 * 1024, (qint64(maxMb) * 1024LL * 1024LL) / 4096LL);

    QStringList roots;
    bool ready = false;
    std::shared_ptr<ThumbnailSupport> support;
    {
        QMutexLocker lock(&m_stateMutex);
        roots = m_roots;
        ready = m_exiftoolReady;
        support = m_thumbnailSupport;
    }
    if (!support)
        support = std::make_shared<ThumbnailSupport>(m_exiftoolBinary, m_stayOpen, m_thumbnailWorkers);

    QStringList cleanedRoots;
    cleanedRoots.reserve(roots.size());
    for (const QString& root : roots) {
        if (!root.isEmpty())
            cleanedRoots.push_back(QDir::cleanPath(root));
    }
    const QStringList normalizedRoots = normalizeRoots(roots);

    return [cleanedRoots, normalizedRoots, ready, probeMs = m_probeTimeoutMs,
            cacheRoot, shardBytes, requireCache, prewarm, targetEdge,
            writes = m_thumbnailWrites, support](const QString& path) -> QByteArray {
        if (path.isEmpty() || !QDir::isAbsolutePath(path) || path.contains(QChar::Null))
            return {};
        const bool cacheEnabled = QDir::isAbsolutePath(cacheRoot) && QDir(cacheRoot).exists();
        if (requireCache && !cacheEnabled)
            return {};

        const QString cleanPath = QDir::cleanPath(path);
        if (isVideoExtension(QLatin1Char('.') + QFileInfo(cleanPath).suffix()))
            return {};
        QString matchingRoot;
        for (const QString& root : cleanedRoots) {
            if (root == QLatin1String("/")) {
                matchingRoot = root;
                break;
            }
            if (cleanPath.startsWith(root + QLatin1Char('/'))) {
                matchingRoot = root;
                break;
            }
        }
        if (matchingRoot.isEmpty()) {
            for (const QString& root : normalizedRoots) {
                if (root == QLatin1String("/")) {
                    matchingRoot = root;
                    break;
                }
                if (cleanPath.startsWith(root + QLatin1Char('/'))) {
                    matchingRoot = root;
                    break;
                }
            }
        }
        if (matchingRoot.isEmpty() || !support->cachedProbeAccessible(matchingRoot, probeMs))
            return {};

        const QFileInfo file(cleanPath);
        const bool contained = file.isSymLink()
            ? isPathWithinNormalizedRoots(normalizePath(file.absoluteFilePath()), normalizedRoots)
            : support->cachedIsDirWithinRoots(file.absolutePath(), normalizedRoots);
        if (!contained || !file.isFile())
            return {};

        const qint64 size = file.size();
        const auto modified = file.lastModified();
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(file.absoluteFilePath().toUtf8());
        hash.addData(QByteArray::number(size).prepend('\0'));
        hash.addData(QByteArray::number(modified.toMSecsSinceEpoch()).prepend('\0'));
        const QByteArray key = hash.result().toHex();
        const QDir shard(cacheRoot + '/' + QString::fromLatin1(key.left(2)) + '/' +
                         QString::fromLatin1(key.mid(2, 1)));
        const QString stem = QString::fromLatin1(key);
        const QString legacy = shard.filePath(stem + QStringLiteral(".jpg"));
        const bool jpegSource = fileTypeFor(QLatin1Char('.') + file.suffix()) == QLatin1String("jpeg");
        const auto cachePath = [&](const char* version) {
            return shard.filePath(stem + '-' + QString::fromLatin1(version) + QStringLiteral(".jpg"));
        };
        const bool rasterSource = !jpegSource && isRasterStill(file.suffix());
        const bool standard = targetEdge == kThumbnailEdge;
        const QByteArray variant = QByteArray(jpegSource ? "grid-variant-v1-"
                                              : rasterSource ? "grid-raster-variant-v1-"
                                                             : "grid-raw-variant-v2-")
            + QByteArray::number(targetEdge);
        const QString target = cachePath(standard
            ? (jpegSource ? kJpegThumbnailCacheVersion
               : rasterSource ? kRasterThumbnailCacheVersion : kRawThumbnailCacheVersion)
            : variant.constData());
        const QString previous = standard ? cachePath(kThumbnailCacheVersion) : QString{};
        QFile cached(target);
        if (cacheEnabled && cached.open(QIODevice::ReadOnly)) {
            const QByteArray jpeg = cached.read(kMaxThumbnailJpegBytes + 1);
            if (jpeg.size() <= kMaxThumbnailJpegBytes && jpeg.startsWith("\xff\xd8"))
                return jpeg;
        }
        if (requireCache && !prewarm)
            return {};

        QByteArray jpeg;
        if (jpegSource) {
            QImageReader reader(file.absoluteFilePath(), "jpeg");
            jpeg = encodeGridImage(readGridImage(reader, targetEdge));
        } else {
            int edge = 0;
            const QString filePath = file.absoluteFilePath();
            jpeg = readRawGridThumbnail(filePath, targetEdge, &edge);
            if (ready && edge < targetEdge) {
                const int extractTimeoutMs = requireCache ? 3000 : 8000;
                std::optional<int> orientation;
                const auto rawOrientation = [&] {
                    if (!orientation)
                        orientation = support->previewPool.extract(kRawOrientationTag, filePath, extractTimeoutMs).trimmed().toInt();
                    return *orientation;
                };
                for (const auto& tag : {QStringLiteral("-PreviewImage"),
                                        QStringLiteral("-JpgFromRaw"),
                                        QStringLiteral("-ThumbnailImage")}) {
                    if (edge >= targetEdge)
                        break;
                    int previewEdge = 0;
                    auto preview = gridThumbnail(support->previewPool.extract(tag, filePath, extractTimeoutMs),
                                                 &previewEdge, targetEdge, rawOrientation);
                    if (!preview.isEmpty() && previewEdge > edge) {
                        jpeg = std::move(preview);
                        edge = previewEdge;
                    }
                }
            }
            // No embedded preview, or one too small for the grid: decode the pixels.
            if (rasterSource && edge < targetEdge) {
                int rasterEdge = 0;
                auto raster = readRasterGridThumbnail(filePath, targetEdge, &rasterEdge);
                if (!raster.isEmpty() && rasterEdge > edge)
                    jpeg = std::move(raster);
            }
        }
        if (jpeg.isEmpty() || jpeg.size() > kMaxThumbnailJpegBytes)
            return {};

        const QFileInfo now(file.absoluteFilePath());
        if (now.size() != size || now.lastModified() != modified)
            return {};
        if (!cacheEnabled)
            return jpeg;
        const QStorageInfo disk(cacheRoot);
        if (!disk.isValid() || disk.bytesAvailable() < kMinThumbnailFreeBytes ||
            !QDir().mkpath(shard.absolutePath()))
            return jpeg;
        QLockFile lock(shard.filePath(QStringLiteral(".write.lock")));
        if (!lock.tryLock(prewarm ? 100 : 0))
            return jpeg;
        // Retire the old format under the existing shard lock and budget.
        if (standard)
            QFile::remove(legacy);
        const auto entries = shard.entryInfoList({QStringLiteral("*.jpg")}, QDir::Files,
                                                 QDir::Time | QDir::Reversed);
        qint64 bytes = jpeg.size();
        for (const QFileInfo& entry : entries)
            if (entry.absoluteFilePath() != target && entry.absoluteFilePath() != previous)
                bytes += entry.size();
        if (prewarm && bytes > shardBytes)
            return jpeg;
        for (const QFileInfo& entry : entries) {
            if (bytes <= shardBytes)
                break;
            if (entry.absoluteFilePath() != target && entry.absoluteFilePath() != previous &&
                QFile::remove(entry.absoluteFilePath()))
                bytes -= entry.size();
        }
        if (bytes <= shardBytes) {
            QSaveFile output(target);
            if (output.open(QIODevice::WriteOnly) && output.write(jpeg) == jpeg.size() &&
                output.commit()) {
                if (!previous.isEmpty())
                    QFile::remove(previous);
                writes->fetch_add(1);
            }
        }
        return jpeg;
    };
}

std::function<QString(const QString&)> PhotoModule::photoResolver() const {
    QStringList roots;
    std::shared_ptr<ThumbnailSupport> support;
    {
        QMutexLocker lock(&m_stateMutex);
        roots = m_roots;
        support = m_thumbnailSupport;
    }
    return [roots = normalizeRoots(roots), support, probeMs = m_probeTimeoutMs](const QString& path) -> QString {
        if (path.isEmpty() || !support || !QDir::isAbsolutePath(path) || path.contains(QChar::Null))
            return {};
        const QString clean = QDir::cleanPath(path);
        const QString suffix = QLatin1Char('.') + QFileInfo(clean).suffix();
        if (isVideoExtension(suffix)
            || (fileTypeFor(suffix) == QLatin1String("other") && !isExtendedImageExtension(suffix)))
            return {};
        // Where the path leads, links followed, decides; an unreachable root is not waited for.
        for (const QString& root : roots) {
            if ((root == QLatin1String("/") || clean.startsWith(root + QLatin1Char('/')))
                && !support->cachedProbeAccessible(root, probeMs))
                return {};
        }
        const QFileInfo file(clean);
        if (!isPathWithinNormalizedRoots(normalizePath(file.absoluteFilePath()), roots) || !file.isFile())
            return {};
        return clean;
    };
}

bool PhotoModule::deleteContext(const QString& directory, QJsonObject* out, QString* error) {
    if (!m_readRepo) { if (error) *error = QStringLiteral("database is not open"); return false; }
    if (matchingRoot(directory).isEmpty()) {
        if (error) *error = QStringLiteral("directory %1 is not under an allowed root").arg(directory);
        return false;
    }
    // Probe availability before accessing the mount, as in putContext().
    if (!probeAccessible(directory, m_probeTimeoutMs)) {
        if (error) *error = QStringLiteral("source is unreachable (asleep or disconnected?): "
                                           "could not remove context from %1").arg(directory);
        return false;
    }
    QString rerr;
    if (!ContextFile::remove(directory, &rerr)) {
        if (error) *error = QStringLiteral("could not remove context: %1").arg(rerr);
        return false;
    }
    m_readRepo->deleteContextRow(directory);
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    if (out) *out = m_readRepo->getContext(directory);   // status:"unqualified"
    return true;
}

// --- Folders ----------------------------------------------------------------

QJsonArray PhotoModule::listFolders() const {
    PhotoRepository* repo = readRepo();
    return repo ? repo->listFoldersDetail() : QJsonArray{};
}

QJsonArray PhotoModule::allowedRoots() const {
    QStringList roots;
    {
        QMutexLocker lock(&m_stateMutex);
        roots = m_roots;
    }
    QJsonArray arr;
    for (const QString& root : roots)
        arr.append(root);
    return arr;
}

QString PhotoModule::matchingRoot(const QString& path) const {
    QStringList roots;
    {
        QMutexLocker lock(&m_stateMutex);
        roots = m_roots;
    }
    for (const QString& root : roots)
        if (isWithinRoots(path, {root}))
            return root;
    return {};
}

// --- Registered SMB sources -------------------------------------------------

bool PhotoModule::addSource(const QString& host, const QString& share, const QString& username,
                            const QString& password, const QString& hostname, bool writable,
                            QJsonObject* out, QString* error) {
    QJsonObject src;
    QString err;
    if (!m_sourceManager.addSource(host, share, username, password, hostname, writable, &src, &err)) {
        if (error) *error = err;
        if (out) *out = src;
        return false;
    }
    const QString mp = src.value(QStringLiteral("mountpoint")).toString();
    std::shared_ptr<ThumbnailSupport> support;
    {
        QMutexLocker lock(&m_stateMutex);
        if (!m_roots.contains(mp))
            m_roots << mp;
        support = m_thumbnailSupport;
    }
    if (support)
        support->clearDirCache();
    // Reactivate selections disabled before the root existed.
    // PhotoHub starts indexing once the folder is selected.
    reconcileRoots();
    // After the HTTP response, restart only if morfphoto.json changed so
    // the service reloads the new root.
    if (src.value(QStringLiteral("restart_needed")).toBool()) {
        QTimer::singleShot(1500, this, [this]() {
            m_sourceManager.scheduleServiceRestart();
        });
    }
    if (out) *out = src;
    return true;
}

QJsonArray PhotoModule::listSources() const {
    // A soft mount can remain when its host goes offline. The reachable
    // flag uses a bounded probe to detect an unavailable source so PhotoHub
    // can offer to reconfigure it.
    QJsonArray out;
    for (const QJsonValue& v : m_sourceManager.listSources()) {
        QJsonObject o = v.toObject();
        const QString mp = o.value(QStringLiteral("mountpoint")).toString();
        o[QStringLiteral("reachable")] = o.value(QStringLiteral("mounted")).toBool()
            && !mp.isEmpty() && probeAccessible(mp, m_probeTimeoutMs);
        out.append(o);
    }
    return out;
}

bool PhotoModule::helperReady(QJsonObject* out, QString* error) const {
    return m_sourceManager.helperReady(out, error);
}

bool PhotoModule::addFolder(const QString& path, const QVariant& label, bool recursive,
                            bool removable, const QVariant& volumeLabel,
                            QJsonObject* out, QString* error) {
    // Enforce the root constraint in the domain layer for every caller.
    const QString root = matchingRoot(path);
    if (root.isEmpty()) {
        if (error) *error = QStringLiteral("directory %1 is not under an allowed root").arg(path);
        return false;
    }
    if (!m_readRepo) { if (error) *error = QStringLiteral("database is not open"); return false; }

    // Each path is unique. Restore removed paths and report whether an
    // existing path is already monitored before attempting to insert.
    bool deleted = false;
    const int existing = m_readRepo->folderIdByPath(path, &deleted);
    if (existing >= 0) {
        if (!deleted) {
            if (error) *error = QStringLiteral("directory %1 is already watched").arg(path);
            return false;
        }
        // Restore the removed selection and reapply the requested removable-media
        // settings, including its volume label.
        if (!restoreFolder(existing, out))
            return false;
        m_readRepo->setFolderMedia(existing, removable, volumeLabel);
        m_writeEpoch.fetch_add(1, std::memory_order_release);
        if (out) *out = findById(m_readRepo->listFoldersDetail(), existing);
        refreshWatcher();
        return true;
    }

    const int id = m_readRepo->addFolder(path, root, label, recursive, removable, volumeLabel, nowIso());
    if (id < 0) { if (error) *error = QStringLiteral("insertion failed"); return false; }
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    if (out) *out = findById(m_readRepo->listFoldersDetail(), id);
    refreshWatcher();
    return true;
}

bool PhotoModule::setFolderEnabled(int folderId, bool enabled, QJsonObject* out) {
    if (!m_readRepo || !m_readRepo->getFolder(folderId))
        return false;
    m_readRepo->setFolderEnabled(folderId, enabled);
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    if (out) *out = findById(m_readRepo->listFoldersDetail(), folderId);
    refreshWatcher();
    return true;
}

bool PhotoModule::setFolderMedia(int folderId, bool removable, const QVariant& volumeLabel,
                                 QJsonObject* out) {
    if (!m_readRepo || !m_readRepo->getFolder(folderId))
        return false;
    m_readRepo->setFolderMedia(folderId, removable, volumeLabel);
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    if (out) *out = findById(m_readRepo->listFoldersDetail(), folderId);
    return true;
}

bool PhotoModule::setFolderAnalyticsExcluded(int folderId, bool excluded, QJsonObject* out) {
    if (!m_readRepo || !m_readRepo->getFolder(folderId))
        return false;
    m_readRepo->setFolderAnalyticsExcluded(folderId, excluded);
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    if (out) *out = findById(m_readRepo->listFoldersDetail(), folderId);
    return true;
}

QJsonObject PhotoModule::purge(const QString& scope, const QVariant& value) {
    QJsonObject o;
    o["scope"] = scope;
    if (!m_readRepo) {
        o["error"] = QStringLiteral("database is not open");
        return o;
    }
    // Refuse purge during indexing to prevent concurrent writes.
    {
        QMutexLocker lock(&m_stateMutex);
        if (m_indexing) {
            o["error"] = QStringLiteral("indexing is in progress; retry after the pass");
            return o;
        }
    }
    int deleted = 0;
    if (scope == QLatin1String("folder")) {
        bool ok = false;
        const int id = value.toInt(&ok);
        if (!ok) { o["error"] = QStringLiteral("invalid folder id"); return o; }
        deleted = m_readRepo->purgeFolder(id);
    } else if (scope == QLatin1String("year")) {
        bool ok = false;
        const int year = value.toInt(&ok);
        if (!ok) { o["error"] = QStringLiteral("invalid year"); return o; }
        deleted = m_readRepo->purgeByYear(year);
    } else if (scope == QLatin1String("camera")) {
        const QString cam = value.toString();
        if (cam.isEmpty()) { o["error"] = QStringLiteral("boitier vide"); return o; }
        deleted = m_readRepo->purgeByCamera(cam);
    } else if (scope == QLatin1String("all")) {
        deleted = m_readRepo->purgeAll();
    } else {
        o["error"] = QStringLiteral("unknown scope: %1").arg(scope);
        return o;
    }
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    o["deleted"] = deleted;
    refreshWatcher();
    return o;
}

bool PhotoModule::removeFolder(int folderId) {
    if (!m_readRepo || !m_readRepo->getFolder(folderId))
        return false;
    // Soft-delete the selection and preserve history.
    m_readRepo->softDeleteFolder(folderId, nowIso());
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    refreshWatcher();
    return true;
}

bool PhotoModule::restoreFolder(int folderId, QJsonObject* out) {
    if (!m_readRepo || !m_readRepo->getFolder(folderId))
        return false;
    m_readRepo->restoreFolder(folderId);
    m_writeEpoch.fetch_add(1, std::memory_order_release);
    refreshWatcher();
    if (out) *out = findById(m_readRepo->listFoldersDetail(), folderId);
    // Revive the files immediately instead of waiting for periodic indexing.
    triggerIndex(IndexMode::Incremental, {folderId}, QStringLiteral("restore"));
    return true;
}

void PhotoModule::reconcileRoots() {
    if (!m_readRepo)
        return;
    QStringList roots;
    {
        QMutexLocker lock(&m_stateMutex);
        roots = m_roots;
    }
    const QStringList normalizedRoots = normalizeRoots(roots);
    bool changed = false;
    const QJsonArray folders = m_readRepo->listFoldersDetail();
    for (const QJsonValue& v : folders) {
        const QJsonObject f = v.toObject();
        const int id = f.value(QStringLiteral("id")).toInt();
        const QString path = f.value(QStringLiteral("path")).toString();
        const bool enabled = f.value(QStringLiteral("enabled")).toInt() == 1;
        const bool autoDisabled = f.value(QStringLiteral("auto_disabled")).toInt() == 1;
        const bool covered = isPathWithinNormalizedRoots(normalizePath(path), normalizedRoots);
        if (!covered && enabled) {
            m_readRepo->setFolderAutoDisabled(id, true);
            changed = true;
        } else if (covered && autoDisabled) {
            m_readRepo->setFolderAutoDisabled(id, false);
            changed = true;
        }
    }
    if (changed)
        m_writeEpoch.fetch_add(1, std::memory_order_release);
}

// --- /modules ---------------------------------------------------------------

QJsonObject PhotoModule::statusJson() const {
    QJsonObject o = observableState();
    PhotoRepository* repo = readRepo();
    if (repo && repo->isOpen()) {
        const QJsonObject s = repo->statusCounts();
        o["files_present"]  = s.value(QStringLiteral("files_present"));
        o["files_missing"]  = s.value(QStringLiteral("files_missing"));
        o["folders_active"] = s.value(QStringLiteral("folders_active"));

        // Report done, interrupted, or null. morfMonitor can distinguish an
        // unavailable source from a finished pass without parsing last_run.
        bool found = false;
        const QJsonObject run = repo->latestRun(&found);
        o["last_index_state"] = found ? run.value(QStringLiteral("state"))
                                      : QJsonValue(QJsonValue::Null);
    }
    return o;
}

} // namespace morfphoto
