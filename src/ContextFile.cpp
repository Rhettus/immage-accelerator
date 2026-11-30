/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/ContextFile.h"

#include <QDir>
#include <QFileInfo>
#include <QSaveFile>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

namespace morfphoto {
namespace ContextFile {

// Format version that morfPhoto WRITES and fully understands. A higher `schema` is
// read on a best-effort basis (reported as future_schema); a missing `schema` makes
// the file invalid.
namespace {
constexpr int kCurrentSchema = 2;

// Read an optional string: empty QVariant when absent or empty (=> NULL in the database).
QVariant optString(const QJsonObject& o, const QString& key) {
    if (!o.contains(key))
        return {};
    const QString s = o.value(key).toString().trimmed();
    return s.isEmpty() ? QVariant() : QVariant(s);
}
} // namespace

QString fileName() { return QStringLiteral(".morfphoto.json"); }

QStringList knownContexts() {
    // Order defined by the morfphoto-context/2 contract (7 values).
    return {QStringLiteral("LIBRE"), QStringLiteral("DECOUVERTE"), QStringLiteral("EVENEMENT"),
            QStringLiteral("SPECTACLE"), QStringLiteral("MISSION"), QStringLiteral("SPECIALISEE"),
            QStringLiteral("INCONNU")};
}

QStringList knownSubjects() {
    // Order defined by the morfphoto-context/2 contract (6 values).
    return {QStringLiteral("GENERAL"), QStringLiteral("PERSONNES"), QStringLiteral("ANIMAUX"),
            QStringLiteral("PAYSAGE"), QStringLiteral("ARCHITECTURE"), QStringLiteral("DETAIL")};
}

bool isKnownContext(const QString& value) { return knownContexts().contains(value); }
bool isKnownSubject(const QString& value) { return knownSubjects().contains(value); }

FolderContext parse(const QByteArray& bytes) {
    FolderContext fc;

    QJsonParseError perr{};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &perr);
    if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
        fc.status = QStringLiteral("invalid");
        fc.error  = perr.error != QJsonParseError::NoError
            ? QStringLiteral("unreadable JSON: %1").arg(perr.errorString())
            : QStringLiteral("JSON: expected an object at the root");
        return fc;
    }
    const QJsonObject o = doc.object();

    // schema: required. Missing or non-integer => invalid (do not guess the version).
    if (!o.contains(QStringLiteral("schema")) || !o.value(QStringLiteral("schema")).isDouble()) {
        fc.status = QStringLiteral("invalid");
        fc.error  = QStringLiteral("missing or non-integer `schema` field");
        return fc;
    }
    fc.schema = o.value(QStringLiteral("schema")).toInt();
    if (fc.schema > kCurrentSchema)
        fc.warnings << QStringLiteral("future_schema");   // read on a best-effort basis; never blocks indexing

    // context: required for a present file. The value is normalized (trim + uppercase);
    // if it is outside the vocabulary, it is PRESERVED as-is and reported (never converted).
    const QString ctxRaw = o.value(QStringLiteral("context")).toString().trimmed();
    if (ctxRaw.isEmpty()) {
        fc.status = QStringLiteral("invalid");
        fc.error  = QStringLiteral("missing `context` field (required)");
        return fc;
    }
    const QString ctx = ctxRaw.toUpper();
    fc.context = ctx;
    if (!isKnownContext(ctx))
        fc.warnings << QStringLiteral("context_unknown");

    // subject: required for schema >= 2 (the two fundamental context dimensions).
    const QString subjRaw = o.value(QStringLiteral("subject")).toString().trimmed();
    if (subjRaw.isEmpty()) {
        if (fc.schema >= 2) {
            fc.status = QStringLiteral("invalid");
            fc.error  = QStringLiteral("missing `subject` field (required in schema 2)");
            return fc;
        }
        // Tolerate a possible earlier format: leave subject null and report it.
        fc.warnings << QStringLiteral("subject_missing");
    } else {
        const QString subj = subjRaw.toUpper();
        fc.subject = subj;
        if (!isKnownSubject(subj))
            fc.warnings << QStringLiteral("subject_unknown");
    }

    fc.motif       = optString(o, QStringLiteral("motif"));
    fc.description = optString(o, QStringLiteral("description"));
    fc.created     = optString(o, QStringLiteral("created"));
    fc.updated     = optString(o, QStringLiteral("updated"));

    fc.status = QStringLiteral("ok");
    return fc;
}

QByteArray serialize(const QString& context, const QString& subject,
                     const QVariant& motif, const QVariant& description,
                     const QVariant& created, const QVariant& updated) {
    QJsonObject o;
    o[QStringLiteral("schema")]  = kCurrentSchema;
    o[QStringLiteral("context")] = context;
    o[QStringLiteral("subject")] = subject;
    if (!motif.isNull() && !motif.toString().isEmpty())
        o[QStringLiteral("motif")] = motif.toString();
    if (!description.isNull() && !description.toString().isEmpty())
        o[QStringLiteral("description")] = description.toString();
    if (!created.isNull() && !created.toString().isEmpty())
        o[QStringLiteral("created")] = created.toString();
    if (!updated.isNull() && !updated.toString().isEmpty())
        o[QStringLiteral("updated")] = updated.toString();
    return QJsonDocument(o).toJson(QJsonDocument::Indented);
}

bool write(const QString& directory, const QByteArray& bytes, QString* error) {
    const QString path = QDir(directory).filePath(fileName());
    QSaveFile f(path);                 // atomic write: temporary file + rename
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("cannot open: %1").arg(f.errorString());
        return false;
    }
    if (f.write(bytes) != bytes.size()) {
        if (error) *error = QStringLiteral("partial write: %1").arg(f.errorString());
        f.cancelWriting();
        return false;
    }
    if (!f.commit()) {
        if (error) *error = QStringLiteral("validation failed: %1").arg(f.errorString());
        return false;
    }
    return true;
}

bool remove(const QString& directory, QString* error) {
    const QString path = QDir(directory).filePath(fileName());
    QFileInfo fi(path);
    if (!fi.exists())
        return true;                   // already absent: idempotent
    if (!QFile::remove(path)) {
        if (error) *error = QStringLiteral("cannot remove: %1").arg(path);
        return false;
    }
    return true;
}

} // namespace ContextFile
} // namespace morfphoto
