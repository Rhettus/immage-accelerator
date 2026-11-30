/*
 * Immage Accelerator
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "morfphoto/PhotoApi.h"
#include "morfphoto/PhotoModule.h"

#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>
#include <QUrlQuery>
#include <QStringList>
#include <QDate>

namespace morfphoto {

namespace {

constexpr int kDefaultPageSize = 50;
constexpr int kMaxPageSize     = 500;
constexpr int kDefaultChangesLimit = 500;   // Default page size for /library/changes
constexpr int kMaxChangesLimit     = 1000;

QByteArray toBytes(const QJsonObject& o) {
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}
QByteArray toBytes(const QJsonArray& a) {
    return QJsonDocument(a).toJson(QJsonDocument::Compact);
}

PhotoApi::Result ok(const QJsonObject& o)  { return {200, toBytes(o)}; }
PhotoApi::Result items(const QJsonArray& a) {
    QJsonObject o; o["items"] = a; return {200, toBytes(o)};
}
PhotoApi::Result error(int code, const QString& err, const QString& detail = {}) {
    QJsonObject o; o["error"] = err; o["detail"] = detail;
    return {code, toBytes(o)};
}

// Parse a positive query parameter, using the default if omitted or -1 if invalid.
int positiveIntParam(const QUrlQuery& q, const QString& key, int fallback) {
    if (!q.hasQueryItem(key))
        return fallback;
    bool ok = false;
    const int n = q.queryItemValue(key).toInt(&ok);
    return (ok && n >= 1) ? n : -1;
}

// Parse GET /api/v1/library filters. Return false and set *detail on invalid input.
bool parseLibraryFilter(const QUrlQuery& query, LibraryFilter* f, QString* detail) {
    auto list = [&query](const char* key) {
        return query.allQueryItemValues(QLatin1String(key), QUrl::FullyDecoded);
    };
    auto text = [&query](const char* key) {
        return query.queryItemValue(QLatin1String(key), QUrl::FullyDecoded);
    };
    auto flag = [&text](const char* key) {
        return text(key) == QLatin1String("true") || text(key) == QLatin1String("1");
    };
    auto boundedInt = [&text, detail](const char* key, int max, int* out) {
        if (text(key).isEmpty())
            return true;
        bool ok = false;
        *out = text(key).toInt(&ok);
        if (ok && *out >= 0 && *out <= max)
            return true;
        *detail = QStringLiteral("`%1` must be between 0 and %2").arg(QLatin1String(key)).arg(max);
        return false;
    };
    if (!boundedInt("min_rating", 5, &f->minRating) || !boundedInt("labels", 31, &f->labels))
        return false;

    f->rejected = text("rejected");
    f->edited = text("edited");
    if (!QStringList{"", "all", "hide", "only"}.contains(f->rejected)) {
        *detail = QStringLiteral("`rejected`: all, hide, or only");
        return false;
    }
    if (!QStringList{"", "all", "edited", "unedited"}.contains(f->edited)) {
        *detail = QStringLiteral("`edited`: all, edited, or unedited");
        return false;
    }
    f->takenFrom = text("taken_from");
    f->takenTo = text("taken_to");
    for (const QString& date : {f->takenFrom, f->takenTo}) {
        if (!date.isEmpty() && !QDate::fromString(date, QStringLiteral("yyyy-MM-dd")).isValid()) {
            *detail = QStringLiteral("expected date in YYYY-MM-DD format: %1").arg(date);
            return false;
        }
    }
    f->unlabeled = flag("unlabeled");
    f->recursive = flag("recursive");
    f->kinds = list("kind");
    f->cameras = list("camera");
    f->bodies = list("body");
    f->lenses = list("lens");
    f->keywords = list("keyword");
    f->iso = list("iso");
    f->aperture = list("aperture");
    f->focal = list("focal");
    f->shutter = list("shutter");
    f->filename = text("filename");
    f->folderPath = text("folder_path");
    while (f->folderPath.size() > 1 && f->folderPath.endsWith(QLatin1Char('/')))
        f->folderPath.chop(1);
    return true;
}

} // namespace

PhotoApi::PhotoApi(PhotoModule* module) : m_module(module) {}

PhotoApi::Result PhotoApi::handle(const QByteArray& method, const QString& path,
                                  const QString& queryString, const QByteArray& body) {
    if (!m_module)
        return error(503, QStringLiteral("unavailable"), QStringLiteral("photo module is unavailable"));

    QString sub = path;
    if (sub.endsWith('/'))
        sub.chop(1);
    if (!sub.startsWith(QLatin1String("/api/v1")))
        return error(404, QStringLiteral("not_found"), path);
    sub = sub.mid(QStringLiteral("/api/v1").size());
    const QStringList seg = sub.split('/', Qt::SkipEmptyParts);
    const QUrlQuery query(queryString);

    // ---- /library routes combine EXIF and XMP from the database ----
    if (!seg.isEmpty() && seg[0] == QLatin1String("library")) {
        if (!m_module->libraryEnabled())
            return error(404, QStringLiteral("library_disabled"), QStringLiteral("enable xmp.enabled"));
        if (method != "GET")
            return error(405, QStringLiteral("method_not_allowed"));
        if (seg.size() == 2 && seg[1] == QLatin1String("subfolders")) {
            QString folder = query.queryItemValue(QStringLiteral("folder_path"), QUrl::FullyDecoded);
            while (folder.size() > 1 && folder.endsWith(QLatin1Char('/')))
                folder.chop(1);
            if (!folder.startsWith(QLatin1Char('/')))
                return error(400, QStringLiteral("invalid_folder_path"));
            const QJsonObject result = m_module->librarySubfolders(folder);
            return result.isEmpty() ? error(503, QStringLiteral("catalog_unavailable")) : ok(result);
        }
        // Catalog change feed for local mirrors.
        if (seg.size() == 2 && seg[1] == QLatin1String("changes")) {
            auto intParam = [&query](const QString& key, qint64 fallback, qint64 minimum, qint64* out) {
                if (!query.hasQueryItem(key)) { *out = fallback; return true; }
                bool okN = false;
                const qint64 n = query.queryItemValue(key).toLongLong(&okN);
                if (!okN || n < minimum) return false;
                *out = n;
                return true;
            };
            qint64 afterSeq = 0, afterId = 0, limit = kDefaultChangesLimit;
            if (!intParam(QStringLiteral("after_seq"), 0, 0, &afterSeq)
                || !intParam(QStringLiteral("after_id"), 0, 0, &afterId)
                || !intParam(QStringLiteral("limit"), kDefaultChangesLimit, 1, &limit))
                return error(400, QStringLiteral("bad_request"),
                             QStringLiteral("invalid after_seq/after_id/limit"));
            limit = qMin<qint64>(limit, kMaxChangesLimit);
            const QJsonObject feed = m_module->libraryChanges(afterSeq, afterId, static_cast<int>(limit));
            if (feed.isEmpty())
                return error(503, QStringLiteral("catalog_unavailable"));
            Result res = ok(feed);
            res.etag = "\"chg-" + feed.value(QStringLiteral("catalog_id")).toString().toLatin1() + "-"
                       + QByteArray::number(feed.value(QStringLiteral("high_water")).toInteger()) + "\"";
            return res;
        }
        if (seg.size() == 2 && seg[1] != QLatin1String("facets")) {
            bool okId = false;
            const int id = seg[1].toInt(&okId);
            bool found = false;
            const QJsonObject photo = okId ? m_module->libraryPhoto(id, &found) : QJsonObject();
            if (!found)
                return error(404, QStringLiteral("not_found"), path);
            return ok(photo);
        }
        if (seg.size() > 2)
            return error(404, QStringLiteral("not_found"), path);
        if (seg.size() == 1 && query.hasQueryItem(QStringLiteral("ids"))) {
            const QString rawIds = query.queryItemValue(QStringLiteral("ids"), QUrl::FullyDecoded).trimmed();
            if (rawIds.isEmpty())
                return items(QJsonArray{});
            const QStringList parts = rawIds.split(QLatin1Char(','));
            if (parts.size() > kMaxPageSize)
                return error(400, QStringLiteral("bad_request"), QStringLiteral("invalid ids"));
            QVector<int> ids;
            ids.reserve(parts.size());
            for (const QString& part : parts) {
                bool okId = false;
                const int id = part.trimmed().toInt(&okId);
                if (!okId || id < 1)
                    return error(400, QStringLiteral("bad_request"), QStringLiteral("invalid ids"));
                ids.append(id);
            }
            const QString rawParam = query.queryItemValue(QStringLiteral("raw"));
            const bool withRaw = rawParam == QLatin1String("true") || rawParam == QLatin1String("1");
            return items(m_module->libraryPhotos(ids, withRaw));
        }
        LibraryFilter filter;
        QString detail;
        if (!parseLibraryFilter(query, &filter, &detail))
            return error(400, QStringLiteral("bad_request"), detail);
        if (seg.size() == 2)
            return ok(m_module->libraryFacets(filter));
        const int page = positiveIntParam(query, QStringLiteral("page"), 1);
        const int pageSize = positiveIntParam(query, QStringLiteral("page_size"), kDefaultPageSize);
        if (page < 0 || pageSize < 0)
            return error(400, QStringLiteral("bad_request"), QStringLiteral("invalid page/page_size"));
        const QString cursor = query.queryItemValue(QStringLiteral("cursor"), QUrl::FullyDecoded).trimmed();
        const QString skipTotalParam = query.queryItemValue(QStringLiteral("skip_total"));
        const bool skipTotal = skipTotalParam == QLatin1String("true") || skipTotalParam == QLatin1String("1");
        bool cursorValid = true;
        const QByteArray payload = m_module->libraryListJson(filter, page, qMin(pageSize, kMaxPageSize),
                                                             cursor, &cursorValid, skipTotal);
        if (!cursorValid)
            return error(400, QStringLiteral("bad_request"), QStringLiteral("invalid cursor"));
        return {200, payload};
    }

    // ---- /photos... ----
    if (!seg.isEmpty() && seg[0] == QLatin1String("photos")) {
        if (method != "GET")
            return error(405, QStringLiteral("method_not_allowed"));
        if (seg.size() == 1) {
            // Sample `count` paths across the whole day for the qualification preview.
            // Deduplicate by stem to avoid returning both RAW and JPEG for one capture.
            // The first page alone often contains only one scene.
            if (query.hasQueryItem(QStringLiteral("sample"))) {
                const QString dir = query.queryItemValue(QStringLiteral("directory"), QUrl::FullyDecoded);
                if (dir.isEmpty())
                    return error(400, QStringLiteral("bad_request"),
                                 QStringLiteral("`sample` requiert `directory`"));
                bool okN = false;
                int n = query.queryItemValue(QStringLiteral("sample")).toInt(&okN);
                if (!okN || n < 1)
                    return error(400, QStringLiteral("bad_request"),
                                 QStringLiteral("`sample` must be a positive integer"));
                n = qMin(n, 100);
                QJsonArray arr;
                for (const QString& p : m_module->directorySample(dir, n))
                    arr.append(QJsonObject{{QStringLiteral("path"), p}});
                return items(arr);
            }
            // Paginated, filtered list.
            const int page = positiveIntParam(query, QStringLiteral("page"), 1);
            int pageSize   = positiveIntParam(query, QStringLiteral("page_size"), kDefaultPageSize);
            if (page < 0 || pageSize < 0)
                return error(400, QStringLiteral("bad_request"), QStringLiteral("invalid page/page_size"));
            pageSize = qMin(pageSize, kMaxPageSize);
            static const QStringList kFilters =
                {"year", "camera", "lens", "type", "folder", "directory", "state"};
            QVariantMap filters;
            for (const QString& key : kFilters) {
                if (!query.hasQueryItem(key))
                    continue;
                // QUrlQuery preserves encoded slashes by default. Decode the entire value
                // to recover the directory path.
                const QString v = (key == QLatin1String("directory"))
                    ? query.queryItemValue(key, QUrl::FullyDecoded)
                    : query.queryItemValue(key);
                if (key == QLatin1String("year") || key == QLatin1String("folder")) {
                    bool okInt = false;
                    const int n = v.toInt(&okInt);
                    if (!okInt)
                        return error(400, QStringLiteral("bad_request"),
                                     QStringLiteral("expected integer value: %1").arg(key));
                    filters[key] = n;
                } else {
                    filters[key] = v;
                }
            }
            return ok(m_module->listPhotos(filters, page, pageSize));
        }
        const QString& what = seg[1];
        if (what == QLatin1String("summary")) return ok(m_module->summary());
        if (what == QLatin1String("dataset")) return ok(m_module->photoDataset());
        if (what == QLatin1String("cameras")) return items(m_module->cameras());
        if (what == QLatin1String("lenses"))  return items(m_module->lenses());
        if (what == QLatin1String("focals"))  return items(m_module->focals());
        if (what == QLatin1String("years"))   return items(m_module->years());
        bool okId = false;
        const int id = what.toInt(&okId);
        if (!okId)
            return error(404, QStringLiteral("not_found"), path);
        bool found = false;
        const QJsonObject photo = m_module->getPhoto(id, &found);
        if (!found)
            return error(404, QStringLiteral("not_found"), QStringLiteral("photo %1 not found").arg(id));
        return ok(photo);
    }

    // ---- /contexts lists directories and their context for PhotoHub ----
    if (!seg.isEmpty() && seg[0] == QLatin1String("contexts")) {
        if (seg.size() != 1)
            return error(404, QStringLiteral("not_found"), path);
        if (method != "GET")
            return error(405, QStringLiteral("method_not_allowed"));
        QString status;
        if (query.hasQueryItem(QStringLiteral("status"))) {
            status = query.queryItemValue(QStringLiteral("status"));
            static const QStringList kStates = {"qualified", "unqualified", "invalid"};
            if (!kStates.contains(status))
                return error(400, QStringLiteral("bad_request"),
                             QStringLiteral("unknown status (qualified|unqualified|invalid): %1").arg(status));
        }
        return items(m_module->listContexts(status));
    }

    // ---- /context reads, writes, or removes one directory's context ----
    // GET ?directory=... returns the context or { status: "unqualified" }.
    // PUT {directory, context, subject, motif?, description?} writes .morfphoto.json.
    // The v2 contract requires both context and subject. The service owns writes.
    // DELETE ?directory=... removes the file and marks the folder unqualified.
    if (!seg.isEmpty() && seg[0] == QLatin1String("context")) {
        if (seg.size() != 1)
            return error(404, QStringLiteral("not_found"), path);

        if (method == "GET") {
            // Fully decode the value because QUrlQuery leaves encoded slashes as %2F.
            const QString directory = query.queryItemValue(QStringLiteral("directory"), QUrl::FullyDecoded);
            if (directory.isEmpty())
                return error(400, QStringLiteral("bad_request"), QStringLiteral("`directory` is required"));
            return ok(m_module->getContext(directory));
        }
        if (method == "PUT") {
            const QJsonObject in = QJsonDocument::fromJson(body).object();
            const QString directory = in.value(QStringLiteral("directory")).toString();
            const QString context   = in.value(QStringLiteral("context")).toString();
            const QString subject   = in.value(QStringLiteral("subject")).toString();
            if (directory.isEmpty())
                return error(400, QStringLiteral("bad_request"), QStringLiteral("`directory` is required"));
            if (context.isEmpty() || subject.isEmpty())
                return error(400, QStringLiteral("bad_request"),
                             QStringLiteral("`context` and `subject` are required (V2 contract)"));
            const QVariant motif = in.contains(QStringLiteral("motif"))
                ? QVariant(in.value(QStringLiteral("motif")).toString()) : QVariant();
            const QVariant description = in.contains(QStringLiteral("description"))
                ? QVariant(in.value(QStringLiteral("description")).toString()) : QVariant();
            QJsonObject out;
            QString err;
            if (!m_module->putContext(directory, context, subject, motif, description, &out, &err)) {
                const int code = err.contains(QStringLiteral("root")) ? 403 : 400;
                return error(code, code == 403 ? QStringLiteral("root_violation")
                                               : QStringLiteral("bad_request"), err);
            }
            return ok(out);
        }
        if (method == "DELETE") {
            // Fully decode the value because QUrlQuery leaves encoded slashes as %2F.
            const QString directory = query.queryItemValue(QStringLiteral("directory"), QUrl::FullyDecoded);
            if (directory.isEmpty())
                return error(400, QStringLiteral("bad_request"), QStringLiteral("`directory` is required"));
            QJsonObject out;
            QString err;
            if (!m_module->deleteContext(directory, &out, &err)) {
                const int code = err.contains(QStringLiteral("root")) ? 403 : 400;
                return error(code, code == 403 ? QStringLiteral("root_violation")
                                               : QStringLiteral("bad_request"), err);
            }
            return ok(out);
        }
        return error(405, QStringLiteral("method_not_allowed"));
    }

    // ---- /roots lists the allowed roots from the configuration ----
    if (!seg.isEmpty() && seg[0] == QLatin1String("roots")) {
        if (method != "GET")
            return error(405, QStringLiteral("method_not_allowed"));
        return items(m_module->allowedRoots());
    }

    // ---- /sources manages SMB sources submitted by PhotoHub ----
    // GET lists sources (hostname, slug, mountpoint, mounted).
    // POST {host, share, username, password, hostname} delegates to the helper
    // to mount under /mnt/photos_<hostname>, validate CIFS, and persist fstab
    // and the root. The service stores no password.
    if (!seg.isEmpty() && seg[0] == QLatin1String("sources")) {
        if (seg.size() == 2 && seg[1] == QLatin1String("ready")) {
            if (method != "GET")
                return error(405, QStringLiteral("method_not_allowed"));
            QJsonObject out;
            QString err;
            if (!m_module->helperReady(&out, &err)) {
                if (!out.contains(QStringLiteral("detail")))
                    out[QStringLiteral("detail")] = err;
                out[QStringLiteral("ok")] = false;
                return {503, toBytes(out)};
            }
            return {200, toBytes(out)};
        }
        if (seg.size() != 1)
            return error(404, QStringLiteral("not_found"), path);
        if (method == "GET")
            return items(m_module->listSources());
        if (method == "POST") {
            const QJsonObject in = QJsonDocument::fromJson(body).object();
            const QString host     = in.value(QStringLiteral("host")).toString().trimmed();
            const QString share    = in.value(QStringLiteral("share")).toString().trimmed();
            const QString username = in.value(QStringLiteral("username")).toString();
            const QString password = in.value(QStringLiteral("password")).toString();
            QString hostname = in.value(QStringLiteral("hostname")).toString().trimmed();
            if (hostname.isEmpty())
                hostname = in.value(QStringLiteral("label")).toString().trimmed();
            if (host.isEmpty() || share.isEmpty() || username.isEmpty())
                return error(400, QStringLiteral("bad_request"),
                             QStringLiteral("`host`, `share`, and `username` are required"));
            if (hostname.isEmpty())
                return error(400, QStringLiteral("bad_request"),
                             QStringLiteral("`hostname` of the source machine is required"));
            // Read/write mode allows .morfphoto.json edits. Omitted writable defaults
            // to false for compatibility with older clients.
            const bool writable = in.value(QStringLiteral("writable")).toBool(false);
            QJsonObject out;
            QString err;
            if (!m_module->addSource(host, share, username, password, hostname, writable, &out, &err)) {
                if (!out.contains(QStringLiteral("error")))
                    out[QStringLiteral("error")] = out.value(QStringLiteral("code")).toString(
                        QStringLiteral("mount_failed"));
                if (!out.contains(QStringLiteral("detail")) ||
                    out.value(QStringLiteral("detail")).toString().isEmpty())
                    out[QStringLiteral("detail")] = err;
                out[QStringLiteral("ok")] = false;
                return {502, toBytes(out)};
            }
            return {201, toBytes(out)};
        }
        return error(405, QStringLiteral("method_not_allowed"));
    }

    // ---- /index... ----
    if (!seg.isEmpty() && seg[0] == QLatin1String("index")) {
        if (seg.size() == 2 && seg[1] == QLatin1String("status")) {
            if (method != "GET")
                return error(405, QStringLiteral("method_not_allowed"));
            return ok(m_module->indexStatus());
        }
        if (seg.size() == 1) {
            if (method != "POST")
                return error(405, QStringLiteral("method_not_allowed"));
            const QJsonObject in = QJsonDocument::fromJson(body).object();
            const QString modeStr = in.value(QStringLiteral("mode")).toString(QStringLiteral("incremental"));
            if (modeStr != QLatin1String("incremental") && modeStr != QLatin1String("full"))
                return error(400, QStringLiteral("bad_request"), QStringLiteral("unknown mode: %1").arg(modeStr));
            const IndexMode mode = (modeStr == QLatin1String("full")) ? IndexMode::Full
                                                                      : IndexMode::Incremental;
            QVector<int> folderIds;
            if (in.contains(QStringLiteral("folder_ids"))) {
                for (const QJsonValue& v : in.value(QStringLiteral("folder_ids")).toArray()) {
                    if (!v.isDouble())
                        return error(400, QStringLiteral("bad_request"),
                                     QStringLiteral("folder_ids must be an integer array"));
                    folderIds << v.toInt();
                }
            }
            const QJsonObject result = m_module->triggerIndex(mode, folderIds, QStringLiteral("api"));
            const int code = result.value(QStringLiteral("accepted")).toBool() ? 202 : 409;
            return {code, toBytes(result)};
        }
        return error(404, QStringLiteral("not_found"), path);
    }

    // ---- /folders... ----
    if (!seg.isEmpty() && seg[0] == QLatin1String("folders")) {
        if (seg.size() == 1) {
            if (method == "GET")
                return items(m_module->listFolders());
            if (method == "POST") {
                const QJsonObject in = QJsonDocument::fromJson(body).object();
                const QString folderPath = in.value(QStringLiteral("path")).toString();
                if (folderPath.isEmpty())
                    return error(400, QStringLiteral("bad_request"), QStringLiteral("`path` is required"));
                const QVariant label = in.contains(QStringLiteral("label"))
                    ? QVariant(in.value(QStringLiteral("label")).toString()) : QVariant();
                const bool recursive = in.value(QStringLiteral("recursive")).toBool(true);
                // Removable media such as CDs, DVDs, and archives is opt-in.
                const bool removable = in.value(QStringLiteral("removable")).toBool(false);
                const QVariant volumeLabel = in.contains(QStringLiteral("volume_label"))
                    ? QVariant(in.value(QStringLiteral("volume_label")).toString()) : QVariant();
                QJsonObject out;
                QString err;
                if (!m_module->addFolder(folderPath, label, recursive, removable, volumeLabel,
                                         &out, &err)) {
                    const int code = err.contains(QStringLiteral("root")) ? 403 : 400;
                    return error(code, code == 403 ? QStringLiteral("root_violation")
                                                   : QStringLiteral("bad_request"), err);
                }
                return {201, toBytes(out)};
            }
            return error(405, QStringLiteral("method_not_allowed"));
        }
        bool okId = false;
        const int id = seg[1].toInt(&okId);
        if (!okId)
            return error(404, QStringLiteral("not_found"), path);
        // Restore a soft-deleted folder.
        if (seg.size() == 3 && seg[2] == QLatin1String("restore")) {
            if (method != "POST")
                return error(405, QStringLiteral("method_not_allowed"));
            QJsonObject out;
            if (!m_module->restoreFolder(id, &out))
                return error(404, QStringLiteral("not_found"), QStringLiteral("selection %1 not found").arg(id));
            return ok(out);
        }
        if (seg.size() != 2)
            return error(404, QStringLiteral("not_found"), path);
        if (method == "PATCH") {
            const QJsonObject in = QJsonDocument::fromJson(body).object();
            // PATCH accepts any subset of writable fields. It requires at least one
            // recognized field.
            const bool hasEnabled    = in.contains(QStringLiteral("enabled"));
            const bool hasRemovable  = in.contains(QStringLiteral("removable"));
            const bool hasVolume     = in.contains(QStringLiteral("volume_label"));
            const bool hasExcluded   = in.contains(QStringLiteral("analytics_excluded"));
            if (!hasEnabled && !hasRemovable && !hasVolume && !hasExcluded)
                return error(400, QStringLiteral("bad_request"),
                             QStringLiteral("no editable fields (enabled, removable, "
                                            "volume_label, analytics_excluded)"));
            QJsonObject out;
            if (hasEnabled) {
                if (!in.value(QStringLiteral("enabled")).isBool())
                    return error(400, QStringLiteral("bad_request"), QStringLiteral("`enabled` must be a boolean"));
                if (!m_module->setFolderEnabled(id, in.value(QStringLiteral("enabled")).toBool(), &out))
                    return error(404, QStringLiteral("not_found"), QStringLiteral("selection %1 not found").arg(id));
            }
            if (hasRemovable || hasVolume) {
                // The database updates removable and volume_label together. Use the
                // current value for either field omitted from the request.
                QJsonObject current;
                for (const QJsonValue& v : m_module->listFolders())
                    if (v.toObject().value(QStringLiteral("id")).toInt() == id) { current = v.toObject(); break; }
                if (current.isEmpty())
                    return error(404, QStringLiteral("not_found"), QStringLiteral("selection %1 not found").arg(id));
                if (hasRemovable && !in.value(QStringLiteral("removable")).isBool())
                    return error(400, QStringLiteral("bad_request"), QStringLiteral("`removable` must be a boolean"));
                const bool removable = hasRemovable
                    ? in.value(QStringLiteral("removable")).toBool()
                    : (current.value(QStringLiteral("removable")).toInt() == 1);
                QVariant volumeLabel;
                if (hasVolume) {
                    const QJsonValue vl = in.value(QStringLiteral("volume_label"));
                    volumeLabel = vl.isNull() ? QVariant() : QVariant(vl.toString());
                } else {
                    const QJsonValue vl = current.value(QStringLiteral("volume_label"));
                    volumeLabel = vl.isNull() ? QVariant() : QVariant(vl.toString());
                }
                if (!m_module->setFolderMedia(id, removable, volumeLabel, &out))
                    return error(404, QStringLiteral("not_found"), QStringLiteral("selection %1 not found").arg(id));
            }
            if (hasExcluded) {
                if (!in.value(QStringLiteral("analytics_excluded")).isBool())
                    return error(400, QStringLiteral("bad_request"), QStringLiteral("`analytics_excluded` must be a boolean"));
                if (!m_module->setFolderAnalyticsExcluded(id, in.value(QStringLiteral("analytics_excluded")).toBool(), &out))
                    return error(404, QStringLiteral("not_found"), QStringLiteral("selection %1 not found").arg(id));
            }
            return ok(out);
        }
        if (method == "DELETE") {
            if (!m_module->removeFolder(id))
                return error(404, QStringLiteral("not_found"), QStringLiteral("selection %1 not found").arg(id));
            QJsonObject o; o["status"] = QStringLiteral("removed"); o["id"] = id;
            return ok(o);
        }
        return error(405, QStringLiteral("method_not_allowed"));
    }

    // ---- /purge permanently removes catalog rows within an explicit scope ----
    // DELETE /folders/{id} instead performs a reversible soft removal.
    if (!seg.isEmpty() && seg[0] == QLatin1String("purge")) {
        if (seg.size() != 1)
            return error(404, QStringLiteral("not_found"), path);
        if (method != "POST")
            return error(405, QStringLiteral("method_not_allowed"));
        const QJsonObject in = QJsonDocument::fromJson(body).object();
        const QString scope = in.value(QStringLiteral("scope")).toString();
        if (scope.isEmpty())
            return error(400, QStringLiteral("bad_request"),
                         QStringLiteral("`scope` is required (folder|year|camera|all)"));
        // The value identifies what to purge and is ignored for scope=all.
        // Pass it as a QVariant so the module can validate it for the scope.
        const QJsonValue v = in.value(QStringLiteral("value"));
        const QVariant value = v.isNull() ? QVariant() : v.toVariant();
        const QJsonObject result = m_module->purge(scope, value);
        if (result.contains(QStringLiteral("error")))
            return error(400, QStringLiteral("bad_request"),
                         result.value(QStringLiteral("error")).toString());
        return ok(result);
    }

    return error(404, QStringLiteral("not_found"), path);
}

} // namespace morfphoto
