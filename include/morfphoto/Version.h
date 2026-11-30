/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>

namespace morfphoto {

// Version injected by CMake from the VERSION file.
#ifndef MORFPHOTO_VERSION
#  define MORFPHOTO_VERSION "dev"
#endif

inline QString version() { return QStringLiteral(MORFPHOTO_VERSION); }

// Exposed HTTP/JSON protocol version (increment if the API changes).
inline constexpr const char* kProtocol = "morfphoto/1";

} // namespace morfphoto
