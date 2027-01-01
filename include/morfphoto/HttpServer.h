/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QObject>
#include <QElapsedTimer>
#include <QByteArray>
#include <QThreadPool>
#include "morfphoto/ServiceConfig.h"

class QTcpServer;
class QTcpSocket;
class QNetworkAccessManager;

namespace morfphoto {

class ModuleRegistry;

// -----------------------------------------------------------------------------
// HttpServer: minimal HTTP/1.1 server handling GET and POST (including request bodies).
//
// Example routes (ADAPT to your domain):
//   GET  /status        -> morfBeacon-compatible (app, version, uptime, metrics)
//   GET  /healthz       -> { "status": "ok" }
//   GET  /modules       -> status of all modules
//   GET  /modules/{id}  -> status of one module
// -----------------------------------------------------------------------------
class HttpServer : public QObject {
    Q_OBJECT
public:
    HttpServer(ServiceConfig config, ModuleRegistry* registry, QObject* parent = nullptr);
    ~HttpServer() override;

    bool start();
    void stop();
    bool isListening() const;
    quint16 port() const;

private:
    void onNewConnection();
    void onSocketReadyRead(QTcpSocket* sock);
    void handleRequest(QTcpSocket* sock, const QByteArray& method,
                       const QByteArray& path, const QByteArray& body);
    void serveThumbnail(QTcpSocket* sock, const QByteArray& method,
                        const QString& queryString, bool requireCache, int edge = 400);
    void serveEditedThumbnail(QTcpSocket* sock, const QByteArray& method,
                              const QString& queryString, const QByteArray& body);
    void serveEditedChanges(QTcpSocket* sock, const QByteArray& method, const QString& queryString);
    // Answers an upload whose body is not wanted, and throws the body away.
    void refuseUpload(QTcpSocket* sock, int code, const QByteArray& body);
    QByteArray buildStatusJson() const;
    void reply(QTcpSocket* sock, int code, const QByteArray& reason, const QByteArray& body,
               const QByteArray& contentType = QByteArrayLiteral("application/json; charset=utf-8"),
               bool allowCors = false, const QByteArray& extraHeaders = {});

    ServiceConfig          m_config;
    QByteArray             m_apiKey;
    ModuleRegistry*        m_registry;
    QTcpServer*            m_server;
    QNetworkAccessManager* m_proxyManager = nullptr;
    QElapsedTimer          m_uptime;
    QThreadPool            m_apiReadPool;
    // status reads, kept apart so a slow count never holds up catalog pages
    QThreadPool            m_statusPool;
    QThreadPool            m_thumbnailPool;
    int                    m_thumbnailRequests = 0;
    QThreadPool            m_cachedThumbnailPool;
    int                    m_cachedThumbnailRequests = 0;
    int                    m_uploadRequests = 0;
    int                    m_semanticRequests = 0;
};

} // namespace morfphoto
