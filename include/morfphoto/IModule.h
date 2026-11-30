/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QObject>
#include <QString>
#include <QJsonObject>

namespace morfphoto {

// -----------------------------------------------------------------------------
// IModule: the service extension point. This is where domain behavior lives.
//
// A module is a pluggable service unit: a sensor (as in morfSensor), a notification
// destination (as in morfNotify), a collection task, etc. Each module:
//   - has a unique id() and a type() (factory identifier);
//   - starts and stops cleanly (start / stop);
//   - exposes its current JSON state through statusJson(), aggregated at /modules;
//   - signals updates (updated) so observers can react if needed.
//
// To add a module, subclass IModule and register it in ModuleFactory. See
// PhotoModule for the reference implementation.
// -----------------------------------------------------------------------------
class IModule : public QObject {
    Q_OBJECT
public:
    IModule(QString id, QString type, QObject* parent = nullptr)
        : QObject(parent), m_id(std::move(id)), m_type(std::move(type)) {}
    ~IModule() override = default;

    QString id() const   { return m_id; }
    QString type() const { return m_type; }

    // Start the module. Returns false if initialization fails immediately. A module may
    // also start in a pending state and become operational later.
    virtual bool start() = 0;

    // Stop cleanly (close files and sockets, stop timers).
    virtual void stop() = 0;

    // Current module state, exposed through the HTTP API (/modules). Always present,
    // even before any activity. The format is domain-specific.
    virtual QJsonObject statusJson() const = 0;

    // Current module activity, following the generic `activity/1` contract
    // (morfSystem/docs/CONTRAT-ACTIVITE.md). A module doing identifiable or long-running
    // work (indexing, collection, compilation, etc.) returns an object describing the
    // work: { type, state, started_at, current, total, progress_percent, detail }.
    // No active work returns an empty object (the default). Exposed optionally in
    // /status (never in the beacon heartbeat) and read live by morfMonitor.
    virtual QJsonObject activityJson() const { return {}; }

signals:
    // Emitted when module state changes (optional for observers to use).
    void updated(const QString& id);

private:
    QString m_id;
    QString m_type;
};

} // namespace morfphoto
