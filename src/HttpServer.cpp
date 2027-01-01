/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/HttpServer.h"
#include "morfphoto/ApiAuth.h"
#include "morfphoto/OriginCheck.h"
#include "morfphoto/ModuleRegistry.h"
#include "morfphoto/SelfDescription.h"
#include "morfphoto/Version.h"
#include "morfphoto/PhotoApi.h"
#include "morfphoto/PhotoModule.h"
#include "morfphoto/EditedThumbnails.h"
#include "morfphoto/FaceService.h"

#include <QTcpServer>
#include <QTimer>
#include <QTcpSocket>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QDateTime>
#include <QUrl>
#include <QUrlQuery>
#include <QFutureWatcher>
#include <QPointer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkProxy>
#include <QCryptographicHash>
#include <QThread>
#include <QtConcurrent>

#ifdef MORFPHOTO_HAS_ZLIB
#include <zlib.h>
#endif

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <utility>

namespace morfphoto {

namespace {
constexpr int kMaxRequestBytes = 65536;
constexpr int kMaxUploadsInFlight = 8;
constexpr auto kEditedThumbnailPath = "/api/v1/thumbnail/edited";

QByteArray toJson(const QJsonObject& o) {
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

int contentLength(const QByteArray& headerBlock) {
    for (const QByteArray& line : headerBlock.split('\n')) {
        const QByteArray l = line.trimmed();
        if (l.toLower().startsWith("content-length:"))
            return l.mid(l.indexOf(':') + 1).trimmed().toInt();
    }
    return 0;
}

// HTTP reason phrases for statuses that the photo API can return (in addition to 200/404).
QByteArray reasonFor(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Content Too Large";
        case 415: return "Unsupported Media Type";
        case 507: return "Insufficient Storage";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default:  return "OK";
    }
}

bool etagMatches(const QByteArray& ifNoneMatch, const QByteArray& etag) {
    if (ifNoneMatch.isEmpty())
        return false;
    for (const QByteArray& raw : ifNoneMatch.split(',')) {
        QByteArray token = raw.trimmed();
        if (token == "*")   // any there is
            return true;
        if (token.startsWith("W/"))
            token = token.mid(2).trimmed();
        if (token == etag)
            return true;
    }
    return false;
}

#ifdef MORFPHOTO_HAS_ZLIB
QByteArray gzipCompress(const QByteArray& input) {
    if (input.isEmpty())
        return {};
    z_stream zs{};
    if (deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return {};
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.constData()));
    zs.avail_in = static_cast<uInt>(input.size());

    QByteArray out;
    out.resize(static_cast<qsizetype>(deflateBound(&zs, zs.avail_in)) + 32);
    int rc = Z_OK;
    do {
        if (static_cast<qsizetype>(zs.total_out) >= out.size())
            out.resize(out.size() + 16384);
        zs.next_out = reinterpret_cast<Bytef*>(out.data() + zs.total_out);
        zs.avail_out = static_cast<uInt>(out.size() - static_cast<qsizetype>(zs.total_out));
        rc = deflate(&zs, Z_FINISH);
    } while (rc == Z_OK);

    const auto totalOut = static_cast<qsizetype>(zs.total_out);
    deflateEnd(&zs);
    if (rc != Z_STREAM_END)
        return {};
    out.resize(totalOut);
    return out;
}
#endif
} // namespace

HttpServer::HttpServer(ServiceConfig config, ModuleRegistry* registry, QObject* parent)
    : QObject(parent),
      m_config(std::move(config)),
      m_registry(registry),
      m_server(new QTcpServer(this)),
      m_proxyManager(new QNetworkAccessManager(this)) {
    connect(m_server, &QTcpServer::newConnection, this, &HttpServer::onNewConnection);
    m_proxyManager->setProxy(QNetworkProxy::NoProxy);
    // Environment takes precedence: a container secret should not have to live in a file.
    const bool lowMemory = qEnvironmentVariableIntValue("MORFPHOTO_LOW_MEMORY") == 1;
    m_apiReadPool.setMaxThreadCount(lowMemory ? 2 : qBound(2, QThread::idealThreadCount(), 4));
    m_statusPool.setMaxThreadCount(1);
    // Each of these threads may hold a decoded image.
    m_thumbnailPool.setMaxThreadCount(lowMemory ? 2 : qBound(4, QThread::idealThreadCount(), 8));
    m_cachedThumbnailPool.setMaxThreadCount(lowMemory ? 4 : 8);
    const QString envKey = qEnvironmentVariable("MORFPHOTO_API_KEY").trimmed();
    m_apiKey = (envKey.isEmpty() ? m_config.apiKey.trimmed() : envKey).toUtf8();
}

HttpServer::~HttpServer() {
    stop();
}

bool HttpServer::start() {
    if (m_config.httpPort == 0)
        return false;
    m_uptime.start();
    if (auto* photos = qobject_cast<PhotoModule*>(
            m_registry ? m_registry->firstOfType(QStringLiteral("photo")) : nullptr))
        photos->setUploadsAllowed(!m_apiKey.isEmpty());
    QHostAddress addr(m_config.bindAddress);
    if (addr.isNull())
        addr = QHostAddress(QHostAddress::AnyIPv4);
    return m_server->listen(addr, m_config.httpPort);
}

void HttpServer::stop() {
    if (m_server)
        m_server->close();
    m_apiReadPool.waitForDone();
    m_statusPool.waitForDone();
    m_thumbnailPool.waitForDone();
    m_cachedThumbnailPool.waitForDone();
}
bool HttpServer::isListening() const { return m_server->isListening(); }
quint16 HttpServer::port() const   { return m_server->isListening() ? m_server->serverPort() : 0; }

void HttpServer::onNewConnection() {
    while (m_server->hasPendingConnections()) {
        QTcpSocket* sock = m_server->nextPendingConnection();
        sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        connect(sock, &QTcpSocket::readyRead, this, [this, sock]() { onSocketReadyRead(sock); });
        connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
    }
}

void HttpServer::onSocketReadyRead(QTcpSocket* sock) {
    QByteArray buf = sock->property("buf").toByteArray();
    buf += sock->readAll();

    if (sock->property("inFlight").toBool()) {
        if (buf.size() > kMaxRequestBytes * 2) { sock->abort(); return; }
        sock->setProperty("buf", buf);
        return;
    }

    const int headerEnd = buf.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        if (buf.size() > kMaxRequestBytes) { sock->abort(); return; }
        sock->setProperty("buf", buf);
        return;
    }

    const QByteArray headerBlock = buf.left(headerEnd);
    // An uploaded thumbnail is larger than any other request. Who sends it, and how much,
    // is settled from its headers, before its body is taken in.
    const QList<QByteArray> request = headerBlock.left(headerBlock.indexOf("\r\n")).split(' ');
    const bool upload = request.value(0) == "PUT" && request.value(1).split('?').value(0) == kEditedThumbnailPath;
    if (upload) {
        const int length = contentLength(headerBlock);
        if (isCrossOriginWrite("PUT", headerValue(headerBlock, "Origin"), headerValue(headerBlock, "Host")))
            return refuseUpload(sock, 403, "{\"error\":\"cross_origin_forbidden\"}");
        // Without a key anyone on the network may read, but not add pictures.
        if (m_apiKey.isEmpty())
            return refuseUpload(sock, 403, "{\"error\":\"api_key_required\"}");
        if (!isAuthorized(headerValue(headerBlock, "Authorization"), m_apiKey))
            return refuseUpload(sock, 401, "{\"error\":\"unauthorized\"}");
        if (length <= 0)
            return refuseUpload(sock, 411, "{\"error\":\"length_required\"}");
        if (length > EditedThumbnails::kMaxUploadBytes)
            return refuseUpload(sock, 413, "{\"error\":\"thumbnail_too_large\"}");
    }
    const int maxBytes = upload ? EditedThumbnails::kMaxUploadBytes + kMaxRequestBytes : kMaxRequestBytes;
    const int needed = qMax(0, contentLength(headerBlock));
    const int bodyStart = headerEnd + 4;
    if (buf.size() - bodyStart < needed) {
        if (buf.size() > maxBytes) { sock->abort(); return; }
        sock->setProperty("buf", buf);
        return;
    }

    const int lineEnd = buf.indexOf("\r\n");
    const QList<QByteArray> parts = buf.left(lineEnd).split(' ');
    const QByteArray method = parts.value(0);
    const QByteArray path = parts.value(1);
    const QByteArray httpVersion = parts.value(2);
    const QByteArray body = buf.mid(bodyStart, needed);

    const QByteArray connHdr = headerValue(headerBlock, "Connection").toLower();
    const bool keepAlive = (httpVersion == "HTTP/1.0")
        ? connHdr.contains("keep-alive")
        : !connHdr.contains("close");
    const bool acceptsGzip = headerValue(headerBlock, "Accept-Encoding").toLower().contains("gzip");
    const QByteArray ifNoneMatch = headerValue(headerBlock, "If-None-Match");

    sock->setProperty("keepAlive", keepAlive);
    sock->setProperty("acceptsGzip", acceptsGzip);
    sock->setProperty("ifNoneMatch", ifNoneMatch);
    sock->setProperty("inFlight", true);

    if (auto* idleTimer = sock->findChild<QTimer*>(QStringLiteral("idleTimer")))
        idleTimer->stop();

    buf.remove(0, bodyStart + needed);
    sock->setProperty("buf", buf);

    if (qEnvironmentVariableIntValue("MORFPHOTO_HTTP_DEBUG") == 1) {
        const QByteArray logPath = path.split('?').value(0);
        const char* route = "other";
        if (logPath == "/healthz")
            route = "health";
        else if (logPath == "/api/v1/library/subfolders")
            route = "subfolders";
        else if (logPath == "/api/v1/library/changes")
            route = "changes";
        else if (logPath == "/api/v1/library" || logPath.startsWith("/api/v1/library/"))
            route = "catalog";
        else if (logPath.startsWith("/api/v1/thumbnail"))
            route = "thumbnail";
        else if (logPath == "/api/v1/search/semantic" || logPath == "/api/v1/search/embedding")
            route = "semantic";
        else if (logPath.startsWith("/api/v1/faces/"))
            route = "faces";
        else if (logPath == "/api/v1/index/status")
            route = "index-status";
        sock->setProperty("httpLogRoute", QString::fromLatin1(route));
        sock->setProperty("httpLogStartMs", m_uptime.elapsed());
    }

    // Anti-CSRF: a write with an Origin different from Host came from another site.
    if (isCrossOriginWrite(method, headerValue(headerBlock, "Origin"),
                           headerValue(headerBlock, "Host"))) {
        reply(sock, 403, reasonFor(403), "{\"error\":\"cross_origin_forbidden\"}",
              QByteArrayLiteral("application/json; charset=utf-8"), false);
        return;
    }

    // Use the same parsing as handleRequest so the guard and router see the same path.
    const int query = path.indexOf('?');
    if (isApiPath(query < 0 ? path : path.left(query))
        && !isAuthorized(headerValue(headerBlock, "Authorization"), m_apiKey)) {
        reply(sock, 401, reasonFor(401), "{\"error\":\"unauthorized\"}",
              QByteArrayLiteral("application/json; charset=utf-8"), false,
              QByteArrayLiteral("WWW-Authenticate: Bearer\r\n"));
        return;
    }
    handleRequest(sock, method, path, body);
}

void HttpServer::handleRequest(QTcpSocket* sock, const QByteArray& method,
                               const QByteArray& rawPath, const QByteArray& body) {
    const int qpos = rawPath.indexOf('?');
    const QByteArray path = qpos < 0 ? rawPath : rawPath.left(qpos);
    const QString queryString = qpos < 0 ? QString() : QString::fromUtf8(rawPath.mid(qpos + 1));
    int        code   = 200;
    QByteArray reason = "OK";
    QByteArray out;

    if (path == QByteArray(kEditedThumbnailPath) + "/changes") {
        serveEditedChanges(sock, method, queryString);
        return;
    }

    if (path == kEditedThumbnailPath) {
        serveEditedThumbnail(sock, method, queryString, body);
        return;
    }

    if (path == "/api/v1/thumbnail/variant") {
        const QString edge = QUrlQuery(queryString).queryItemValue(QStringLiteral("edge"));
        if (edge != QStringLiteral("800") && edge != QStringLiteral("1600") && edge != QStringLiteral("2400")) {
            reply(sock, 400, reasonFor(400), "{\"error\":\"invalid_thumbnail_edge\"}");
            return;
        }
        serveThumbnail(sock, method, queryString, false, edge.toInt());
        return;
    }

    if (path == "/api/v1/thumbnail" || path == "/api/v1/thumbnail/" ||
        path == "/api/v1/thumbnail/cached" || path == "/api/v1/thumbnail/cached/") {
        serveThumbnail(sock, method, queryString, path.contains("/cached"));
        return;
    }

    if (path == "/api/v1/faces/changes" || path == "/api/v1/faces/photo" || path == "/api/v1/faces/crop") {
        IModule* mod = m_registry ? m_registry->firstOfType(QStringLiteral("photo")) : nullptr;
        auto* photos = qobject_cast<PhotoModule*>(mod);
        FaceService* faces = photos ? photos->faceService() : nullptr;
        if (!faces) {
            reply(sock, 404, reasonFor(404), "{\"error\":\"faces_disabled\"}");
            return;
        }
        if (path == "/api/v1/faces/changes") {
            if (method != "GET") {
                reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
                return;
            }
            const QUrlQuery q(queryString);
            const qint64 since = q.queryItemValue(QStringLiteral("since")).toLongLong();
            bool limitOk = false;
            const int rawLimit = q.queryItemValue(QStringLiteral("limit")).toInt(&limitOk);
            const int limit = limitOk ? rawLimit : 500;
            auto* watcher = new QFutureWatcher<QByteArray>(this);
            connect(watcher, &QFutureWatcher<QByteArray>::finished, this,
                    [this, sp = QPointer<QTcpSocket>(sock), watcher] {
                const QByteArray payload = watcher->result();
                watcher->deleteLater();
                if (!sp || sp->state() == QAbstractSocket::UnconnectedState)
                    return;
                reply(sp, 200, reasonFor(200), payload,
                      QByteArrayLiteral("application/json; charset=utf-8"), true);
            });
            watcher->setFuture(QtConcurrent::run(&m_apiReadPool, [faces, since, limit]() {
                return toJson(faces->changesJson(since, limit));
            }));
            return;
        }
        if (path == "/api/v1/faces/photo") {
            if (method != "POST") {
                reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
                return;
            }
            QJsonParseError pe;
            const QJsonDocument doc = QJsonDocument::fromJson(body, &pe);
            if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
                reply(sock, 400, reasonFor(400), "{\"error\":\"invalid_json\"}");
                return;
            }
            const QString photoPath = doc.object().value(QStringLiteral("path")).toString().trimmed();
            if (photoPath.isEmpty()) {
                reply(sock, 400, reasonFor(400), "{\"error\":\"missing_path\"}");
                return;
            }
            struct PhotoResp { int code = 200; QByteArray body; };
            auto* watcher = new QFutureWatcher<PhotoResp>(this);
            connect(watcher, &QFutureWatcher<PhotoResp>::finished, this,
                    [this, sp = QPointer<QTcpSocket>(sock), watcher] {
                const PhotoResp r = watcher->result();
                watcher->deleteLater();
                if (!sp || sp->state() == QAbstractSocket::UnconnectedState)
                    return;
                reply(sp, r.code, reasonFor(r.code), r.body);
            });
            watcher->setFuture(QtConcurrent::run(&m_apiReadPool, [faces, photoPath]() -> PhotoResp {
                bool found = false;
                QString err;
                const QJsonObject obj = faces->photoJson(photoPath, &found, &err);
                if (found)
                    return {200, toJson(obj)};
                if (!err.isEmpty())
                    return {503, toJson(QJsonObject{{QStringLiteral("error"), err}})};
                return {404, QByteArrayLiteral("{\"error\":\"photo_not_found\"}")};
            }));
            return;
        }
        // GET /api/v1/faces/crop
        if (method != "GET") {
            reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
            return;
        }
        const QUrlQuery q(queryString);
        const QString photoPath = q.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
        bool xOk = false, yOk = false, wOk = false, hOk = false, sOk = false;
        const double x = q.queryItemValue(QStringLiteral("x")).toDouble(&xOk);
        const double y = q.queryItemValue(QStringLiteral("y")).toDouble(&yOk);
        const double w = q.queryItemValue(QStringLiteral("w")).toDouble(&wOk);
        const double h = q.queryItemValue(QStringLiteral("h")).toDouble(&hOk);
        const int rawSize = q.queryItemValue(QStringLiteral("size")).toInt(&sOk);
        const int size = sOk ? rawSize : 160;
        if (photoPath.isEmpty() || !xOk || !yOk || !wOk || !hOk || w <= 0.0 || h <= 0.0) {
            reply(sock, 400, reasonFor(400), "{\"error\":\"invalid_crop_params\"}");
            return;
        }
        const QByteArray ifNoneMatch = sock->property("ifNoneMatch").toByteArray();
        struct CropResp { int code = 200; QByteArray body; QByteArray etag; };
        auto* watcher = new QFutureWatcher<CropResp>(this);
        connect(watcher, &QFutureWatcher<CropResp>::finished, this,
                [this, sp = QPointer<QTcpSocket>(sock), watcher, ifNoneMatch] {
            const CropResp r = watcher->result();
            watcher->deleteLater();
            if (!sp || sp->state() == QAbstractSocket::UnconnectedState)
                return;
            if (r.code != 200) {
                reply(sp, r.code, reasonFor(r.code), r.body);
                return;
            }
            const QByteArray extra = r.etag.isEmpty()
                ? QByteArrayLiteral("Cache-Control: private, max-age=86400\r\n")
                : ("Cache-Control: private, max-age=86400\r\nETag: " + r.etag + "\r\n");
            if (!r.etag.isEmpty() && etagMatches(ifNoneMatch, r.etag)) {
                reply(sp, 304, reasonFor(304), QByteArray(), QByteArrayLiteral("image/jpeg"), false, extra);
                return;
            }
            reply(sp, 200, reasonFor(200), r.body, QByteArrayLiteral("image/jpeg"), false, extra);
        });
        watcher->setFuture(QtConcurrent::run(&m_thumbnailPool, [faces, photoPath, x, y, w, h, size]() -> CropResp {
            QByteArray etag;
            const QByteArray jpeg = faces->cropJpeg(photoPath, x, y, w, h, size, &etag);
            if (jpeg.isEmpty())
                return {404, QByteArrayLiteral("{\"error\":\"crop_unavailable\"}"), {}};
            return {200, jpeg, etag};
        }));
        return;
    }

    if (path == "/api/v1/search/semantic" || path == "/api/v1/search/embedding") {
        const bool embedding = path == "/api/v1/search/embedding";
        if (method != "POST") {
            reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
            return;
        }
        if (qEnvironmentVariableIsEmpty("MORFPHOTO_CLIP_DIR")) {
            reply(sock, 404, reasonFor(404), "{\"error\":\"semantic_search_disabled\"}");
            return;
        }
        if (m_semanticRequests >= 4) {
            reply(sock, 503, reasonFor(503), "{\"error\":\"semantic_search_busy\"}");
            return;
        }
        ++m_semanticRequests;
        auto released = std::make_shared<std::atomic_bool>(false);
        auto release = [this, released]() {
            if (!released->exchange(true))
                --m_semanticRequests;
        };
        QNetworkRequest request(QUrl(embedding ? QStringLiteral("http://127.0.0.1:8794/embedding")
                                          : QStringLiteral("http://127.0.0.1:8794/search")));
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        request.setTransferTimeout(20000);
        auto* result = m_proxyManager->post(request, body);
        auto abortOnClose = [release, resultPtr = QPointer<QNetworkReply>(result)]() {
            release();
            if (resultPtr) {
                resultPtr->abort();
                resultPtr->deleteLater();
            }
        };
        connect(sock, &QTcpSocket::disconnected, result, abortOnClose);
        connect(sock, &QObject::destroyed, result, abortOnClose);
        connect(result, &QNetworkReply::finished, this,
                [this, sp = QPointer<QTcpSocket>(sock), result, release] {
            release();
            const int status = result->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray payload = status ? result->readAll() :
                QByteArrayLiteral("{\"error\":\"semantic_search_unavailable\"}");
            result->deleteLater();
            if (!sp || sp->state() == QAbstractSocket::UnconnectedState)
                return;
            const int code = status ? status : 503;
            reply(sp, code, reasonFor(code), payload);
        });
        return;
    }

    // ---- Business API /api/v1: delegated to the photo domain (PhotoApi) ----
    if (path.startsWith("/api/")) {
        IModule* mod = m_registry ? m_registry->firstOfType(QStringLiteral("photo")) : nullptr;
        auto* photos = qobject_cast<PhotoModule*>(mod);
        const bool isOffloadableRead = (method == "GET") &&
            (path == "/api/v1/library" || path.startsWith("/api/v1/library/") ||
             path == "/api/v1/photos" || path.startsWith("/api/v1/photos/") ||
             path == "/api/v1/contexts" || path == "/api/v1/context" ||
             path == "/api/v1/folders" || path == "/api/v1/index/status");
        // Index status counts the whole catalog: on a slow disk that takes minutes, and on
        // this thread it would stop every reply, /healthz included. Its own pool keeps it
        // from holding up the other reads too.
        const bool isStatusRead = path == "/api/v1/index/status";
        const QString pathStr = QString::fromUtf8(path);
        const bool isLibraryPath = (method == "GET") &&
            (path == "/api/v1/library" || path.startsWith("/api/v1/library/"));

        if (isOffloadableRead && photos != nullptr) {
            QElapsedTimer timer;
            timer.start();
            struct ApiReadResult {
                PhotoApi::Result api;
                QByteArray extraHeaders;
            };
            const QByteArray ifNoneMatch = isLibraryPath
                ? sock->property("ifNoneMatch").toByteArray()
                : QByteArray();
            auto* watcher = new QFutureWatcher<ApiReadResult>(this);
            connect(watcher, &QFutureWatcher<ApiReadResult>::finished, this,
                    [this, sp = QPointer<QTcpSocket>(sock), watcher, timer, isLibraryPath] {
                const ApiReadResult r = watcher->result();
                watcher->deleteLater();
                const qint64 elapsedMs = timer.elapsed();
                if (isLibraryPath && elapsedMs >= 500) {
                    qWarning() << "Immage Accelerator slow library request:" << elapsedMs << "ms, HTTP" << r.api.code;
                }
                if (!sp || sp->state() == QAbstractSocket::UnconnectedState)
                    return;
                reply(sp, r.api.code, reasonFor(r.api.code), r.api.body,
                      r.api.contentType, true, r.extraHeaders);
            });
            watcher->setFuture(QtConcurrent::run(isStatusRead ? &m_statusPool : &m_apiReadPool,
                [photos, method, pathStr, queryString, body, isLibraryPath, ifNoneMatch]() -> ApiReadResult {
                    QByteArray extraHeaders;
                    // Change feed: its ETag comes from (catalog_id, high_water), not catalog_revision;
                    // calculating it requires reading from the database.
                    if (isLibraryPath && pathStr == QLatin1String("/api/v1/library/changes")) {
                        QString catalogId;
                        qint64 highWater = 0;
                        if (photos->libraryEnabled() && photos->changeState(&catalogId, &highWater)) {
                            const QByteArray etag = "\"chg-" + catalogId.toLatin1() + "-"
                                + QByteArray::number(highWater) + "\"";
                            if (etagMatches(ifNoneMatch, etag)) {
                                return {{304, QByteArray(), QByteArrayLiteral("application/json; charset=utf-8")},
                                        "Cache-Control: private, no-cache\r\nETag: " + etag + "\r\n"};
                            }
                        }
                        PhotoApi::Result res = PhotoApi(photos).handle(method, pathStr, queryString, body);
                        QByteArray headers;
                        if (res.code == 200 && !res.etag.isEmpty())
                            headers = "Cache-Control: private, no-cache\r\nETag: " + res.etag + "\r\n";
                        return {std::move(res), headers};
                    }
                    if (isLibraryPath && photos->libraryEnabled()) {
                        const QByteArray rev = photos->catalogRevision().toLatin1();
                        if (!rev.isEmpty()) {
                            const QByteArray etag = "\"cat-" + rev + "\"";
                            extraHeaders = "Cache-Control: private, no-cache\r\nETag: " + etag
                                + "\r\nX-Catalog-Revision: " + rev + "\r\n";
                            if (etagMatches(ifNoneMatch, etag)) {
                                return {{304, QByteArray(), QByteArrayLiteral("application/json; charset=utf-8")},
                                        extraHeaders};
                            }
                        }
                    }
                    PhotoApi::Result res = PhotoApi(photos).handle(method, pathStr, queryString, body);
                    return {std::move(res), res.code == 200 ? extraHeaders : QByteArray()};
                }));
            return;
        }

        PhotoApi api(photos);
        QElapsedTimer timer;
        timer.start();
        const PhotoApi::Result r = api.handle(method, pathStr, queryString, body);
        const qint64 elapsedMs = timer.elapsed();
        if (isLibraryPath && elapsedMs >= 500) {
            qWarning() << "Immage Accelerator slow library request:" << elapsedMs << "ms, HTTP" << r.code;
        }
        reply(sock, r.code, reasonFor(r.code), r.body, r.contentType, method == "GET");
        return;
    }

    // ---- GET routes ------------------------------------------------------
    if (method != "GET") {
        code = 405; reason = "Method Not Allowed";
        out = "{\"error\":\"method not allowed\"}";
    } else if (path == "/healthz") {
        out = "{\"status\":\"ok\"}";
    } else if (path == "/status") {
        out = buildStatusJson();
    } else if (path == "/modules") {
        QJsonObject o;
        o["modules"] = m_registry ? m_registry->modulesJson() : QJsonArray{};
        o["count"]   = m_registry ? m_registry->count() : 0;
        o["ts"]      = static_cast<double>(QDateTime::currentSecsSinceEpoch());
        out = toJson(o);
    } else if (path.startsWith("/modules/")) {
        const QString id = QUrl::fromPercentEncoding(path.mid(9));
        bool found = false;
        const QJsonObject o = m_registry ? m_registry->moduleJson(id, &found) : QJsonObject{};
        if (found) { out = toJson(o); }
        else { code = 404; reason = "Not Found"; out = "{\"error\":\"module not found\"}"; }
    } else {
        code = 404; reason = "Not Found";
        out = "{\"error\":\"not found\"}";
    }

    reply(sock, code, reason, out, QByteArrayLiteral("application/json; charset=utf-8"),
          method == "GET");
}

void HttpServer::serveThumbnail(QTcpSocket* sock, const QByteArray& method,
                                const QString& queryString, bool requireCache, int edge) {
    if (method != "GET") {
        reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
        return;
    }
    const QString path = QUrlQuery(queryString).queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
    if (path.isEmpty()) {
        reply(sock, 400, reasonFor(400), "{\"error\":\"missing_path\"}");
        return;
    }
    IModule* mod = m_registry ? m_registry->firstOfType(QStringLiteral("photo")) : nullptr;
    const auto* photos = qobject_cast<PhotoModule*>(mod);
    int& requests = requireCache ? m_cachedThumbnailRequests : m_thumbnailRequests;
    const int maxInFlight = requireCache ? 128 : 64;
    if (!photos || requests >= maxInFlight) {
        reply(sock, 503, reasonFor(503), "{\"error\":\"thumbnail_unavailable\"}");
        return;
    }

    // The worker does not retain the module or socket. Only the HTTP thread registers
    // and removes requests and publishes responses.
    ++requests;
    struct ThumbnailResult {
        QByteArray jpeg;
        qint64 queueMs;
        qint64 readMs;
    };
    QElapsedTimer queued;
    queued.start();
    const bool logCached = requireCache && sock->property("httpLogRoute").isValid();
    auto* watcher = new QFutureWatcher<ThumbnailResult>(this);
    connect(watcher, &QFutureWatcher<ThumbnailResult>::finished, this,
            [this, socket = QPointer<QTcpSocket>(sock), watcher, logCached, requireCache] {
        --(requireCache ? m_cachedThumbnailRequests : m_thumbnailRequests);
        const auto result = watcher->result();
        const auto& jpeg = result.jpeg;
        watcher->deleteLater();
        if (logCached) {
            qInfo().noquote() << "Immage Accelerator HTTP thumbnail cache" << (jpeg.isEmpty() ? "miss" : "hit")
                              << "queue_ms" << result.queueMs << "read_ms" << result.readMs;
        }
        if (!socket || socket->state() == QAbstractSocket::UnconnectedState)
            return;
        if (jpeg.isEmpty()) {
            reply(socket, 404, reasonFor(404), "{\"error\":\"thumbnail_not_found\"}");
            return;
        }
        const QByteArray etag = "\"" + QCryptographicHash::hash(jpeg, QCryptographicHash::Md5).toHex() + "\"";
        const QByteArray cacheHeaders = "Cache-Control: public, max-age=86400\r\nETag: " + etag + "\r\n";
        const QByteArray ifNoneMatch = socket->property("ifNoneMatch").toByteArray();
        if (etagMatches(ifNoneMatch, etag))
            reply(socket, 304, reasonFor(304), "", "image/jpeg", true, cacheHeaders);
        else
            reply(socket, 200, reasonFor(200), jpeg, "image/jpeg", true, cacheHeaders);
    });
    auto* pool = requireCache ? &m_cachedThumbnailPool : &m_thumbnailPool;
    watcher->setFuture(QtConcurrent::run(pool,
        [read = photos->thumbnailReader(requireCache, false, edge), path, queued] {
            const qint64 queueMs = queued.elapsed();
            auto jpeg = read(path);
            return ThumbnailResult{std::move(jpeg), queueMs, queued.elapsed() - queueMs};
        }));
}

void HttpServer::refuseUpload(QTcpSocket* sock, int code, const QByteArray& body) {
    disconnect(sock, &QTcpSocket::readyRead, this, nullptr);
    sock->setProperty("buf", QByteArray());
    // Closing with unread data resets the connection, and the client would not see why
    // it was refused: what still comes is read and dropped, for a moment.
    connect(sock, &QTcpSocket::readyRead, sock, [sock] { sock->readAll(); });
    sock->write("HTTP/1.1 " + QByteArray::number(code) + " " + reasonFor(code)
                + "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: "
                + QByteArray::number(body.size()) + "\r\n"
                + (code == 401 ? QByteArrayLiteral("WWW-Authenticate: Bearer\r\n") : QByteArray())
                + "Connection: close\r\n\r\n" + body);
    QTimer::singleShot(2000, sock, &QTcpSocket::disconnectFromHost);
    QTimer::singleShot(10000, sock, &QTcpSocket::abort);
}

// GET ?path=&version=&edge=&renderer=   the edited thumbnail, if it is still the edit's
// PUT ?path=&version=&sidecar=&data=&size=&mtime=&renderer=   a JPEG rendered by Immage
void HttpServer::serveEditedThumbnail(QTcpSocket* sock, const QByteArray& method,
                                      const QString& queryString, const QByteArray& body) {
    const bool put = method == "PUT";
    if (!put && method != "GET") {
        reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
        return;
    }
    const QUrlQuery q(queryString);
    const auto text = [&q](const char* name) { return q.queryItemValue(QLatin1String(name), QUrl::FullyDecoded); };
    const auto number = [&text](const char* name, qint64 fallback, qint64 max, bool* ok) {
        const QString value = text(name);
        if (value.isEmpty())
            return fallback;
        bool good = false;
        const qint64 n = value.toLongLong(&good);
        if (!good || n < 0 || n > max)
            *ok = false;
        return n;
    };
    bool ok = true;
    EditedThumbnails::Upload upload;
    upload.path = text("path");
    upload.version = static_cast<int>(number("version", 0, EditedThumbnails::kMaxVersion, &ok));
    upload.renderer = static_cast<int>(number("renderer", 0, 1000000, &ok));
    const int edge = static_cast<int>(number("edge", 400, EditedThumbnails::kMaxEdge, &ok));
    if (put) {
        const auto isHash = [](const QByteArray& h) {
            return h.size() == 64 && std::all_of(h.begin(), h.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        };
        upload.sidecarHash = text("sidecar").toLatin1();
        upload.dataHash = text("data").toLatin1();
        upload.size = number("size", -1, std::numeric_limits<qint64>::max(), &ok);
        upload.mtime = number("mtime", -1, std::numeric_limits<qint64>::max(), &ok);
        upload.jpeg = body;
        ok = ok && upload.size >= 0 && upload.mtime >= 0 && isHash(upload.sidecarHash)
            && (upload.dataHash == "-" || isHash(upload.dataHash));
    }
    if (!ok || upload.path.isEmpty()) {
        reply(sock, 400, reasonFor(400), "{\"error\":\"invalid_parameters\"}");
        return;
    }
    IModule* mod = m_registry ? m_registry->firstOfType(QStringLiteral("photo")) : nullptr;
    const auto* photos = qobject_cast<PhotoModule*>(mod);
    const auto store = photos ? photos->editedThumbnails() : nullptr;
    if (!store) {
        reply(sock, 404, reasonFor(404), "{\"error\":\"edited_thumbnails_disabled\"}");
        return;
    }
    int& requests = put ? m_uploadRequests : m_cachedThumbnailRequests;
    if (requests >= (put ? kMaxUploadsInFlight : 128)) {
        reply(sock, 503, reasonFor(503), "{\"error\":\"thumbnail_unavailable\"}");
        return;
    }
    ++requests;
    auto* watcher = new QFutureWatcher<EditedThumbnails::Result>(this);
    connect(watcher, &QFutureWatcher<EditedThumbnails::Result>::finished, this,
            [this, socket = QPointer<QTcpSocket>(sock), watcher, put] {
        --(put ? m_uploadRequests : m_cachedThumbnailRequests);
        const auto result = watcher->result();
        watcher->deleteLater();
        if (!socket || socket->state() == QAbstractSocket::UnconnectedState)
            return;
        if (result.code != 200) {
            const QByteArray error = result.code == 409 ? "edit_changed" : result.code == 415 ? "invalid_jpeg"
                : result.code == 507 ? "no_space" : "thumbnail_not_found";
            reply(socket, result.code, reasonFor(result.code), "{\"error\":\"" + error + "\"}");
            return;
        }
        // Asked about every time: the edit may have changed since.
        const QByteArray headers = "Cache-Control: no-cache\r\nETag: " + result.etag + "\r\n";
        if (put)
            reply(socket, 200, reasonFor(200), "{\"status\":\"ok\"}",
                  QByteArrayLiteral("application/json; charset=utf-8"), false, headers);
        else if (etagMatches(socket->property("ifNoneMatch").toByteArray(), result.etag))
            reply(socket, 304, reasonFor(304), "", "image/jpeg", true, headers);
        else
            reply(socket, 200, reasonFor(200), result.jpeg, "image/jpeg", true, headers);
    });
    watcher->setFuture(QtConcurrent::run(put ? &m_thumbnailPool : &m_cachedThumbnailPool,
        [store, resolve = photos->photoResolver(), upload, edge, put]() mutable -> EditedThumbnails::Result {
            upload.path = resolve(upload.path);
            if (upload.path.isEmpty())
                return {};
            return put ? store->put(upload) : store->get(upload.path, upload.version, edge, upload.renderer);
        }));
}

// GET ?feed=&since=&limit=   the edited thumbnails kept, oldest first, after one seen before
void HttpServer::serveEditedChanges(QTcpSocket* sock, const QByteArray& method, const QString& queryString) {
    if (method != "GET") {
        reply(sock, 405, reasonFor(405), "{\"error\":\"method_not_allowed\"}");
        return;
    }
    const QUrlQuery q(queryString);
    bool sinceOk = true, limitOk = true;
    const QString since = q.queryItemValue(QStringLiteral("since")), limit = q.queryItemValue(QStringLiteral("limit"));
    const qint64 after = since.isEmpty() ? 0 : since.toLongLong(&sinceOk);
    const int count = limit.isEmpty() ? 500 : limit.toInt(&limitOk);
    if (!sinceOk || !limitOk || after < 0 || count < 1 || count > 1000) {
        reply(sock, 400, reasonFor(400), "{\"error\":\"invalid_parameters\"}");
        return;
    }
    const auto* photos = qobject_cast<PhotoModule*>(m_registry ? m_registry->firstOfType(QStringLiteral("photo")) : nullptr);
    const auto store = photos ? photos->editedThumbnails() : nullptr;
    if (!store) {
        reply(sock, 404, reasonFor(404), "{\"error\":\"edited_thumbnails_disabled\"}");
        return;
    }
    if (m_cachedThumbnailRequests >= 128) {
        reply(sock, 503, reasonFor(503), "{\"error\":\"thumbnail_unavailable\"}");
        return;
    }
    ++m_cachedThumbnailRequests;
    auto* watcher = new QFutureWatcher<QByteArray>(this);
    connect(watcher, &QFutureWatcher<QByteArray>::finished, this, [this, socket = QPointer<QTcpSocket>(sock), watcher] {
        --m_cachedThumbnailRequests;
        const QByteArray body = watcher->result();
        watcher->deleteLater();
        if (socket && socket->state() != QAbstractSocket::UnconnectedState)
            reply(socket, 200, reasonFor(200), body, QByteArrayLiteral("application/json; charset=utf-8"), true,
                  "Cache-Control: no-store\r\n");
    });
    watcher->setFuture(QtConcurrent::run(&m_cachedThumbnailPool,
        [store, feed = q.queryItemValue(QStringLiteral("feed")).toLatin1(), after, count] {
            const auto changes = store->changes(feed, after, count);
            QJsonArray items;
            for (const auto& c : changes.items)
                items.append(QJsonObject{{"seq", c.seq}, {"path", c.path}, {"version", c.version},
                                         {"etag", QString::fromLatin1(c.etag)}, {"renderer", c.renderer}});
            return toJson({{"feed", QString::fromLatin1(changes.feed)}, {"next", changes.next},
                           {"more", changes.more}, {"room", changes.room}, {"items", items}});
        }));
}

QByteArray HttpServer::buildStatusJson() const {
    QJsonObject o;
    o["app"]      = m_config.appName;
    o["host"]     = QHostInfo::localHostName();
    o["version"]  = morfphoto::version();
    o["proto"]    = QString::fromLatin1(morfphoto::kProtocol);
    o["state"]    = m_registry ? m_registry->state() : QStringLiteral("ok");
    o["uptime_s"] = static_cast<double>(m_uptime.isValid() ? m_uptime.elapsed() / 1000 : 0);
    o["ts"]       = static_cast<double>(QDateTime::currentSecsSinceEpoch());
    o["metrics"]  = m_registry ? m_registry->metrics() : QJsonObject{};

    // CURRENT activity (generic `activity/1` contract): optional field present only
    // while a module is working. morfMonitor reads it in real time. Never included
    // in the beacon heartbeat. See morfSystem/docs/CONTRAT-ACTIVITE.md.
    const QJsonObject activity = m_registry ? m_registry->activity() : QJsonObject{};
    if (!activity.isEmpty())
        o["activity"] = activity;

    // API announcement details come from one SHARED source of truth. All morfSystem
    // services describe themselves this way. describeService emits `web_ui` only
    // when fillAnnouncedDetail declares an interface; Immage Accelerator has no UI, so only
    // the `api` block appears.
    morfbeacon::PresenceConfig self;
    fillAnnouncedDetail(self);
    const QJsonObject detail = morfbeacon::describeService(self, port());
    for (auto it = detail.constBegin(); it != detail.constEnd(); ++it)
        o[it.key()] = it.value();

    return toJson(o);
}

void HttpServer::reply(QTcpSocket* sock, int code, const QByteArray& reason, const QByteArray& body,
                       const QByteArray& contentType, bool allowCors,
                       const QByteArray& extraHeaders) {
    const bool keepAlive = sock->property("keepAlive").toBool();
    QByteArray payload = body;
    QByteArray gzipHeaders;
#ifdef MORFPHOTO_HAS_ZLIB
    const bool acceptsGzip = sock->property("acceptsGzip").toBool();
    if (acceptsGzip && body.size() >= 1024 && contentType.startsWith("application/json")
        && !extraHeaders.contains("Content-Encoding:")) {
        QByteArray compressed = gzipCompress(body);
        if (!compressed.isEmpty() && compressed.size() < body.size()) {
            payload = std::move(compressed);
            gzipHeaders = QByteArrayLiteral("Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n");
        }
    }
#endif

    const auto route = sock->property("httpLogRoute");
    if (route.isValid()) {
        qInfo().noquote() << "Immage Accelerator HTTP" << route.toString() << "status" << code
                          << "handler_ms" << m_uptime.elapsed() - sock->property("httpLogStartMs").toLongLong()
                          << "bytes" << payload.size();
    }

    QByteArray header;
    header.reserve(256 + extraHeaders.size() + gzipHeaders.size());
    header += "HTTP/1.1 " + QByteArray::number(code) + " " + reason + "\r\n";
    header += "Content-Type: " + contentType + "\r\n";
    header += "Content-Length: " + QByteArray::number(payload.size()) + "\r\n";
    // CORS is open for reads only, never for writes (CSRF).
    if (allowCors)
        header += "Access-Control-Allow-Origin: *\r\nAccess-Control-Expose-Headers: ETag, X-Catalog-Revision\r\n";
    header += extraHeaders;
    header += gzipHeaders;
    if (keepAlive)
        header += "Connection: keep-alive\r\nKeep-Alive: timeout=30\r\n\r\n";
    else
        header += "Connection: close\r\n\r\n";

    if (!keepAlive)
        disconnect(sock, &QTcpSocket::readyRead, this, nullptr);

    if (sock->write(header) < 0 || (!payload.isEmpty() && sock->write(payload) < 0)) {
        sock->abort();
        return;
    }

    if (keepAlive) {
        sock->setProperty("inFlight", false);
        sock->setProperty("httpLogRoute", QVariant());
        auto* idleTimer = sock->findChild<QTimer*>(QStringLiteral("idleTimer"));
        if (!idleTimer) {
            idleTimer = new QTimer(sock);
            idleTimer->setObjectName(QStringLiteral("idleTimer"));
            idleTimer->setSingleShot(true);
            connect(idleTimer, &QTimer::timeout, sock, &QTcpSocket::disconnectFromHost);
        }
        idleTimer->start(30000);
        if (!sock->property("buf").toByteArray().isEmpty()) {
            QMetaObject::invokeMethod(this, [this, sp = QPointer<QTcpSocket>(sock)] {
                if (sp)
                    onSocketReadyRead(sp);
            }, Qt::QueuedConnection);
        }
        return;
    }

    // Qt drains queued bytes before closing. Bound the drain for clients that stop reading.
    QTimer::singleShot(10000, sock, [sock, route] {
        if (route.isValid())
            qWarning().noquote() << "Immage Accelerator HTTP drain timed out" << route.toString()
                                 << "queued_bytes" << sock->bytesToWrite();
        sock->abort();
    });
    sock->disconnectFromHost();
}

} // namespace morfphoto
