/*
 * Immage Accelerator
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/Paths.h"

#include <QDir>
#include <QByteArray>

namespace morfphoto {

QString Paths::stateDir(const QString& serviceName) {
    // Under systemd, StateDirectory=morfsystem/<service> creates the directory
    // with the unit's configured owner and mode and exposes it via STATE_DIRECTORY.
    // A colon-separated list is allowed. Use the first path as the main state root.
    const QByteArray env = qgetenv("STATE_DIRECTORY");
    if (!env.isEmpty()) {
        const QString first = QString::fromLocal8Bit(env).split(QLatin1Char(':')).first();
        if (!first.isEmpty()) {
            QDir().mkpath(first);
            return first;
        }
    }

    // Outside systemd, use the platform's state directory. Create it as needed
    // and ensure the current user can write to it.
#if defined(Q_OS_WIN)
    const QString base = qEnvironmentVariable("ProgramData", QStringLiteral("C:/ProgramData"));
    const QString dir  = QDir(base).filePath(QStringLiteral("morfsystem/") + serviceName + QStringLiteral("/state"));
#else
    const QString dir  = QStringLiteral("/var/lib/morfsystem/") + serviceName;
#endif
    QDir().mkpath(dir);
    return dir;
}

QString Paths::overrideConfigFile(const QString& serviceName) {
    return QDir(stateDir(serviceName)).filePath(serviceName + QStringLiteral(".overrides.json"));
}

} // namespace morfphoto
