/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QVector>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonValue>
#include <QtGlobal>

namespace morfphoto {

// -----------------------------------------------------------------------------
// ModuleDef: declaration of one module to activate (read from JSON config).
//   type   : factory identifier ("photo", ...) -> ModuleFactory
//   id     : unique identifier within the service
//   params : free-form JSON object specific to the type (your domain parameters)
// -----------------------------------------------------------------------------
struct ModuleDef {
    QString     id;
    QString     type;
    QJsonObject params;
};

// -----------------------------------------------------------------------------
// ServiceConfig: complete service configuration, loaded from a JSON file
// (see config/morfphoto.example.json).
//
// Service-wide settings.
// -----------------------------------------------------------------------------
struct ServiceConfig {
    QString appName    = QStringLiteral("morfPhoto");
    QString instanceId;                              // default = appName@hostname

    // Reserved port for morfPhoto in the service block (8787-8799), recorded in
    // `ports.allocations` in morfTools/ecosystem.json. This is the COMPILED default,
    // used when no configuration file is found.
    quint16 httpPort    = 8793;                      // 0 => no HTTP server
    QString bindAddress = QStringLiteral("0.0.0.0");

    // Bearer API key required for /api/; empty means no authentication.
    // The MORFPHOTO_API_KEY environment variable takes precedence (see HttpServer).
    QString apiKey;

    // LAN presence announcement through morfBeacon.
    bool    beaconEnabled    = true;
    quint16 beaconUdpPort    = 45454;                // morfSystem network port
    int     beaconIntervalMs = 15000;

    // Modules to activate.
    QVector<ModuleDef> modules;

    static ServiceConfig fromJson(const QJsonObject& root) {
        ServiceConfig c;
        if (root.contains("app_name"))     c.appName     = root.value("app_name").toString(c.appName);
        if (root.contains("instance_id"))  c.instanceId  = root.value("instance_id").toString();
        if (root.contains("http_port"))    c.httpPort    = static_cast<quint16>(root.value("http_port").toInt(c.httpPort));
        if (root.contains("bind_address")) c.bindAddress = root.value("bind_address").toString(c.bindAddress);
        if (root.contains("api_key"))      c.apiKey      = root.value("api_key").toString();

        const QJsonObject beacon = root.value("beacon").toObject();
        if (beacon.contains("enabled"))     c.beaconEnabled    = beacon.value("enabled").toBool(c.beaconEnabled);
        if (beacon.contains("udp_port"))    c.beaconUdpPort    = static_cast<quint16>(beacon.value("udp_port").toInt(c.beaconUdpPort));
        if (beacon.contains("interval_ms")) c.beaconIntervalMs = beacon.value("interval_ms").toInt(c.beaconIntervalMs);

        const QJsonArray modules = root.value("modules").toArray();
        for (const QJsonValue& v : modules) {
            const QJsonObject o = v.toObject();
            const QString type = o.value("type").toString();
            if (type.isEmpty())
                continue;
            ModuleDef d;
            d.type   = type;
            d.id     = o.value("id").toString(type);
            d.params = o;
            c.modules.push_back(d);
        }
        return c;
    }
};

} // namespace morfphoto
