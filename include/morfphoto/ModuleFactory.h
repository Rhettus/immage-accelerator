/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QStringList>
#include "morfphoto/ServiceConfig.h"

class QObject;

namespace morfphoto {

class IModule;

// -----------------------------------------------------------------------------
// ModuleFactory: creates an IModule from a declaration (ModuleDef).
//
// Compile-time extension point. To add a module, implement an IModule subclass, add a
// branch to create(), and list its name in knownTypes(). No other changes are needed.
// -----------------------------------------------------------------------------
namespace ModuleFactory {

// Create the module described by `def`. Returns nullptr for an unknown or invalid type;
// optionally sets `error` in that case.
IModule* create(const ModuleDef& def, QString* error = nullptr, QObject* parent = nullptr);

// Known module types (e.g. {"photo"}).
QStringList knownTypes();

} // namespace ModuleFactory

} // namespace morfphoto
