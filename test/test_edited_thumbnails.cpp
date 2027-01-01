/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Thumbnails of edited photos: what makes one out of date, who may upload, and the routes.

#include "morfphoto/EditedThumbnails.h"
#include "morfphoto/HttpServer.h"
#include "morfphoto/ModuleRegistry.h"
#include "morfphoto/PhotoModule.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QJsonDocument>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QUrl>
#include <QtConcurrent>

#include <cstdio>

using namespace morfphoto;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

static void write(const QString& path, const QByteArray& bytes) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size())
        check(false, "write fixture");
}
static void setTime(const QString& path, qint64 secs) {
    QFile f(path);
    check(f.open(QIODevice::ReadWrite) && f.setFileTime(QDateTime::fromSecsSinceEpoch(secs), QFileDevice::FileModificationTime),
          "set fixture time");
}
static QByteArray sha(const QByteArray& b) { return QCryptographicHash::hash(b, QCryptographicHash::Sha256).toHex(); }
static QByteArray jpeg(int w, int h, Qt::GlobalColor color = Qt::red) {
    QImage image(w, h, QImage::Format_RGB32);
    image.fill(color);
    image.setText(QStringLiteral("Comment"), QStringLiteral("private-note"));
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPEG", 90);
    return out;
}
static int edgeOf(const QByteArray& bytes) {
    const QImage image = QImage::fromData(bytes, "JPEG");
    return qMax(image.width(), image.height());
}
static int entries(const QString& dir) {
    int n = 0;
    for (QDirIterator it(dir, {QStringLiteral("*.edited")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext(); it.next())
        ++n;
    return n;
}

static EditedThumbnails::Upload upload(const QString& photo, int version, const QByteArray& sidecar, const QByteArray& picture) {
    EditedThumbnails::Upload u;
    u.path = photo;
    u.version = version;
    u.sidecarHash = sha(sidecar);
    u.dataHash = "-";
    u.size = QFileInfo(photo).size();
    u.mtime = QFileInfo(photo).lastModified().toSecsSinceEpoch();
    u.renderer = 1;
    u.jpeg = picture;
    return u;
}

static void store(const QString& base) {
    const QString photo = base + QStringLiteral("/a.ARW"), xmp = photo + QStringLiteral(".xmp");
    write(photo, "raw");
    write(xmp, "edit 1");
    EditedThumbnails t(base + QStringLiteral("/cache"), 64LL * 1024 * 1024, 0);

    check(EditedThumbnails::sidecarPath(QStringLiteral("/p/a.b.ARW"), 3) == QLatin1String("/p/a.b_03.ARW.xmp")
          && EditedThumbnails::sidecarPath(QStringLiteral("/p.q/a"), 12) == QLatin1String("/p.q/a_12.xmp"),
          "virtual copies use darktable's sidecar name");
    check(t.get(photo, 0, 400, 0).code == 404, "nothing before an upload");
    check(t.put(upload(photo, 0, "edit 0", jpeg(360, 240))).code == 409, "a thumbnail of another edit is refused");
    check(t.put(upload(photo, 0, "edit 1", "not a jpeg")).code == 415, "only a JPEG is taken");
    check(t.put(upload(photo, 0, "edit 1", jpeg(3000, 20))).code == 415, "an oversized picture is refused");
    const auto kept = t.put(upload(photo, 0, "edit 1", jpeg(360, 240)));
    check(kept.code == 200 && !kept.etag.isEmpty(), "the current edit's is kept");
    auto got = t.get(photo, 0, 400, 1);
    check(got.code == 200 && got.etag == kept.etag && edgeOf(got.jpeg) == 360, "and returned, never scaled up");
    check(!got.jpeg.contains("private-note"), "without the metadata it came with");
    check(t.get(photo, 1, 400, 1).code == 404, "a virtual copy does not get the original's");
    check(t.get(photo, 0, 400, 2).code == 404 && t.get(photo, 0, 400, 1).code == 200, "a newer renderer asks for its own");

    check(t.put(upload(photo, 0, "edit 1", jpeg(200, 100))).code == 200 && edgeOf(t.get(photo, 0, 400, 1).jpeg) == 360,
          "a smaller one of the same edit does not replace it");
    check(t.put(upload(photo, 0, "edit 1", jpeg(1440, 900))).etag == kept.etag, "a larger one is the same revision");
    check(edgeOf(t.get(photo, 0, 2400, 1).jpeg) == 1440 && edgeOf(t.get(photo, 0, 240, 1).jpeg) == 240, "and is scaled down when asked small");
    auto older = upload(photo, 0, "edit 1", jpeg(2000, 1000));
    older.renderer = 0;
    check(t.put(older).code == 200 && edgeOf(t.get(photo, 0, 2400, 1).jpeg) == 1440, "an older Immage does not replace a newer one's");

    setTime(xmp, 1700000000);
    got = t.get(photo, 0, 400, 1);
    check(got.code == 200 && got.etag == kept.etag, "a sidecar only touched leaves it current");
    write(xmp, "edit 2");   // the same size as before
    setTime(xmp, 1700000000);
    check(t.get(photo, 0, 400, 1).code == 200, "(same size and time cannot be told apart without reading)");
    setTime(xmp, 1700000001);
    check(t.get(photo, 0, 400, 1).code == 404 && entries(base + "/cache") == 0, "a changed edit makes it stale, and it goes");
    check(t.put(upload(photo, 0, "edit 1", jpeg(360, 240))).code == 409, "a late upload of the old edit is refused");
    const auto second = t.put(upload(photo, 0, "edit 2", jpeg(360, 240)));
    check(second.code == 200 && second.etag != kept.etag, "the new edit's is another revision");

    write(photo + QStringLiteral(".dtdata"), "mask");
    check(t.get(photo, 0, 400, 1).code == 404, "a new data file makes it stale");
    auto masked = upload(photo, 0, "edit 2", jpeg(360, 240));
    check(t.put(masked).code == 409, "its hash must match too");
    masked.dataHash = sha("mask");
    check(t.put(masked).code == 200 && t.get(photo, 0, 400, 1).code == 200, "and then does");
    QFile::remove(photo + QStringLiteral(".dtdata"));
    check(t.get(photo, 0, 400, 1).code == 404, "a data file removed makes it stale");

    check(t.put(upload(photo, 0, "edit 2", jpeg(360, 240))).code == 200, "kept again");
    write(photo, "another raw");
    check(t.get(photo, 0, 400, 1).code == 404, "a replaced original makes it stale");
    check(t.put(upload(photo, 0, "edit 2", jpeg(360, 240))).code == 200, "kept again");
    QFile::remove(xmp);
    check(t.get(photo, 0, 400, 1).code == 404, "a removed sidecar makes it stale");

    write(EditedThumbnails::sidecarPath(photo, 1), "copy");
    check(t.put(upload(photo, 1, "copy", jpeg(360, 240))).code == 200 && t.get(photo, 1, 400, 1).code == 200
          && t.get(photo, 0, 400, 1).code == 404, "a virtual copy has its own");

    for (QDirIterator it(base + QStringLiteral("/cache"), {QStringLiteral("*.edited")}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
        write(it.next(), "broken");
    check(t.get(photo, 1, 400, 1).code == 404 && entries(base + "/cache") == 0, "a damaged entry is dropped");

    // budget: about four of these fit
    const qint64 one = jpeg(1000, 800).size();
    EditedThumbnails small(base + QStringLiteral("/small"), one * 5, 0);
    for (int i = 1; i <= 12; ++i) {
        write(EditedThumbnails::sidecarPath(photo, i), "s");
        check(small.put(upload(photo, i, "s", jpeg(1000, 800))).code == 200, "kept within the budget");
    }
    const int left = entries(base + QStringLiteral("/small"));
    check(left >= 1 && left <= 5 && small.get(photo, 12, 1000, 1).code == 200, "the oldest go, the newest stays");
    EditedThumbnails full(base + QStringLiteral("/full"), one * 5, std::numeric_limits<qint64>::max());
    check(full.put(upload(photo, 1, "s", jpeg(360, 240))).code == 507, "nothing is written to a full disk");

    // two computers at once, and readers
    QList<QFuture<int>> jobs;
    for (int i = 0; i < 24; ++i)
        jobs << QtConcurrent::run([&t, photo, i] {
            return i % 3 ? (t.put(upload(photo, 2, "s", jpeg(300 + i, 200))).code == 200 ? 0 : 1)
                         : [&] { const auto r = t.get(photo, 2, 2400, 1); return r.code == 404 || edgeOf(r.jpeg) >= 300 ? 0 : 1; }();
        });
    int bad = 0;
    for (auto& job : jobs)
        bad += job.result();
    check(bad == 0 && edgeOf(t.get(photo, 2, 2400, 1).jpeg) == 323, "simultaneous uploads leave the largest, whole");
}

struct Response { int code = 0; QByteArray headers, body; };

static void feed(const QString& base) {
    const QString root = base + QStringLiteral("/feed"), cache = base + QStringLiteral("/feed-cache");
    QDir().mkpath(root);
    QDir().mkpath(cache);
    const auto photo = [&](int n) { return root + QStringLiteral("/p%1.ARW").arg(n); };
    const auto keep = [&](EditedThumbnails& s, int n, const QByteArray& edit) {
        if (!QFile::exists(photo(n)))   // its time is part of the revision
            write(photo(n), "raw");
        write(photo(n) + QStringLiteral(".xmp"), edit);
        return s.put(upload(photo(n), 0, edit, jpeg(360, 240))).code == 200;
    };
    QByteArray name;
    {
        EditedThumbnails s(cache, 64 * 1024 * 1024, 0);
        check(s.changes({}, 0, 10).items.isEmpty(), "feed: empty at first");
        check(keep(s, 1, "a") && keep(s, 2, "a") && keep(s, 3, "a"), "feed: three kept");
        const auto first = s.changes({}, 0, 2);
        check(first.items.size() == 2 && first.more && first.room, "feed: a page, and more to come");
        const auto rest = s.changes(first.feed, first.next, 2);
        check(rest.items.size() == 1 && !rest.more && rest.items[0].path == photo(3), "feed: then the rest");
        check(s.changes(first.feed, rest.next, 2).items.isEmpty(), "feed: then nothing");
        check(rest.items[0].etag == s.get(photo(3), 0, 240, 0).etag, "feed: with the ETag a GET gives");
        keep(s, 1, "b");
        const auto again = s.changes(first.feed, rest.next, 9);
        check(again.items.size() == 1 && again.items[0].path == photo(1), "feed: a new edit comes again, once");
        keep(s, 1, "b");
        check(s.changes(first.feed, again.next, 9).items.isEmpty(), "feed: the same edit does not");
        write(photo(2) + QStringLiteral(".xmp"), "changed");
        s.get(photo(2), 0, 240, 0);
        check(s.changes({}, 0, 9).items.size() == 2, "feed: one dropped is left out");
        check(s.changes("another", again.next, 9).items.size() == 2, "feed: another run's place starts over");
        name = first.feed;
    }
    EditedThumbnails s(cache, 64 * 1024 * 1024, 0);
    keep(s, 4, "a");
    const auto all = s.changes(name, 99, 9);
    check(all.items.size() == 3 && all.feed != name, "feed: after a restart what was kept is listed");
    qint64 bytes = 0;
    QDirIterator it(cache, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) { it.next(); bytes += it.fileInfo().size(); }
    check(!EditedThumbnails(cache, bytes, 0).changes({}, 0, 1).room, "feed: a full store has no room");
}

static Response request(quint16 port, const QByteArray& head, const QByteArray& body = {}) {
    QTcpSocket s;
    s.connectToHost(QHostAddress::LocalHost, port);
    QByteArray raw;
    bool sent = false;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 8000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (!sent && s.state() == QAbstractSocket::ConnectedState) {
            s.write(head + "\r\nHost: 127.0.0.1\r\n\r\n" + body);
            sent = true;
        }
        raw += s.readAll();
        const int end = raw.indexOf("\r\n\r\n");
        if (end < 0)
            continue;
        const int at = raw.toLower().indexOf("content-length:");
        const int length = raw.mid(at + 15, raw.indexOf('\r', at) - at - 15).trimmed().toInt();
        if (raw.size() >= end + 4 + length)
            return {raw.mid(9, 3).toInt(), raw.left(end), raw.mid(end + 4)};
    }
    return {};
}

static quint16 freePort() {
    QTcpServer probe;
    return probe.listen(QHostAddress::LocalHost, 0) ? probe.serverPort() : 0;
}

static void http(const QString& base) {
    const QString root = base + QStringLiteral("/photos"), outside = base + QStringLiteral("/outside");
    QDir().mkpath(root);
    QDir().mkpath(outside);
    QDir().mkpath(base + QStringLiteral("/http-cache"));
    const QString photo = root + QStringLiteral("/b & c.ARW");
    write(photo, "raw");
    write(photo + QStringLiteral(".xmp"), "edit");
    write(outside + QStringLiteral("/x.ARW"), "raw");
    write(outside + QStringLiteral("/x.ARW.xmp"), "edit");
    QFile::link(outside + QStringLiteral("/x.ARW"), root + QStringLiteral("/link.ARW"));
    write(root + QStringLiteral("/link.ARW.xmp"), "edit");
    write(root + QStringLiteral("/notes.txt"), "raw");
    write(root + QStringLiteral("/notes.txt.xmp"), "edit");
    qputenv("MORFPHOTO_THUMBNAIL_CACHE_DIR", (base + QStringLiteral("/http-cache")).toUtf8());

    ModuleRegistry registry;
    auto* photos = new PhotoModule(QStringLiteral("photo"), QJsonObject{
        {"db_path", base + QStringLiteral("/photos.db")}, {"roots", QJsonArray{root}}, {"xmp", QJsonObject{{"enabled", true}}},
        {"watch", QJsonObject{{"scan_on_startup", false}, {"interval_ms", 0}, {"realtime", false}}}});
    registry.add(photos);
    registry.startAll();

    const auto target = [](const QString& path, const QByteArray& more) {
        return QByteArray("/api/v1/thumbnail/edited?path=") + QUrl::toPercentEncoding(path) + more;
    };
    const auto facts = [](const QString& path) {
        return "&version=0&sidecar=" + sha("edit") + "&data=-&size=" + QByteArray::number(QFileInfo(path).size())
            + "&mtime=" + QByteArray::number(QFileInfo(path).lastModified().toSecsSinceEpoch()) + "&renderer=1";
    };
    const QByteArray picture = jpeg(360, 240), auth = "\r\nAuthorization: Bearer k3y";
    const auto length = [](const QByteArray& b) { return "\r\nContent-Length: " + QByteArray::number(b.size()); };

    ServiceConfig config;
    config.bindAddress = QStringLiteral("127.0.0.1");
    {
        config.httpPort = freePort();
        HttpServer open(config, &registry);
        check(open.start(), "server without a key starts");
        check(request(open.port(), "PUT " + target(photo, facts(photo)) + " HTTP/1.1" + length(picture), picture).code == 403,
              "without an API key no upload is taken");
        check(request(open.port(), "GET /api/v1/index/status HTTP/1.1").body.contains("\"edited\":0"), "nor announced");
        open.stop();
    }
    config.apiKey = QStringLiteral("k3y");
    config.httpPort = freePort();
    HttpServer server(config, &registry);
    check(server.start(), "server with a key starts");
    const quint16 port = server.port();
    const auto put = [&](const QString& path, const QByteArray& extra, const QByteArray& body) {
        return request(port, "PUT " + target(path, facts(path)) + " HTTP/1.1" + extra + length(body), body);
    };
    check(request(port, "GET /api/v1/index/status HTTP/1.1" + auth).body.contains("\"edited\":2"), "with one, uploads are announced");
    check(put(photo, {}, picture).code == 401, "no key: refused");
    check(put(photo, "\r\nAuthorization: Bearer wrong", picture).code == 401, "a wrong key: refused");
    check(request(port, "PUT " + target(photo, facts(photo)) + " HTTP/1.1\r\nContent-Length: 900000").code == 401,
          "refused from the headers, before the body");
    check(put(photo, auth + "\r\nOrigin: http://elsewhere.example", picture).code == 403, "a web page of another site: refused");
    check(put(photo, auth, QByteArray(2 * 1024 * 1024, 'x')).code == 413, "over 1 MiB: refused");
    check(request(port, "PUT " + target(photo, facts(photo)) + " HTTP/1.1" + auth).code == 411, "no length: refused");
    check(request(port, "PUT " + target(photo, "&size=1") + " HTTP/1.1" + auth + length(picture), picture).code == 400, "missing facts: refused");
    check(put(outside + QStringLiteral("/x.ARW"), auth, picture).code == 404, "a photo outside the library: refused");
    check(put(root + QStringLiteral("/../outside/x.ARW"), auth, picture).code == 404, "also through ..");
    check(put(root + QStringLiteral("/link.ARW"), auth, picture).code == 404, "also through a link");
    check(put(root + QStringLiteral("/notes.txt"), auth, picture).code == 404, "a file that is no photo: refused");

    QImage noise(1400, 900, QImage::Format_RGB32);
    for (int y = 0; y < noise.height(); ++y)
        for (int x = 0; x < noise.width(); ++x)
            noise.setPixel(x, y, qRgb((x * 37 + y * 91) % 256, (x * y) % 256, (x * 13) % 256));
    QByteArray large;
    QBuffer buffer(&large);
    buffer.open(QIODevice::WriteOnly);
    noise.save(&buffer, "JPEG", 60);
    check(large.size() > 100000 && large.size() < EditedThumbnails::kMaxUploadBytes, "(fixture larger than an ordinary request)");
    check(put(photo, auth, large).code == 200, "a photo's thumbnail is taken");

    const QByteArray ask = "GET " + target(photo, "&version=0&edge=1600&renderer=1") + " HTTP/1.1";
    check(request(port, ask).code == 401, "reading needs the key too");
    const Response got = request(port, ask + auth);
    check(got.code == 200 && edgeOf(got.body) == 1400 && got.headers.contains("no-cache"), "and it comes back");
    const int at = got.headers.indexOf("ETag: ");
    const QByteArray etag = got.headers.mid(at + 6, got.headers.indexOf('\r', at) - at - 6);
    check(request(port, ask + auth + "\r\nIf-None-Match: " + etag).code == 304, "unchanged: 304");
    check(request(port, ask + auth + "\r\nIf-None-Match: *").code == 304, "any there is: 304");
    const QByteArray changes = "GET /api/v1/thumbnail/edited/changes";
    check(request(port, changes + " HTTP/1.1").code == 401, "the list needs the key");
    const Response list = request(port, changes + "?limit=5 HTTP/1.1" + auth);
    const QJsonObject page = QJsonDocument::fromJson(list.body).object();
    const QJsonObject item = page.value("items").toArray().at(0).toObject();
    check(list.code == 200 && item.value("path").toString() == photo && item.value("etag").toString().toLatin1() == etag
              && page.value("room").toBool() && !page.value("more").toBool(), "and has the photo");
    check(request(port, changes + "?since=x HTTP/1.1" + auth).code == 400, "a place that is no number: refused");
    check(request(port, "POST /api/v1/thumbnail/edited/changes HTTP/1.1" + auth).code == 405, "it is only read");
    write(photo + QStringLiteral(".xmp"), "another edit");
    check(request(port, ask + auth + "\r\nIf-None-Match: " + etag).code == 404, "the edit changed: none, without a scan");
    check(request(port, ask + auth + "\r\nIf-None-Match: *").code == 404, "nor any at all");
    check(put(photo, auth, large).code == 409, "and the old one is not taken back");
    check(QDir(root).entryList(QDir::Files).size() == 6, "nothing is written beside the photos");
    server.stop();
    registry.stopAll();
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    store(dir.path());
    feed(dir.path());
    http(dir.path());
    std::printf(failures ? "\n%d test(s) failed\n" : "\nAll tests passed\n", failures);
    return failures ? 1 : 0;
}
