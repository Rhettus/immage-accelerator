/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QByteArray>
#include <QString>

namespace morfphoto {

// -----------------------------------------------------------------------------
// CSRF protection for write requests (shared service specification).
//
// A browser ALWAYS sends `Origin` for a cross-origin write; non-browser clients
// (PhotoHub, morfMonitor, curl) do not send it and are allowed. A write whose Origin
// does not match the host:port in `Host` came from another site and must be rejected
// (403 cross_origin_forbidden).
// -----------------------------------------------------------------------------

// True for POST, PUT, PATCH, and DELETE.
inline bool isWriteMethod(const QByteArray& method) {
    return method == "POST" || method == "PUT" || method == "PATCH" || method == "DELETE";
}

// True if the write must be rejected. Empty `origin` means no header, indicating a
// non-browser client. The opaque `null` origin (sandboxed iframe, file://) differs
// from Host and is therefore rejected.
inline bool isCrossOriginWrite(const QByteArray& method, const QByteArray& origin,
                               const QByteArray& host) {
    if (!isWriteMethod(method) || origin.trimmed().isEmpty())
        return false;
    QByteArray o = origin.trimmed().toLower();
    const int scheme = o.indexOf("://");
    if (scheme >= 0)
        o = o.mid(scheme + 3);
    return o != host.trimmed().toLower();
}

// Value of a header (case-insensitive) in the header block, or empty if absent.
inline QByteArray headerValue(const QByteArray& headerBlock, const QByteArray& name) {
    const QByteArray prefix = name.toLower() + ":";
    for (const QByteArray& line : headerBlock.split('\n')) {
        const QByteArray l = line.trimmed();
        if (l.toLower().startsWith(prefix))
            return l.mid(prefix.size()).trimmed();
    }
    return {};
}

} // namespace morfphoto
