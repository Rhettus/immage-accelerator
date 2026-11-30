/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QStringList>
#include <QJsonArray>
#include <QJsonObject>

namespace morfphoto {

// -----------------------------------------------------------------------------
// SourceManager: SMB sources PUSHED by PhotoHub.
//
// PhotoHub sends {host, share, username, password, hostname}. morfPhoto indexes LOCAL
// paths; the privileged helper mounts the share read-only with CIFS under
// /mnt/photos_<slug>, where slug is derived from the Windows hostname.
//
// One computer = one slug = one mount = one .cred file = one root. Never use a shared
// generic resource (/mnt/photos, smb-photos.cred). The IP is only for connecting to
// the share, never for naming the source.
//
// The password is sent to the helper once through stdin. morfPhoto does not store it.
// Source metadata is kept in /var/lib/morfsystem/morfphoto/sources.json.
// -----------------------------------------------------------------------------
class SourceManager {
public:
    explicit SourceManager(QString serviceName,
                           QString helperPath = QStringLiteral(
                               "/usr/lib/morfsystem/morfphoto/morfphoto-helper"));

    void load();

    // Mount or revalidate a source. hostname is the required canonical identity, not an IP.
    // host is the CIFS target (IP or resolvable name). `writable` allows the source to
    // be qualified by writing `.morfphoto.json` (never photos); false keeps an archive
    // read-only. *out receives the helper report (mountpoint, steps, restart_needed, etc.).
    bool addSource(const QString& host, const QString& share, const QString& username,
                   const QString& password, const QString& hostname, bool writable,
                   QJsonObject* out, QString* error);

    QJsonArray  listSources() const;

    // Check that the helper exists, has permissions, and can run its `probe` verb with
    // real setuid privileges. PhotoHub will not send a password otherwise.
    bool helperReady(QJsonObject* out, QString* error) const;
    QStringList mountpoints() const;

    // Restart systemd through the helper AFTER the HTTP response: the JSON has already
    // been validated and the service must reload it. No-op outside Linux.
    void scheduleServiceRestart() const;

private:
    QString  storePath() const;
    void     save() const;
    static bool isMounted(const QString& mountpoint);

    QString     m_serviceName;
    QString     m_helperPath;
    QJsonArray  m_sources;
};

} // namespace morfphoto
