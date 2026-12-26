/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/ExifExtractor.h"

#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QThread>
#include <QJsonDocument>
#include <limits>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>

#include <future>
#include <utility>
#include <vector>

namespace morfphoto {

namespace {

// Tags requested from ExifTool, one per line (argfile protocol). The `#` suffix
// forces the raw NUMERIC value instead of a formatted value. Multiple aliases are
// requested for lens and date because camera models use different tag names.
const char* const kTags[] = {
    "-DateTimeOriginal", "-CreateDate", "-Make", "-Model",
    "-LensModel", "-LensID", "-Lens",
    "-FocalLength#", "-FocalLengthIn35mmFormat#", "-FNumber#",
    "-ExposureTime#",          // numeric shutter speed in seconds -> shutter_speed_s
    "-ShutterSpeed",           // readable shutter speed `1/250` -> shutter_speed
    // ISO: request the explicit standard EXIF tag. A bare `-ISO#` lets ExifTool choose
    // among duplicate tags; on Ricoh/Pentax it can return the raw maker-note index
    // code (9 for ISO 200) instead of the actual value.
    "-ExifIFD:ISO#", "-ExposureCompensation#", "-Rating#",
    "-GPSLatitude#", "-GPSLongitude#",
};

// Library fields, requested only when the library is enabled. Otherwise raw_exif
// retains exactly its usual contents.
const char* const kLibraryTags[] = {
    "-Subject", "-HierarchicalSubject", "-Label", "-Title", "-Description", "-Creator",
    "-Rights", "-XMP-dc:Publisher", "-XMP-acdsee:Notes", "-ExifIFD:SerialNumber",
    "-ExposureProgram", "-MeteringMode",
    "-ImageWidth#", "-ImageHeight#", "-RawImageWidth#", "-RawImageHeight#",
    "-SensorWidth#", "-SensorHeight#",
    "-ExifIFD:ExifImageWidth#", "-ExifIFD:ExifImageHeight#",
};

// Enforce ISO date format, e.g. `2024-06-15 14:23:01`. SQLite can read it, and the
// generated `taken_year` column can extract the year.
const char* const kDateFormat = "%Y-%m-%d %H:%M:%S";
constexpr int kTimeoutMs = 15000;

// Availability probe (`-ver`): shorter because it does not read a file.
constexpr int kProbeTimeoutMs = 5000;

// Build the shared argument block (JSON, charset, date format, and tags).
QStringList argBlock(bool libraryTags) {
    QStringList args;
    args << QStringLiteral("-fast")
         << QStringLiteral("-json")
         << QStringLiteral("-charset") << QStringLiteral("filename=UTF8")
         << QStringLiteral("-d") << QString::fromLatin1(kDateFormat);
    for (const char* t : kTags)
        args << QString::fromLatin1(t);
    if (libraryTags)
        for (const char* t : kLibraryTags)
            args << QString::fromLatin1(t);
    return args;
}

// First present, non-empty text alias (lens, date, etc.).
QVariant firstStr(const QJsonObject& o, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        const QString s = o.value(QLatin1String(k)).toString().trimmed();
        if (!s.isEmpty())
            return s;
    }
    return {};
}

QVariant strVar(const QJsonObject& o, const char* key) {
    const QString s = o.value(QLatin1String(key)).toString().trimmed();
    return s.isEmpty() ? QVariant() : QVariant(s);
}

// Tolerant numeric value: JSON number or convertible string; otherwise NULL.
QVariant numVar(const QJsonObject& o, const char* key) {
    const QJsonValue v = o.value(QLatin1String(key));
    if (v.isDouble()) return v.toDouble();
    if (v.isString()) {
        bool ok = false;
        const double d = v.toString().toDouble(&ok);
        if (ok) return d;
    }
    return {};
}

QVariant intVar(const QJsonObject& o, const char* key) {
    const QVariant n = numVar(o, key);
    return n.isNull() ? QVariant() : QVariant(qRound(n.toDouble()));
}

} // namespace

int ExifExtractor::markerPos(const QByteArray& buf, const QByteArray& marker) {
    int from = 0;
    while ((from = buf.indexOf(marker, from)) >= 0) {
        const bool lineStart = from == 0 || buf.at(from - 1) == '\n';
        const int end = from + marker.size();
        const bool lineEnd = end < buf.size() && (buf.at(end) == '\n' || buf.at(end) == '\r');
        if (lineStart && lineEnd)
            return from;
        ++from;
    }
    return -1;
}

bool ExifExtractor::probe(const QString& binary, QString* detail) {
    QProcess proc;
    proc.start(binary, {QStringLiteral("-ver")});
    // The binary is missing from PATH or permissions are insufficient, so the process cannot start.
    if (!proc.waitForStarted(kProbeTimeoutMs)) {
        if (detail)
            *detail = QStringLiteral("binary not found or could not be started: %1").arg(binary);
        return false;
    }
    if (!proc.waitForFinished(kProbeTimeoutMs)) {
        proc.kill();
        proc.waitForFinished(kProbeTimeoutMs);
        if (detail)
            *detail = QStringLiteral("no response from “%1 -ver”").arg(binary);
        return false;
    }
    // `-ver` writes only the version number to stdout and exits with status 0.
    const QString ver = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0 || ver.isEmpty()) {
        if (detail)
            *detail = QStringLiteral("“%1 -ver” failed").arg(binary);
        return false;
    }
    if (detail)
        *detail = QStringLiteral("ExifTool %1").arg(ver);
    return true;
}

ExifExtractor::ExifExtractor(QString binary, bool stayOpen)
    : m_binary(std::move(binary)), m_stayOpen(stayOpen) {}

struct ExifExtractor::Lane {
    QThread thread;
    QObject* context = nullptr;   // lives on `thread`; jobs are queued to it
    std::unique_ptr<ExifExtractor> extractor;

    Lane(const QString& binary, bool stayOpen, bool libraryTags) {
        context = new QObject;
        context->moveToThread(&thread);
        thread.start();
        extractor = std::make_unique<ExifExtractor>(binary, stayOpen);
        extractor->setLibraryTags(libraryTags);
        ExifExtractor* e = extractor.get();
        QMetaObject::invokeMethod(context, [e] { e->open(); }, Qt::BlockingQueuedConnection);
    }
    ~Lane() {
        // close the process on the thread that started it, then stop the thread
        QMetaObject::invokeMethod(context, [this] { extractor.reset(); }, Qt::BlockingQueuedConnection);
        thread.quit();
        thread.wait();
        delete context;
    }
};

ExifExtractor::~ExifExtractor() {
    close();
}

void ExifExtractor::setLibraryTags(bool enabled) {
    m_libraryTags = enabled;
    // lanes are idle between batches, and a queued job sees this write
    for (const auto& lane : m_lanes)
        lane->extractor->setLibraryTags(enabled);
}

void ExifExtractor::open() {
    if (!m_stayOpen || m_proc)
        return;
    // `-@ -`: ExifTool reads arguments from stdin up to an `-execute` command.
    m_proc = new QProcess();
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);
    m_proc->start(m_binary, {QStringLiteral("-stay_open"), QStringLiteral("True"),
                             QStringLiteral("-@"), QStringLiteral("-")});
    if (!m_proc->waitForStarted(kTimeoutMs)) {
        delete m_proc;
        m_proc = nullptr;
    }
}

void ExifExtractor::closeProc() {
    if (!m_proc)
        return;
    if (m_proc->state() == QProcess::Running) {
        m_proc->write("-stay_open\nFalse\n");
        m_proc->waitForBytesWritten(kTimeoutMs);
        if (!m_proc->waitForFinished(kTimeoutMs)) {
            m_proc->kill();
            m_proc->waitForFinished(kTimeoutMs);
        }
    }
    delete m_proc;
    m_proc = nullptr;
}

void ExifExtractor::restartProc() {
    closeProc();
    open();
}

void ExifExtractor::close() {
    closeProc();
    m_lanes.clear();
}

ExifData ExifExtractor::extract(const QString& path, QString* error) {
    QString localError;
    QString* err = error ? error : &localError;
    err->clear();
    const bool persistent = m_stayOpen && m_proc;
    const QString file = (persistent && !QDir::isAbsolutePath(path))
        ? QFileInfo(path).absoluteFilePath()
        : path;

    // The argfile protocol is line-based: a newline or carriage return in the filename
    // could inject arbitrary ExifTool arguments (e.g. `-overwrite_original`). Reject it.
    if (file.contains(QLatin1Char('\n')) || file.contains(QLatin1Char('\r'))) {
        *err = QStringLiteral("ExifTool: filename containing a newline was rejected");
        return {};
    }

    const QString json = persistent ? readPersistent(file, err) : readOnce(file, err);
    if (!err->isEmpty())
        return {};
    return mapTags(json, err);
}

QHash<QString, QPair<ExifData, QString>> ExifExtractor::extractBatch(const QStringList& paths,
                                                                   int workers) {
    using Results = QHash<QString, QPair<ExifData, QString>>;
    if (paths.isEmpty())
        return {};
    const qsizetype lanes = qMin<qsizetype>(qMax(1, workers), paths.size());
    auto readLane = [&paths, lanes](ExifExtractor& extractor, qsizetype first) {
        Results results;
        for (qsizetype i = first; i < paths.size(); i += lanes) {
            QString error;
            ExifData data = extractor.extract(paths.at(i), &error);
            results.insert(paths.at(i), {std::move(data), std::move(error)});
        }
        return results;
    };

    // Every lane runs on its own long-lived thread. std::async gave each batch new
    // threads, so a worker's QProcess was used from threads other than the one that
    // created it, which Qt does not allow ("Socket notifiers cannot be enabled or
    // disabled from another thread").
    while (m_lanes.size() < static_cast<size_t>(lanes))
        m_lanes.push_back(std::make_unique<Lane>(m_binary, m_stayOpen, m_libraryTags));

    std::vector<std::future<Results>> inFlight;
    inFlight.reserve(static_cast<size_t>(lanes));
    for (qsizetype lane = 0; lane < lanes; ++lane) {
        Lane* l = m_lanes[static_cast<size_t>(lane)].get();
        auto promise = std::make_shared<std::promise<Results>>();
        inFlight.push_back(promise->get_future());
        QMetaObject::invokeMethod(l->context, [promise, readLane, l, lane] {
            promise->set_value(readLane(*l->extractor, lane));
        }, Qt::QueuedConnection);
    }
    Results results;
    for (auto& f : inFlight)
        results.insert(f.get());
    return results;
}

QString ExifExtractor::readPersistent(const QString& path, QString* error) {
    if (!m_proc || m_proc->state() != QProcess::Running)
        restartProc();
    if (!m_proc || m_proc->state() != QProcess::Running) {
        *error = QStringLiteral("ExifTool: process unavailable for %1").arg(path);
        return {};
    }

    ++m_counter;
    const QByteArray marker = "{ready" + QByteArray::number(m_counter) + "}";

    // Send the argument block, one per line, followed by the numbered execution command.
    QByteArray payload;
    for (const QString& a : argBlock(m_libraryTags))
        payload += a.toUtf8() + "\n";
    // An absolute path cannot be mistaken for an option. In the persistent stream,
    // `--` would also make `-executeN` be treated as a filename.
    payload += path.toUtf8() + "\n";
    payload += "-execute" + QByteArray::number(m_counter) + "\n";
    m_proc->write(payload);
    m_proc->waitForBytesWritten(kTimeoutMs);

    // Read through the {readyN} marker (excluding it from the output). Recognize it
    // only at the START of a line and when followed by a newline. A filename containing
    // `{readyN}` appears in the JSON (SourceFile) mid-line and must not stop the read,
    // or the rest of the stream would become desynchronized.
    QByteArray buf;
    int at = -1;
    while ((at = markerPos(buf, marker)) < 0) {
        if (!m_proc->waitForReadyRead(kTimeoutMs)) {
            *error = QStringLiteral("ExifTool: no response for %1").arg(path);
            restartProc();
            return {};
        }
        buf += m_proc->readAllStandardOutput();
    }
    return QString::fromUtf8(buf.left(at));
}

QString ExifExtractor::readOnce(const QString& path, QString* error) {
    QProcess proc;
    proc.start(m_binary, argBlock(m_libraryTags) << QStringLiteral("--") << path);
    if (!proc.waitForFinished(kTimeoutMs)) {
        *error = QStringLiteral("ExifTool: timed out for %1").arg(path);
        return {};
    }
    const QByteArray out = proc.readAllStandardOutput();
    if (out.trimmed().isEmpty()) {
        *error = QStringLiteral("ExifTool: %1").arg(QString::fromUtf8(proc.readAllStandardError()).trimmed());
        return {};
    }
    return QString::fromUtf8(out);
}

ExifData ExifExtractor::mapTags(const QString& json, QString* error) {
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isArray() || doc.array().isEmpty()) {
        *error = QStringLiteral("ExifTool: sortie illisible");
        return {};
    }
    const QJsonObject o = doc.array().first().toObject();
    if (o.contains(QStringLiteral("Error"))) {
        *error = QStringLiteral("ExifTool: %1").arg(o.value(QStringLiteral("Error")).toString());
        return {};
    }

    ExifData d;
    d.ok                   = true;
    d.takenAt              = firstStr(o, {"DateTimeOriginal", "CreateDate"});
    d.make                 = strVar(o, "Make");
    d.cameraModel          = strVar(o, "Model");
    d.lens                 = firstStr(o, {"LensModel", "LensID", "Lens"});
    d.focalLength          = numVar(o, "FocalLength");
    d.focalLength35mm      = numVar(o, "FocalLengthIn35mmFormat");
    d.aperture             = numVar(o, "FNumber");
    d.shutterSpeed         = strVar(o, "ShutterSpeed");
    d.shutterSpeedS        = numVar(o, "ExposureTime");
    d.iso                  = intVar(o, "ISO");
    d.exposureCompensation = numVar(o, "ExposureCompensation");
    d.rating               = intVar(o, "Rating");
    d.latitude             = numVar(o, "GPSLatitude");
    d.longitude            = numVar(o, "GPSLongitude");
    d.exposureProgram      = strVar(o, "ExposureProgram");
    d.meteringMode         = strVar(o, "MeteringMode");

    // raw_exif: returned tags except SourceFile, for future extensions.
    QJsonObject raw = o;
    raw.remove(QStringLiteral("SourceFile"));
    d.raw = raw;
    return d;
}

QSize ExifExtractor::originalSize(const QJsonObject& tags, bool raw) {
    const auto dimension = [&tags](const char* key) {
        const double value = numVar(tags, key).toDouble();
        if (value >= 1 && value <= std::numeric_limits<int>::max()
            && value == static_cast<int>(value))
            return static_cast<int>(value);
        return 0;
    };
    const auto size = [&dimension](const char* width, const char* height) {
        return QSize(dimension(width), dimension(height));
    };
    if (!raw)
        return size("ImageWidth", "ImageHeight");

    // A RAW file can report the embedded JPEG preview dimensions in its generic tags.
    const QSize exif = size("ExifImageWidth", "ExifImageHeight");
    return exif.isEmpty() ? size("RawImageWidth", "RawImageHeight") : exif;
}

QSize ExifExtractor::sensorSize(const QJsonObject& tags, bool raw) {
    const auto dimension = [&tags](const char* key) {
        const double value = numVar(tags, key).toDouble();
        if (value >= 1 && value <= std::numeric_limits<int>::max()
            && value == static_cast<int>(value))
            return static_cast<int>(value);
        return 0;
    };
    const auto size = [&dimension](const char* width, const char* height) {
        return QSize(dimension(width), dimension(height));
    };
    if (!raw)
        return size("ImageWidth", "ImageHeight");

    const QSize rawSize = size("RawImageWidth", "RawImageHeight");
    if (!rawSize.isEmpty())
        return rawSize;
    const QSize sensor = size("SensorWidth", "SensorHeight");
    if (!sensor.isEmpty())
        return sensor;
    return size("ExifImageWidth", "ExifImageHeight");
}

} // namespace morfphoto
