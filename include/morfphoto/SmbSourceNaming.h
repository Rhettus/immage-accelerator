/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QRegularExpression>
#include <QString>

namespace morfphoto {

// WARNING: a bare `$` also matches a final newline in Qt/PCRE. The checks below use
// anchoredPattern() for strict start/end matching, so a slug, host, or mount path sent
// to the root helper cannot contain a trailing newline.

// -----------------------------------------------------------------------------
// Canonical identity for an SMB source pushed by PhotoHub.
//
// A source computer has one hostname, slug, Windows share, mount point, credentials
// file, and morfPhoto root. Derive the slug from the Windows hostname
// (ASUS-DEV -> asus-dev), never from the IP: the IP can change, but the computer
// name is its identity.
//
// Convention (same in the privileged helper and service):
//   /mnt/photos_<slug>
//   /etc/morfsystem/smb-photos-<slug>.cred
// Legacy mounts /mnt/photos and /mnt/photos-<host> are not migrated automatically;
// this convention applies to new configurations.
// -----------------------------------------------------------------------------

inline QString hostnameSlug(const QString& raw) {
    QString s = raw.trimmed().toLower();
    s.replace(QRegularExpression(QStringLiteral("[^a-z0-9._-]")), QStringLiteral("-"));
    while (s.startsWith(QLatin1Char('-')) || s.startsWith(QLatin1Char('.')))
        s.remove(0, 1);
    while (s.endsWith(QLatin1Char('-')) || s.endsWith(QLatin1Char('.')))
        s.chop(1);
    return s;
}

inline bool isValidSourceSlug(const QString& slug) {
    static const QRegularExpression re(QRegularExpression::anchoredPattern(
        QStringLiteral("[a-z0-9][a-z0-9._-]*")));
    return re.match(slug).hasMatch();
}

inline bool looksLikeIpv4(const QString& raw) {
    static const QRegularExpression re(
        QRegularExpression::anchoredPattern(QStringLiteral("\\d{1,3}(?:\\.\\d{1,3}){3}")));
    return re.match(raw.trimmed()).hasMatch();
}

inline QString mountpointForSlug(const QString& slug) {
    return QStringLiteral("/mnt/photos_%1").arg(slug);
}

inline QString credentialsPathForSlug(const QString& slug) {
    return QStringLiteral("/etc/morfsystem/smb-photos-%1.cred").arg(slug);
}

inline bool isManagedMountpoint(const QString& path) {
    // New (underscore) AND legacy (hyphen) mount points: the helper can unmount a legacy
    // path but no longer creates one.
    static const QRegularExpression re(
        QRegularExpression::anchoredPattern(QStringLiteral("/mnt/photos[_-][a-z0-9][a-z0-9._-]*")));
    return re.match(path).hasMatch();
}

inline bool isNewConventionMountpoint(const QString& path) {
    static const QRegularExpression re(
        QRegularExpression::anchoredPattern(QStringLiteral("/mnt/photos_[a-z0-9][a-z0-9._-]*")));
    return re.match(path).hasMatch();
}

} // namespace morfphoto
