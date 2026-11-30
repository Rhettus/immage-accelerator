/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QByteArray>
#include <QString>
#include <QStringList>

#include "morfphoto/PhotoTypes.h"

// -----------------------------------------------------------------------------
// ContextFile: reads, validates, and writes the `.morfphoto.json` file
// (morfphoto-context/2 contract). This is the DISK layer for context, separate from
// its SQLite projection (PhotoRepository).
//
// Authority: the on-disk file is the source of truth; morfPhoto is its ONLY writer.
// The parser is TOLERANT: it never throws, and missing or invalid JSON never blocks
// indexing. Out-of-vocabulary `context` or `subject` values are preserved as-is and
// reported in `warnings`; they are never converted.
//
// The two dimensions are INDEPENDENT; there is no restrictive matrix: any `subject`
// is valid with any `context`.
// -----------------------------------------------------------------------------
namespace morfphoto {
namespace ContextFile {

// Name of the file stored in each photo directory.
QString fileName();

// FROZEN vocabularies from the V2 contract (uppercase).
QStringList knownContexts();   // LIBRE, DECOUVERTE, EVENEMENT, SPECTACLE, MISSION, SPECIALISEE, INCONNU
QStringList knownSubjects();   // GENERAL, PERSONNES, ANIMAUX, PAYSAGE, ARCHITECTURE, DETAIL
bool isKnownContext(const QString& value);
bool isKnownSubject(const QString& value);

// Parse the raw bytes of a `.morfphoto.json` file into a FolderContext. NEVER throws.
// `status` is "ok" or "invalid"; `warnings` contains non-blocking notices; `error`
// describes the cause when status is "invalid". The caller supplies `directory` and
// `sourceMtime` because it knows the actual path and observed modification time.
FolderContext parse(const QByteArray& bytes);

// Serialize a QUALIFIED context (schema 2) as indented JSON. `context` and `subject`
// are required by the V2 contract. motif/description/created/updated are included only
// when provided (non-empty QVariant).
QByteArray serialize(const QString& context, const QString& subject,
                     const QVariant& motif, const QVariant& description,
                     const QVariant& created, const QVariant& updated);

// Atomically write `bytes` to `<directory>/.morfphoto.json` (QSaveFile writes to a
// temporary file, then renames it; this works across platforms). Returns false and sets
// *error if writing fails (missing directory, permissions, etc.).
bool write(const QString& directory, const QByteArray& bytes, QString* error);

// Remove `<directory>/.morfphoto.json`. Returns true if removed or already absent;
// returns false and sets *error if removal fails while the file exists.
bool remove(const QString& directory, QString* error);

} // namespace ContextFile
} // namespace morfphoto
