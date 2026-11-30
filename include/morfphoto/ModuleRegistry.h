/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QObject>
#include <QVector>
#include <QJsonObject>
#include <QJsonArray>
#include "morfbeacon/IMetricsProvider.h"

namespace morfphoto {

class IModule;

// -----------------------------------------------------------------------------
// ModuleRegistry: collection of active modules and aggregation point.
//
// - owns the IModule objects (and becomes their Qt parent);
// - starts and stops all modules;
// - builds the JSON view served by /modules;
// - implements morfbeacon::IMetricsProvider, so /status and the heartbeat can expose
//   a summary (extend it to suit your domain).
// -----------------------------------------------------------------------------
class ModuleRegistry : public QObject, public morfbeacon::IMetricsProvider {
    Q_OBJECT
public:
    explicit ModuleRegistry(QObject* parent = nullptr);
    ~ModuleRegistry() override;

    void add(IModule* module);                       // the registry takes ownership
    void startAll();
    void stopAll();
    int  count() const;

    QJsonArray  modulesJson() const;                 // [ {id,type,status}, ... ]
    QJsonObject moduleJson(const QString& id, bool* found) const;

    // First module of a given type, or nullptr. Used by the HTTP server to access the
    // domain module (e.g. `photo`) behind its /api routes.
    IModule* firstOfType(const QString& type) const;

    // --- morfbeacon::IMetricsProvider ------------------------------------
    QJsonObject metrics() const override;            // summary for /status
    QString     state() const override;              // ok | warning | starting

    // Aggregated CURRENT activity (`activity/1` contract): the first module that reports
    // activity. Empty when no module is working. Exposed in /status and read by
    // morfMonitor. See IModule::activityJson().
    QJsonObject activity() const;

signals:
    void updated(const QString& id);

private:
    QVector<IModule*> m_modules;
};

} // namespace morfphoto
