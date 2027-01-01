/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/EditedThumbnails.h"

#include <QBuffer>
#include <QColorSpace>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStorageInfo>
#include <QUuid>

#include <algorithm>
#include <optional>
#include <vector>

namespace morfphoto {

namespace {
constexpr qint64 kMaxSidecarBytes = 64LL * 1024 * 1024;
constexpr qint64 kMaxDataBytes = 1024LL * 1024 * 1024;
constexpr qint64 kMaxRecordBytes = 4096;
// SMB servers and older filesystems round a modification time.
constexpr qint64 kMtimeSlackSeconds = 2;
constexpr qint64 kTouchAfterMs = 24LL * 3600 * 1000;
constexpr auto kSuffix = ".edited";

struct Stat {
    qint64 size = -1;    // -1: no such file
    qint64 mtimeMs = -1;
    bool operator==(const Stat& o) const { return size == o.size && mtimeMs == o.mtimeMs; }
};

Stat statOf(const QString& path) {
    const QFileInfo info(path);
    if (!info.isFile())
        return {};
    return {info.size(), info.lastModified().toMSecsSinceEpoch()};
}

// Hex SHA-256, "-" for a file that is not there, empty for one that cannot be read.
QByteArray hashOf(const QString& path, qint64 limit) {
    QFile file(path);
    if (!file.exists())
        return QByteArrayLiteral("-");
    if (!file.open(QIODevice::ReadOnly) || file.size() > limit)
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return hash.addData(&file) ? hash.result().toHex() : QByteArray();
}

QString dataPath(const QString& sidecar) {
    return sidecar.chopped(4) + QStringLiteral(".dtdata");   // as photo.ext.xmp names it
}

struct Record {
    QString path;
    int version = 0;
    Stat photo, sidecar, data;
    QByteArray sidecarHash, dataHash;
    int renderer = 0;
    int edge = 0;

    QByteArray etag() const {
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(path.toUtf8());
        for (const QByteArray& part : {QByteArray::number(version), sidecarHash, dataHash,
                                       QByteArray::number(photo.size), QByteArray::number(photo.mtimeMs),
                                       QByteArray::number(renderer)})
            hash.addData(QByteArray(part).prepend('\0'));
        return '"' + hash.result().toHex() + '"';
    }
};

QJsonObject toJson(const Stat& s) {
    return {{"size", s.size}, {"mtime", s.mtimeMs}};
}

Stat statFrom(const QJsonValue& v) {
    const QJsonObject o = v.toObject();
    return {o.value("size").toInteger(-1), o.value("mtime").toInteger(-1)};
}

QByteArray toLine(const Record& r) {
    return QJsonDocument(QJsonObject{
        {"path", r.path}, {"version", r.version}, {"photo", toJson(r.photo)}, {"sidecar", toJson(r.sidecar)},
        {"data", toJson(r.data)}, {"sidecar_hash", QString::fromLatin1(r.sidecarHash)},
        {"data_hash", QString::fromLatin1(r.dataHash)}, {"renderer", r.renderer}, {"edge", r.edge},
    }).toJson(QJsonDocument::Compact) + '\n';
}

std::optional<Record> readRecord(QFile& file) {
    const QByteArray line = file.readLine(kMaxRecordBytes * 4);
    const QJsonDocument doc = QJsonDocument::fromJson(line);
    if (!line.endsWith('\n') || !doc.isObject())
        return std::nullopt;
    const QJsonObject o = doc.object();
    Record r;
    r.path = o.value("path").toString();
    r.version = o.value("version").toInt();
    r.photo = statFrom(o.value("photo"));
    r.sidecar = statFrom(o.value("sidecar"));
    r.data = statFrom(o.value("data"));
    r.sidecarHash = o.value("sidecar_hash").toString().toLatin1();
    r.dataHash = o.value("data_hash").toString().toLatin1();
    r.renderer = o.value("renderer").toInt();
    r.edge = o.value("edge").toInt();
    return r;
}

enum class Freshness { Current, Touched, Stale, Unknown };

// Whether the files are still those of the record. A file only rewritten or touched
// with the same content is Touched: the record then takes its new times.
Freshness check(Record& r) {
    const QString sidecar = EditedThumbnails::sidecarPath(r.path, r.version);
    const Stat photo = statOf(r.path), side = statOf(sidecar), data = statOf(dataPath(sidecar));
    if (photo.size < 0)
        return Freshness::Unknown;
    if (!(photo == r.photo) || side.size < 0)
        return Freshness::Stale;
    if (side == r.sidecar && data == r.data)
        return Freshness::Current;
    if (!(side == r.sidecar)) {
        const QByteArray hash = hashOf(sidecar, kMaxSidecarBytes);
        if (hash.isEmpty())
            return Freshness::Unknown;
        if (hash != r.sidecarHash)
            return Freshness::Stale;
    }
    if (!(data == r.data)) {
        const QByteArray hash = hashOf(dataPath(sidecar), kMaxDataBytes);
        if (hash.isEmpty())
            return Freshness::Unknown;
        if (hash != r.dataHash)
            return Freshness::Stale;
    }
    r.sidecar = side;
    r.data = data;
    return Freshness::Touched;
}

QByteArray encode(const QImage& image) {
    QByteArray jpeg;
    QBuffer output(&jpeg);
    output.open(QIODevice::WriteOnly);
    QImageWriter writer(&output, "jpeg");
    writer.setQuality(90);
    return writer.write(image) ? jpeg : QByteArray();
}

QImage decode(QByteArray jpeg, int maxEdge) {
    QBuffer input(&jpeg);
    input.open(QIODevice::ReadOnly);
    QImageReader reader(&input, "jpeg");
    const QSize size = reader.size();
    if (size.isEmpty() || qMax(size.width(), size.height()) > maxEdge)
        return {};
    // Only the pixels are kept: not the profile, comments or anything after them.
    QImage image = reader.read().convertToFormat(QImage::Format_RGB888);
    image.setColorSpace(QColorSpace());
    for (const QString& key : image.textKeys())
        image.setText(key, QString());
    return image;
}

QString keyOf(const QString& file) { return QFileInfo(file).completeBaseName(); }

bool writeEntry(const QString& target, const Record& record, const QByteArray& jpeg) {
    QSaveFile output(target);
    const QByteArray line = toLine(record);
    return output.open(QIODevice::WriteOnly) && output.write(line) == line.size()
        && output.write(jpeg) == jpeg.size() && output.commit();
}
} // namespace

EditedThumbnails::EditedThumbnails(QString directory, qint64 maxBytes, qint64 minFreeBytes)
    : m_directory(std::move(directory)), m_maxBytes(maxBytes), m_minFreeBytes(minFreeBytes),
      m_feed(QUuid::createUuid().toByteArray(QUuid::Id128)) {}

QString EditedThumbnails::sidecarPath(const QString& path, int version) {
    if (version <= 0)
        return path + QStringLiteral(".xmp");
    // darktable's name for a virtual copy: photo_01.ext.xmp
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    const int dot = path.lastIndexOf(QLatin1Char('.'));
    const QString number = QStringLiteral("_%1").arg(version, 2, 10, QLatin1Char('0'));
    const QString named = dot > slash ? path.left(dot) + number + path.mid(dot) : path + number;
    return named + QStringLiteral(".xmp");
}

QString EditedThumbnails::fileFor(const QString& path, int version) const {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(path.toUtf8());
    hash.addData(QByteArray::number(version).prepend('\0'));
    const QString key = QString::fromLatin1(hash.result().toHex());
    return m_directory + QLatin1Char('/') + key.left(2) + QLatin1Char('/') + key + QLatin1String(kSuffix);
}

EditedThumbnails::Result EditedThumbnails::put(const Upload& u) {
    const QString sidecar = sidecarPath(u.path, u.version);
    // Stamped before hashing: a save in between leaves a stamp the next read doubts.
    Record record;
    record.path = u.path;
    record.version = u.version;
    record.photo = statOf(u.path);
    record.sidecar = statOf(sidecar);
    record.data = statOf(dataPath(sidecar));
    record.sidecarHash = u.sidecarHash;
    record.dataHash = u.dataHash;
    record.renderer = u.renderer;
    if (record.photo.size < 0 || record.photo.size != u.size
        || qAbs(record.photo.mtimeMs / 1000 - u.mtime) > kMtimeSlackSeconds
        || record.sidecar.size < 0
        || hashOf(sidecar, kMaxSidecarBytes) != u.sidecarHash
        || hashOf(dataPath(sidecar), kMaxDataBytes) != u.dataHash)
        return {409, {}, {}};

    const QImage image = decode(u.jpeg, kMaxEdge);
    if (image.isNull())
        return {415, {}, {}};
    record.edge = qMax(image.width(), image.height());
    const QByteArray jpeg = encode(image);
    if (jpeg.isEmpty())
        return {415, {}, {}};

    const QString target = fileFor(u.path, u.version);
    std::lock_guard<std::mutex> lock(m_mutex);
    qint64 replaced = 0;
    {
        QFile old(target);
        if (old.open(QIODevice::ReadOnly)) {
            replaced = old.size();
            const auto kept = readRecord(old);
            // The same edit, by a newer renderer or larger: nothing to gain. One as large
            // is replaced, as the later rendering is the surer one.
            if (kept && kept->sidecarHash == record.sidecarHash && kept->dataHash == record.dataHash
                && kept->photo == record.photo
                && (kept->renderer > record.renderer
                    || (kept->renderer == record.renderer && kept->edge > record.edge)))
                return {200, kept->etag(), {}};
        }
    }
    if (!QDir().mkpath(QFileInfo(target).absolutePath()))
        return {507, {}, {}};
    const QStorageInfo disk(m_directory);
    if (!disk.isValid() || disk.bytesAvailable() < m_minFreeBytes || jpeg.size() > m_maxBytes)
        return {507, {}, {}};
    if (!writeEntry(target, record, jpeg))
        return {507, {}, {}};
    listed(keyOf(target), {0, record.path, record.version, record.etag(), record.renderer});
    if (m_bytes >= 0)
        m_bytes += QFileInfo(target).size() - replaced;
    if (m_bytes < 0 || m_bytes > m_maxBytes)
        evict(target);
    return {200, record.etag(), {}};
}

EditedThumbnails::Result EditedThumbnails::get(const QString& path, int version, int edge, int minRenderer) {
    const QString target = fileFor(path, version);
    QFile file(target);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    auto record = readRecord(file);
    QByteArray jpeg = file.read(4 * kMaxUploadBytes);
    const auto touched = file.fileTime(QFileDevice::FileModificationTime);
    file.close();
    if (record && (record->path != path || record->version != version))
        return {};
    const QByteArray was = record ? toLine(*record) : QByteArray();
    const Freshness fresh = record && jpeg.startsWith("\xff\xd8") ? check(*record) : Freshness::Stale;
    if (fresh == Freshness::Unknown)
        return {};
    const bool rewrite = fresh == Freshness::Touched
        || (fresh == Freshness::Current && touched.msecsTo(QDateTime::currentDateTime()) > kTouchAfterMs);
    if (fresh == Freshness::Stale || rewrite) {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Not one uploaded meanwhile.
        QFile now(target);
        const bool same = now.open(QIODevice::ReadOnly)
            && (was.isEmpty() || now.readLine(kMaxRecordBytes * 4) == was);
        const qint64 size = now.size();
        now.close();
        if (same && fresh == Freshness::Stale) {
            if (QFile::remove(target)) {
                unlisted(keyOf(target));
                if (m_bytes >= 0)
                    m_bytes -= size;
            }
        } else if (same && writeEntry(target, *record, jpeg) && m_bytes >= 0) {
            // Rewritten for its date too, which is how long ago it was of use.
            m_bytes += QFileInfo(target).size() - size;
        }
    }
    if (fresh == Freshness::Stale || record->renderer < minRenderer)
        return {};
    if (edge > 0 && record->edge > edge * 2) {
        const QImage image = decode(jpeg, kMaxEdge);
        const QByteArray scaled = image.isNull() ? QByteArray()
            : encode(image.scaled(edge, edge, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        if (!scaled.isEmpty())
            jpeg = scaled;
    }
    return {200, record->etag(), jpeg};
}

void EditedThumbnails::listed(const QString& key, Change change) {
    const auto old = m_seqOf.constFind(key);
    if (old != m_seqOf.constEnd()) {
        if (m_changes[*old].etag == change.etag)
            return;
        m_changes.erase(*old);
    }
    change.seq = ++m_seq;
    m_seqOf.insert(key, change.seq);
    m_changes.emplace(change.seq, std::move(change));
}

void EditedThumbnails::unlisted(const QString& key) {
    if (const qint64 seq = m_seqOf.take(key))
        m_changes.erase(seq);
}

// Lists what an earlier run kept. The files are read without m_mutex: uploads go on, and
// are listed by then.
void EditedThumbnails::scan() {
    std::lock_guard<std::mutex> scanning(m_scanMutex);
    if (m_scanned)
        return;
    std::vector<std::pair<QString, Change>> found;
    qint64 bytes = 0;
    QDirIterator it(m_directory, {QLatin1Char('*') + QLatin1String(kSuffix)}, QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QFile file(it.next());
        bytes += file.size();
        if (!file.open(QIODevice::ReadOnly))
            continue;
        if (const auto record = readRecord(file))
            found.push_back({keyOf(file.fileName()), {0, record->path, record->version, record->etag(), record->renderer}});
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [key, change] : found) {
        if (!m_seqOf.contains(key))
            listed(key, std::move(change));
    }
    if (m_bytes < 0)
        m_bytes = bytes;
    m_scanned = true;
}

EditedThumbnails::Changes EditedThumbnails::changes(const QByteArray& feed, qint64 since, int limit) {
    scan();
    std::lock_guard<std::mutex> lock(m_mutex);
    Changes out;
    out.feed = m_feed;
    out.next = feed == m_feed ? since : 0;
    out.room = m_bytes < m_maxBytes / 10 * 9;
    auto it = m_changes.upper_bound(out.next);
    for (; it != m_changes.end() && out.items.size() < limit; ++it) {
        out.items.append(it->second);
        out.next = it->first;
    }
    out.more = it != m_changes.end();
    return out;
}

// Counts the files, and past the budget removes those longest unused, down to 90%.
void EditedThumbnails::evict(const QString& keep) {
    struct Entry { QString path; qint64 size; qint64 used; };
    std::vector<Entry> entries;
    m_bytes = 0;
    QDirIterator it(m_directory, {QLatin1Char('*') + QLatin1String(kSuffix)}, QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        entries.push_back({info.filePath(), info.size(), info.lastModified().toMSecsSinceEpoch()});
        m_bytes += info.size();
    }
    if (m_bytes <= m_maxBytes)
        return;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.used < b.used; });
    for (const Entry& entry : entries) {
        if (m_bytes <= m_maxBytes / 10 * 9)
            break;
        if (entry.path != keep && QFile::remove(entry.path)) {
            unlisted(keyOf(entry.path));
            m_bytes -= entry.size;
        }
    }
}

} // namespace morfphoto
