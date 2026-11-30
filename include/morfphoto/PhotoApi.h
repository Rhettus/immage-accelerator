/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QByteArray>
#include <QString>

// -----------------------------------------------------------------------------
// PhotoApi: routes the public /api/v1 contract to PhotoModule.
//
// This layer contains no domain logic or SQL: it validates parameters, calls the module
// (the domain facade), and serializes the result. The generic HTTP server delegates
// all /api/ requests here. Errors use the consistent body { "error": "...",
// "detail": "..." } and standard HTTP status codes.
// -----------------------------------------------------------------------------
namespace morfphoto {

class PhotoModule;

class PhotoApi {
public:
    struct Result {
        int        code;
        QByteArray body;   // UTF-8 JSON by default, or binary (see contentType)
        // MIME type of the response. JSON by default; some routes return binary data
        // (e.g. an image/jpeg thumbnail). The HTTP server uses this value as-is.
        QByteArray contentType = QByteArrayLiteral("application/json; charset=utf-8");
        // ETag (including quotes) for the response, empty if the route does not set one.
        QByteArray etag;
    };

    explicit PhotoApi(PhotoModule* module);

    // Route a request whose path has already been separated from its raw query string.
    Result handle(const QByteArray& method, const QString& path,
                  const QString& queryString, const QByteArray& body);

private:
    PhotoModule* m_module;
};

} // namespace morfphoto
