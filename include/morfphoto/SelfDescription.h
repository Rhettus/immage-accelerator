/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include "morfbeacon/PresenceConfig.h"

namespace morfphoto {

// -----------------------------------------------------------------------------
// fillAnnouncedDetail: fills the service's announced details in PresenceConfig so
// morfbeacon::describeService can serialize them in /status.
//
// >>> morfSystem services describe themselves to the service network in one way:
// >>>   1. list the API here (method, path, summary);
// >>>   2. only if the service has a web UI, set pc.webUiPath / pc.webUiLabel /
// >>>      pc.webUiDescription (see morfAnalytics and morfMonitor). Leave them unset
// >>>      otherwise; describeService will then emit only `api`, with no phantom `web_ui`.
// >>>   3. call describeService in HttpServer::buildStatusJson (below).
//
// Single source of truth: announced details are defined here. The morfBeacon heartbeat
// remains small and advertises CAPABILITIES, not the API, so Service.cpp does not call
// this function; details appear only in /status.
//
// Inline header: no extra source file or CMake entry is needed.
inline void fillAnnouncedDetail(morfbeacon::PresenceConfig& pc) {
    // Public API of Immage Accelerator. Standard service routes (/status, /healthz, /modules)
    // are omitted because monitoring clients already know them from the protocol.
    pc.apiBasePath = QStringLiteral("/api/v1");
    pc.api = {
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos"),          QStringLiteral("paginated and filtered list")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/{id}"),     QStringLiteral("file details")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/summary"),  QStringLiteral("global counts")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/dataset"),  QStringLiteral("compact export for analysis")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/cameras"),  QStringLiteral("distinct cameras")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/lenses"),   QStringLiteral("distinct lenses")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/focals"),   QStringLiteral("distinct raw focal lengths")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/photos/years"),    QStringLiteral("years and counts")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/library"),         QStringLiteral("combined EXIF + XMP, filters (xmp.enabled)")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/library/changes"), QStringLiteral("catalog delta after a cursor (after_seq, after_id, limit)")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/library/facets"),  QStringLiteral("filterable values and counts")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/library/{id}"),    QStringLiteral("complete photo details")},
        {QStringLiteral("POST"),   QStringLiteral("/api/v1/index"),           QStringLiteral("trigger an async indexing pass")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/index/status"),    QStringLiteral("indexing status")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/roots"),           QStringLiteral("allowed roots (read-only)")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/folders"),         QStringLiteral("monitored selections")},
        {QStringLiteral("POST"),   QStringLiteral("/api/v1/folders"),         QStringLiteral("register a selection (under a root)")},
        {QStringLiteral("PATCH"),  QStringLiteral("/api/v1/folders/{id}"),    QStringLiteral("enable / disable")},
        {QStringLiteral("DELETE"), QStringLiteral("/api/v1/folders/{id}"),    QStringLiteral("soft removal (history retained)")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/sources"),         QStringLiteral("pushed SMB sources")},
        {QStringLiteral("GET"),    QStringLiteral("/api/v1/sources/ready"),   QStringLiteral("privileged helper, startable")},
        {QStringLiteral("POST"),   QStringLiteral("/api/v1/sources"),         QStringLiteral("mount a share under /mnt/photos_<hostname>")},
    };
}

} // namespace morfphoto
