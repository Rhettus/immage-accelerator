/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QString>
#include <QStringList>

// -----------------------------------------------------------------------------
// SQLite schema v1 for the photo domain (the schema source of truth).
//
// The current schema number is stored in `PRAGMA user_version`: the repository
// applies migrations newer than the current version, then records
// the new version. The SQLite driver executes ONE statement per query;
// each migration is therefore a list of separate statements.
//
// Data integrity: EXIF values are stored RAW, never corrected or
// grouped. 49, 50, and 51 mm remain 49, 50, and 51. A RAW and its JPEG are two
// separate rows: morfPhoto never decides that they are the same shutter press
// (that is the analysis layer's responsibility).
// -----------------------------------------------------------------------------
namespace morfphoto {

inline constexpr int kSchemaVersion = 13;

// Statements for migration 001 (initial creation). The generated column
// `taken_year` enables grouping by year without reparsing the date each time.
inline QStringList schemaV1Statements() {
    return {
        // folders: the selections the user asks to monitor.
        // Hybrid model: /etc defines the ALLOWED ROOTS; this table records what
        // the user actually requests, always under an allowed root.
        QStringLiteral(
            "CREATE TABLE folders ("
            "  id            INTEGER PRIMARY KEY,"
            "  path          TEXT    NOT NULL UNIQUE,"
            "  root_path     TEXT    NOT NULL,"
            "  label         TEXT,"
            "  enabled       INTEGER NOT NULL DEFAULT 1,"
            "  auto_disabled INTEGER NOT NULL DEFAULT 0,"
            "  recursive     INTEGER NOT NULL DEFAULT 1,"
            "  added_at      TEXT    NOT NULL,"
            "  last_scan_at  TEXT"
            ")"),

        // files: the core. One row per file currently on disk. The tuple
        // (path, size, mtime) is enough to decide whether to reprocess (no hash).
        QStringLiteral(
            "CREATE TABLE files ("
            "  id                    INTEGER PRIMARY KEY,"
            "  folder_id             INTEGER NOT NULL REFERENCES folders(id),"
            "  path                  TEXT    NOT NULL UNIQUE,"
            "  directory             TEXT    NOT NULL,"
            "  filename              TEXT    NOT NULL,"
            "  extension             TEXT,"
            "  file_type             TEXT,"
            "  size                  INTEGER NOT NULL,"
            "  mtime                 INTEGER NOT NULL,"
            "  taken_at              TEXT,"
            "  taken_year            INTEGER GENERATED ALWAYS AS"
            "                        (CAST(strftime('%Y', taken_at) AS INTEGER)) STORED,"
            "  make                  TEXT,"
            "  camera_model          TEXT,"
            "  lens                  TEXT,"
            "  focal_length          REAL,"
            "  focal_length_35mm     REAL,"
            "  aperture              REAL,"
            "  shutter_speed         TEXT,"
            "  shutter_speed_s       REAL,"
            "  iso                   INTEGER,"
            "  exposure_compensation REAL,"
            "  rating                INTEGER,"
            "  latitude              REAL,"
            "  longitude             REAL,"
            "  raw_exif              TEXT,"
            "  state                 TEXT    NOT NULL DEFAULT 'present',"
            "  exif_ok               INTEGER NOT NULL DEFAULT 0,"
            "  first_seen_at         TEXT    NOT NULL,"
            "  last_seen_at          TEXT    NOT NULL,"
            "  last_indexed_at       TEXT    NOT NULL,"
            "  disappeared_at        TEXT"
            ")"),

        QStringLiteral("CREATE INDEX idx_files_folder ON files(folder_id)"),
        QStringLiteral("CREATE INDEX idx_files_state  ON files(state)"),
        QStringLiteral("CREATE INDEX idx_files_year   ON files(taken_year)"),
        QStringLiteral("CREATE INDEX idx_files_camera ON files(camera_model)"),
        QStringLiteral("CREATE INDEX idx_files_lens   ON files(lens)"),
        QStringLiteral("CREATE INDEX idx_files_type   ON files(file_type)"),

        // index_runs: history of passes (progress, counters, trigger).
        QStringLiteral(
            "CREATE TABLE index_runs ("
            "  id            INTEGER PRIMARY KEY,"
            "  started_at    TEXT    NOT NULL,"
            "  finished_at   TEXT,"
            "  mode          TEXT    NOT NULL,"
            "  trigger       TEXT    NOT NULL DEFAULT 'watch',"
            "  state         TEXT    NOT NULL,"
            "  files_seen    INTEGER NOT NULL DEFAULT 0,"
            "  files_new     INTEGER NOT NULL DEFAULT 0,"
            "  files_updated INTEGER NOT NULL DEFAULT 0,"
            "  files_missing INTEGER NOT NULL DEFAULT 0,"
            "  errors_count  INTEGER NOT NULL DEFAULT 0"
            ")"),

        // index_errors: per-file errors, never silently swallowed.
        QStringLiteral(
            "CREATE TABLE index_errors ("
            "  id          INTEGER PRIMARY KEY,"
            "  run_id      INTEGER NOT NULL REFERENCES index_runs(id),"
            "  path        TEXT,"
            "  stage       TEXT    NOT NULL,"
            "  message     TEXT    NOT NULL,"
            "  occurred_at TEXT    NOT NULL"
            ")"),
    };
}

// Migration 002: distinguish a REMOVED folder (soft deletion) from one
// that is merely disabled. Previously, both had `enabled = 0`, so PhotoHub
// could not tell them apart. `deleted_at` is NULL while the folder is
// monitored (active or paused), and timestamped when soft-removed. The data
// is never deleted: a removed folder can be restored.
inline QStringList schemaV2Statements() {
    return {
        QStringLiteral("ALTER TABLE folders ADD COLUMN deleted_at TEXT"),
    };
}

// Migration 003: expose a pass INTERRUPTED by an unavailable source.
// A network root (SMB/CIFS, NFS...) that was valid initially may disappear during
// a pass. In that case, NO files are marked missing (a partial scan is not
// a reliable reference); skipped selections are counted here, and `index_runs.state`
// is set to 'interrupted' instead of 'done'. Additive column, default value 0
// for all existing history.
inline QStringList schemaV3Statements() {
    return {
        QStringLiteral("ALTER TABLE index_runs ADD COLUMN files_unavailable INTEGER NOT NULL DEFAULT 0"),
    };
}

// Migration 004: handle REMOVABLE MEDIA (CD/DVD, archive discs) and
// analytics scope. Three additive columns on `folders`:
//   - `removable`: the selection lives on removable media (a burned CD stored on
//     a shelf). Its absence is NORMAL: a pass never marks its
//     files as missing (the archive remains in the database and in morfAnalytics, even
//     with the media ejected or after a reboot). See Indexer::reconcileFolder.
//   - `volume_label`: user-entered media name ("PHOTOS-2015"), to
//     recognize the disc between insertions and label it in the interface.
//   - `analytics_excluded`: exclude a selection from ANALYTICS without deleting its
//     data. Files remain indexed (browsable and restorable), but analytical
//     aggregates (dataset, years, cameras, lenses, focal lengths) ignore them.
//     Reversible and non-destructive; distinct from purging.
// Additive columns with neutral defaults for all existing history.
inline QStringList schemaV4Statements() {
    return {
        QStringLiteral("ALTER TABLE folders ADD COLUMN removable INTEGER NOT NULL DEFAULT 0"),
        QStringLiteral("ALTER TABLE folders ADD COLUMN volume_label TEXT"),
        QStringLiteral("ALTER TABLE folders ADD COLUMN analytics_excluded INTEGER NOT NULL DEFAULT 0"),
    };
}

// Migration 005: per-folder PHOTO CONTEXT (morfphoto-context/2 contract).
// Each photo directory can contain a `.morfphoto.json` file (semantic
// data on disk and the source of truth). This table is its REBUILDABLE
// projection, keyed by the actual directory (files.directory). No column is
// added to `files`: context is joined by `files.directory = folder_contexts.directory`,
// avoiding rewrites of thousands of `files` rows on each context edit.
// Two INDEPENDENT dimensions: `context` (conditions or intent of the session) and
// `subject` (main subject). Values are stored RAW (an out-of-vocabulary value is
// retained and reported, never converted). `status` distinguishes a successful read
// (ok) from invalid JSON (invalid, needs repair); NO file means no
// row ("unqualified" state, never stored). `source_mtime` makes discovery
// idempotent (read again only if the file changed). Additive columns/tables.
inline QStringList schemaV5Statements() {
    return {
        QStringLiteral(
            "CREATE TABLE folder_contexts ("
            "  directory     TEXT    PRIMARY KEY,"   // = files.directory
            "  schema        INTEGER,"
            "  context       TEXT,"                  // raw value (may be outside the vocabulary)
            "  subject       TEXT,"                  // raw value (same applies)
            "  motif         TEXT,"
            "  description   TEXT,"
            "  created       TEXT,"
            "  updated       TEXT,"
            "  source_mtime  INTEGER,"               // mtime of the .morfphoto.json file read (idempotence)
            "  status        TEXT    NOT NULL,"      // ok | invalid
            "  warnings      TEXT,"                  // future_schema, context_unknown, subject_unknown (CSV)
            "  error         TEXT,"                  // diagnostic detail when status = invalid
            "  indexed_at    TEXT    NOT NULL"
            ")"),
        QStringLiteral("CREATE INDEX idx_ctx_context ON folder_contexts(context)"),
        QStringLiteral("CREATE INDEX idx_ctx_subject ON folder_contexts(subject)"),
    };
}

// Migration 006: composite index (directory, state) on `files`. summary() joins each
// `folder_contexts` row to present photos in its directory (correlated EXISTS) and
// counts distinct directories. Without this index, each join scanned the entire
// table. For a photo library with tens of thousands of files, during an
// indexing pass, /api/v1/photos/summary took minutes and blocked the single HTTP thread
// (including /status). Index only: no data touched, rebuildable.
inline QStringList schemaV6Statements() {
    return {
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_dir_state ON files(directory, state)"),
    };
}

// Migration 007: LIBRARY (EXIF + XMP combined). Separate tables: `files` is unchanged,
// so existing API responses are unchanged too. Rebuildable from sidecars.
inline QStringList schemaV7Statements() {
    return {
        QStringLiteral(
            "CREATE TABLE library_files ("
            "  file_id        INTEGER PRIMARY KEY REFERENCES files(id) ON DELETE CASCADE,"
            "  fingerprint    TEXT NOT NULL,"
            "  kind_label     TEXT NOT NULL,"
            "  ext_label      TEXT NOT NULL,"
            "  camera_label   TEXT NOT NULL,"
            "  body_key       TEXT NOT NULL,"
            "  body_serial    TEXT NOT NULL,"
            "  iso_label      TEXT NOT NULL,"
            "  aperture_label TEXT NOT NULL,"
            "  focal_label    TEXT NOT NULL,"
            "  shutter_label  TEXT NOT NULL"
            ")"),
        QStringLiteral(
            "CREATE TABLE library_versions ("
            "  id           INTEGER PRIMARY KEY,"
            "  file_id      INTEGER NOT NULL REFERENCES files(id) ON DELETE CASCADE,"
            "  version      INTEGER NOT NULL,"
            "  is_copy      INTEGER NOT NULL,"
            "  sidecar      TEXT,"
            "  rating       INTEGER NOT NULL,"
            "  rejected     INTEGER NOT NULL,"
            "  labels       INTEGER NOT NULL,"
            "  edited       INTEGER,"              // NULL = unknown
            "  taken_at     TEXT,"
            "  latitude     REAL,"
            "  longitude    REAL,"
            "  title        TEXT,"
            "  description  TEXT,"
            "  creator      TEXT,"
            "  rights       TEXT,"
            "  version_name TEXT,"
            "  raw_xmp      TEXT,"
            "  UNIQUE (file_id, version)"
            ")"),
        QStringLiteral(
            "CREATE TABLE library_keywords ("
            "  version_id INTEGER NOT NULL REFERENCES library_versions(id) ON DELETE CASCADE,"
            "  keyword    TEXT    NOT NULL,"
            "  PRIMARY KEY (version_id, keyword)"
            ") WITHOUT ROWID"),
        QStringLiteral("CREATE INDEX idx_library_keyword ON library_keywords(keyword)"),
        QStringLiteral("CREATE INDEX idx_library_rating  ON library_versions(rating, rejected)"),
        QStringLiteral("CREATE INDEX idx_library_taken   ON library_versions(taken_at)"),
        QStringLiteral("CREATE INDEX idx_library_camera  ON library_files(camera_label)"),
    };
}

// Migration 008: composite and filter indexes to speed up reads and
// scope lookups during indexing and library queries.
inline QStringList schemaV8Statements() {
    return {
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_folder_dir ON files(folder_id, directory)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_state_taken ON files(state, taken_at, id)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_library_ver_lookup ON library_versions(version, edited, file_id)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_library_rejected_rating ON library_versions(rejected, rating)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_library_ext ON library_files(ext_label)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_library_kind ON library_files(kind_label)"),
    };
}

// Migration 009: FTS5 trigram full-text index on `files(filename)` to
// speed up filename substring searches, synchronized by triggers.
inline QStringList schemaV9Statements() {
    return {
        QStringLiteral(
            "CREATE VIRTUAL TABLE IF NOT EXISTS files_fts USING fts5("
            "  filename,"
            "  content='files',"
            "  content_rowid='id',"
            "  tokenize='trigram'"
            ")"),
        QStringLiteral(
            "CREATE TRIGGER IF NOT EXISTS files_fts_ai AFTER INSERT ON files BEGIN "
            "  INSERT INTO files_fts(rowid, filename) VALUES (new.id, new.filename); "
            "END"),
        QStringLiteral(
            "CREATE TRIGGER IF NOT EXISTS files_fts_ad AFTER DELETE ON files BEGIN "
            "  INSERT INTO files_fts(files_fts, rowid, filename) VALUES ('delete', old.id, old.filename); "
            "END"),
        QStringLiteral(
            "CREATE TRIGGER IF NOT EXISTS files_fts_au AFTER UPDATE OF filename ON files BEGIN "
            "  INSERT INTO files_fts(files_fts, rowid, filename) VALUES ('delete', old.id, old.filename); "
            "  INSERT INTO files_fts(rowid, filename) VALUES (new.id, new.filename); "
            "END"),
        QStringLiteral("INSERT INTO files_fts(files_fts) VALUES('rebuild')"),
    };
}

// Migration 010: covering indexes on `files` and `library_versions` to avoid
// reading large `raw_exif` / `raw_xmp` blobs during catalog and CLIP scans.
inline QStringList schemaV10Statements() {
    return {
        QStringLiteral(
            "CREATE INDEX IF NOT EXISTS idx_files_state_dir_meta "
            "ON files(state, directory, path, size, mtime)"),
        QStringLiteral(
            "CREATE INDEX IF NOT EXISTS idx_library_ver_cover "
            "ON library_versions(file_id, version, taken_at, edited, rejected, rating, labels)"),
    };
}

// Migration 011: CHANGE FEED (delta) for clients maintaining a local catalog
// mirror. `meta` stores the catalog identity (`catalog_id`, random,
// created once and rotated on reset) and the `change_seq` counter. Each
// REAL write to a `files` row gets a sequence number in the same write transaction
// as the change: SQLite permits only one writer at a time, so sequence numbers follow
// commit order (never use an in-memory counter; it would be wrong between the
// indexing and API connections). Existing rows receive
// distinct increasing numbers (by id), and the counter starts after them.
// `deleted_files` keeps a tombstone for each PERMANENT deletion (purge), written
// by a trigger to cover every deletion path. If an id is recreated
// after deletion (SQLite reuses the largest rowid), its tombstone is removed.
inline QStringList schemaV11Statements() {
    return {
        QStringLiteral("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT)"),
        QStringLiteral("INSERT INTO meta (key, value) VALUES ('catalog_id', lower(hex(randomblob(8))))"),
        QStringLiteral("ALTER TABLE files ADD COLUMN change_seq INTEGER NOT NULL DEFAULT 0"),
        QStringLiteral("UPDATE files SET change_seq = id"),
        QStringLiteral("INSERT INTO meta (key, value) "
                       "SELECT 'change_seq', CAST(COALESCE(MAX(change_seq), 0) AS TEXT) FROM files"),
        QStringLiteral("CREATE INDEX idx_files_change_seq ON files(change_seq, id)"),
        QStringLiteral(
            "CREATE TABLE deleted_files ("
            "  id         INTEGER PRIMARY KEY,"
            "  path       TEXT    NOT NULL,"
            "  change_seq INTEGER NOT NULL"
            ")"),
        QStringLiteral("CREATE INDEX idx_deleted_files_seq ON deleted_files(change_seq, id)"),
        QStringLiteral(
            "CREATE TRIGGER files_change_ad AFTER DELETE ON files BEGIN "
            "  UPDATE meta SET value = CAST(CAST(value AS INTEGER) + 1 AS TEXT) WHERE key = 'change_seq'; "
            "  INSERT OR REPLACE INTO deleted_files (id, path, change_seq) "
            "    VALUES (old.id, old.path, "
            "            (SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'change_seq')); "
            "END"),
        QStringLiteral(
            "CREATE TRIGGER files_change_ai AFTER INSERT ON files BEGIN "
            "  DELETE FROM deleted_files WHERE id = new.id; "
            "END"),
    };
}

// Migration 012: enrich the library projection and republish existing
// records to the feed, even if the disk is not currently accessible.
inline QStringList schemaV12Statements() {
    return {
        QStringLiteral("ALTER TABLE files ADD COLUMN original_width INTEGER"),
        QStringLiteral("ALTER TABLE files ADD COLUMN original_height INTEGER"),
        QStringLiteral("ALTER TABLE library_versions ADD COLUMN publisher TEXT"),
        QStringLiteral("ALTER TABLE library_versions ADD COLUMN notes TEXT"),
        QStringLiteral("UPDATE library_files SET fingerprint = ''"),
        QStringLiteral("UPDATE meta SET value = CAST(CAST(value AS INTEGER) + 1 AS TEXT) "
                       "WHERE key = 'change_seq' AND EXISTS "
                       "(SELECT 1 FROM library_files JOIN files ON files.id = library_files.file_id "
                       "WHERE files.state = 'present')"),
        QStringLiteral("UPDATE files SET change_seq = "
                       "(SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'change_seq') "
                       "WHERE state = 'present' AND id IN (SELECT file_id FROM library_files)"),
    };
}

// Migration 013: store exposure program, metering mode, and sensor dimensions
// on `files`, and republish existing library records to the change feed so
// client mirrors pick them up once re-indexed.
inline QStringList schemaV13Statements() {
    return {
        QStringLiteral("ALTER TABLE files ADD COLUMN exposure_program TEXT"),
        QStringLiteral("ALTER TABLE files ADD COLUMN metering_mode TEXT"),
        QStringLiteral("ALTER TABLE files ADD COLUMN sensor_width INTEGER"),
        QStringLiteral("ALTER TABLE files ADD COLUMN sensor_height INTEGER"),
        QStringLiteral("UPDATE library_files SET fingerprint = ''"),
        QStringLiteral("UPDATE meta SET value = CAST(CAST(value AS INTEGER) + 1 AS TEXT) "
                       "WHERE key = 'change_seq' AND EXISTS "
                       "(SELECT 1 FROM library_files JOIN files ON files.id = library_files.file_id "
                       "WHERE files.state = 'present')"),
        QStringLiteral("UPDATE files SET change_seq = "
                       "(SELECT CAST(value AS INTEGER) FROM meta WHERE key = 'change_seq') "
                       "WHERE state = 'present' AND id IN (SELECT file_id FROM library_files)"),
    };
}

// Statements to execute to reach a given schema version. The repository
// applies each missing version in order (see applyMigrations).
inline QStringList migrationStatements(int version) {
    switch (version) {
    case 1:  return schemaV1Statements();
    case 2:  return schemaV2Statements();
    case 3:  return schemaV3Statements();
    case 4:  return schemaV4Statements();
    case 5:  return schemaV5Statements();
    case 6:  return schemaV6Statements();
    case 7:  return schemaV7Statements();
    case 8:  return schemaV8Statements();
    case 9:  return schemaV9Statements();
    case 10: return schemaV10Statements();
    case 11: return schemaV11Statements();
    case 12: return schemaV12Statements();
    case 13: return schemaV13Statements();
    default: return {};
    }
}

} // namespace morfphoto
