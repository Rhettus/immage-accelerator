/*
 * Immage Accelerator
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/ModuleFactory.h"
#include "morfphoto/IModule.h"
#include "morfphoto/PhotoModule.h"     // Photo library module

namespace morfphoto {
namespace ModuleFactory {

// -----------------------------------------------------------------------------
// To add a module, implement IModule, add a create() branch that reads
// def.params, and register its name in knownTypes().
// -----------------------------------------------------------------------------

IModule* create(const ModuleDef& def, QString* error, QObject* parent) {
    const QString type = def.type.toLower();

    // The photo module maintains the library index.
    if (type == QLatin1String("photo")) {
        return new PhotoModule(def.id, def.params, parent);
    }

    if (error)
        *error = QStringLiteral("unknown module type: '%1'").arg(def.type);
    return nullptr;
}

QStringList knownTypes() {
    return { QStringLiteral("photo") };
}

} // namespace ModuleFactory
} // namespace morfphoto
