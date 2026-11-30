/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QByteArray>
#include <QCryptographicHash>

namespace morfphoto {

// -----------------------------------------------------------------------------
// Optional shared API key (`Authorization: Bearer <key>`): without a configured key,
// all requests pass through to preserve compatibility with existing clients.
// -----------------------------------------------------------------------------

// True for API routes, the only protected routes. /healthz, /status, and /modules
// remain open so service monitoring keeps working.
inline bool isApiPath(const QByteArray& path) {
    return path.startsWith("/api/");
}

// True if the `Authorization` header contains the expected key. Compare hashes over
// their full length so response time does not reveal the key or its length.
inline bool isAuthorized(const QByteArray& authorization, const QByteArray& apiKey) {
    if (apiKey.isEmpty())
        return true;
    const QByteArray value = authorization.trimmed();
    if (value.left(7).toLower() != "bearer ")
        return false;
    const QByteArray given = QCryptographicHash::hash(value.mid(7).trimmed(), QCryptographicHash::Sha256);
    const QByteArray expected = QCryptographicHash::hash(apiKey, QCryptographicHash::Sha256);
    char diff = 0;
    for (int i = 0; i < expected.size(); ++i)
        diff |= given.at(i) ^ expected.at(i);
    return diff == 0;
}

} // namespace morfphoto
