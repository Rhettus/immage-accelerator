# Immage Accelerator changelog

This project follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and
[Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- Immage can upload its thumbnails of edited photos and virtual copies, and other
  computers get them instead of rendering the edit again. A thumbnail is returned only
  while the photo and its sidecar are the ones it was made from. Uploads need an API key
  and the thumbnail cache. `MORFPHOTO_EDITED_THUMBNAILS_MAX_MB` limits their space.
- `GET /api/v1/thumbnail/edited/changes` lists them, so Immage can keep copies for offline
  browsing and make the ones that are missing.
- `MORFPHOTO_LOW_MEMORY=1` configures the container for a NAS with 1 to 2 GB of RAM.
- `docker/clip/convert.py` prepares memory-mapped CLIP models, whose weights the system
  can reclaim under memory pressure. Existing embeddings stay valid.
- `MORFPHOTO_RASTER_LIMIT_MB`, `MORFPHOTO_WRITE_CACHE_MB`, `MORFPHOTO_CLIP_DB_CACHE_MB`,
  and `MORFPHOTO_CLIP_TEXT_IDLE_SECONDS`.

### Changed

- The CLIP text model is unloaded after five minutes without a search and loaded again by
  the next one.
- CLIP inference no longer keeps its peak working memory allocated.
- The container limits glibc to two heaps, so memory is returned after bursts of work.

### Fixed

- HTTPS and CLIP can be enabled together. Both used container port 8794, which stopped
  the CLIP worker from starting. The HTTPS backend now uses 8795.

## [0.19.0]

### Added

- Store and serve `exposure_program`, `metering_mode`, `sensor_width`, and
  `sensor_height` in the photo catalog (schema 13) and library / change-feed
  responses. Upgrading to schema 13 schedules a metadata refresh so existing
  library entries backfill these fields and republish to client mirrors.

## [0.18.0]

### Added

- `POST /api/v1/search/semantic` accepts range bounds in `filters`: `iso_min` and
  `iso_max`, `aperture_min` and `aperture_max`, `focal_min` and `focal_max`,
  `shutter_min` and `shutter_max` (seconds), and `megapixels_min` and
  `megapixels_max`. `focal_35mm: true` compares focal lengths as 35 mm
  equivalents where one is recorded. Bounds are inclusive, values are compared
  as displayed, and photos without a recorded value fail any bound on that
  setting. Megapixel bounds need a catalog with the original image size (schema
  12 or later).
- The `clip` object of `GET /api/v1/index/status` reports `filter_ranges: true`
  when the server accepts range bounds.

### Changed

- ExifTool processes kept ready for thumbnails now close after a minute without
  use. Up to four stayed open until the server stopped, at about 20 MB each. The
  next RAW preview that needs one starts it again.

### Fixed

- Index status requests no longer stop the server from answering when the NAS
  disk is slow. They counted the whole catalog on the thread that answers every
  request, so on a busy or swapping NAS one count could hold up all replies,
  `/healthz` included, for minutes, and clients timed out. The count now runs on
  its own thread, and its photo and video totals are reused for up to 10 s (60 s
  while indexing) until the catalog changes. The folder list is also read on a
  worker thread. Thanks to @ssarangi for this and the two fixes below.
- Reader connections use a 16 MiB SQLite cache instead of 64 MiB, so the
  server's own caches no longer push a NAS with 2 GB of RAM into swap.
  `MORFPHOTO_READ_CACHE_MB` sets another size.
- Parallel ExifTool reads no longer log "Socket notifiers cannot be enabled or
  disabled from another thread" for every photo. Each reader's ExifTool process
  now stays on the thread that started it.

## [0.17.1]

### Fixed

- TIFF, PNG and BMP photos without an embedded preview (film scans, for example)
  now get server thumbnails, including the larger variants, so clients no longer
  read the whole file over the network. Their pixels are decoded from the first
  image of the file, 16-bit data is converted to 8-bit and transparency is
  flattened on white. Background warming generates them ahead of time, and
  existing installs do one catch-up warming pass over the whole library after
  upgrading (photos already cached are quick hits). The Docker image now includes
  `qt6-image-formats-plugins` for TIFF; non-Docker installs need that package too.

## [0.17.0]

### Added

- `POST /api/v1/search/semantic` accepts a 512-float `vector` instead of `text`
  (exactly one of the two) and an optional `exclude_path` that drops one photo
  from the results, with text or a vector.
- `POST /api/v1/search/embedding` returns a photo's stored CLIP embedding with
  its `model_revision` and `embedding_version`; `seed-not-indexed` (404 not in
  catalog, 409 no current embedding) when it cannot.
- The `clip` object of `GET /api/v1/index/status` reports
  `semantic_vector: true` and `model_revision`.

## [0.16.1]

### Fixed

- Start HTTPS with the Caddy version bundled in the Docker image.

### Changed

- Translate remaining CLI diagnostics and API descriptions into English.

## [0.16.0]

### Added

- Immage Accelerator is the new name for morfPhoto. The public Docker image
  moves to `ghcr.io/rhettus/immage-accelerator` with AMD64 and ARM64 builds.
  Switching the image in an existing Compose deployment reuses its catalog
  volume, photo mounts, thumbnail cache, and CLIP index.
- Enable HTTPS in Docker with the optional Caddy override and your own certificate
  and key. The API stays on container loopback in TLS mode.

- Serve larger thumbnail variants on demand for visible Justified tiles.
  The variants use separate cache entries for 800, 1600 and 2400 pixel long edges.

- Library scans index MOV, MP4, M4V, MTS, M2TS, AVI, WebM and MKV, including
  available container and XMP metadata. Video entries can be filtered by kind
  or extension and are available to catalog mirrors through the change feed.
- Index status reports separate counts of present photos and videos across
  the catalog, including files outside the latest scan's scope.
- Library and change feed responses include the first-indexed date, source image
  dimensions, and per-version publisher and notes. The next scan of each
  existing file fills in the new image and XMP metadata.

### Changed

- NAS grid thumbnails fit within 400 × 400 pixels without upscaling. The server
  uses a larger embedded camera preview when available and refreshes the existing
  cache as it warms.

## [0.15.10] - 2026-11-23

### Added

- Change feed for local mirrors: `GET /api/v1/library/changes?after_seq=&after_id=&limit=` returns the files that changed after a `(seq, id)` cursor, ordered by `(seq, id)`, with `catalog_id`, `high_water` and the next cursor, in one read transaction. `present` items are whole files (every `/library` field and the complete `versions` list); `missing` and `deleted` (purged) items carry id, seq, state and path. `ETag: "chg-<catalog_id>-<high_water>"` and `If-None-Match` answer `304`. `GET /api/v1/index/status` reports `catalog_id` and `high_water`.
- Schema v11: `meta` (`catalog_id`, `change_seq`), `files.change_seq` (indexed with `id`) and `deleted_files`, filled by a trigger on every hard delete. The number is taken from the persistent counter in the transaction that writes the row, never from memory. Only real changes are numbered: a new or modified file, a sidecar, version or keyword change, a file gone missing or back, a removed folder. An unchanged index pass numbers nothing. The reset of the catalogue (`purge` scope `all`) changes `catalog_id`.

### Changed

- Index batches now open with `BEGIN IMMEDIATE`, so the write lock is taken before the first change number is read.

## [0.15.5] - 2026-11-18

### Fixed

- Debian package: it now depends on `libqt6sql6-sqlite`. The SQLite driver of Qt is a plugin loaded at run time, so the automatic dependency detection (`dpkg-shlibdeps`) missed it and the package only pulled `libqt6sql6`. On a machine without the driver, the SQLite storage failed with "Driver not loaded". Declared as a runtime system dependency in `service.json` (not blocking: on Windows the driver is shipped by `windeployqt`).

## [0.15.4] - 2026-11-17

### Changed

- Vendored morfDeploy resynchronised to 0.22.0: on Windows, the build libraries are recognised under MSYS2 (UCRT64) and verified with pacman instead of reported as "no package for this platform".

## [0.15.3] - 2026-11-07

### Removed

- Dead service-template leftovers: `ExampleModule`, the `example` module type, the
  `examples/minimal` demo (which used the template port 8901) and the `POST /example` route.

### Changed

- The no-config fallback now starts an empty `photo` module (no root, database in the
  state directory) instead of the demo module, so the service stays startable.

## [0.15.2] - 2026-11-07

### Changed

- Removed leftover references to the service skeleton (docs, comments, scripts).

## [0.15.1] - 2026-11-07

### Security

- **Privileged helper**: `mount`, `umount`, `dmesg` and `systemctl` are now run through absolute
  paths with a minimal imposed environment (`PATH=/usr/sbin:/usr/bin:/sbin:/bin`, `LC_ALL=C`),
  never the caller's `PATH`. Host, share, slug and mount point checks use anchored patterns, so a
  trailing newline is no longer accepted.
- **Credential file** (`.cred`) and `/etc/fstab` / `morfphoto.json` are written atomically
  (temporary file in the same directory created with its final mode, `fsync`, `rename`). The
  password is never written to a file with a permissive mode, and `morfphoto.json` is explicitly
  `0644` whatever the caller's umask. `umount` failures are now checked (mount and unmount) and
  stop the operation before `/etc/fstab` is touched.
- **ExifTool**: a file name containing a newline or carriage return is refused (it could inject
  ExifTool arguments through the stay-open argfile), `--` is inserted before the path, and the
  `{readyN}` marker is only recognised alone on a line so a crafted file name cannot desynchronise
  the stream.
- **CSRF**: write requests (`POST`, `PUT`, `PATCH`, `DELETE`) whose `Origin` differs from `Host` are
  refused with `403 cross_origin_forbidden`; `Access-Control-Allow-Origin: *` is now sent on `GET`
  responses only.

### Fixed

- `GET /api/v1/photos`: `(page - 1) * page_size` is computed in 64 bits and `page` is capped, so a
  huge `page` can no longer overflow.

## [0.15.0] - 2026-11-02

### Added

- **`GET /api/v1/sources` reports `reachable`** for each pushed source: a bounded probe of the
  mount point (same `availability_timeout_ms` as the indexer, never a bare `statvfs`). Unlike
  `mounted`, it turns false when the source machine is off or its address changed, so PhotoHub
  can offer to reconfigure the access instead of failing silently.

### Fixed

- The privileged helper now classes mount.cifs "could not resolve address" as
  `host_unreachable` (it fell back to the generic `cifs_mount_failed`), so a client can retry
  a source by IP address after a hostname that the server cannot resolve.

## [0.14.9] - 2026-11-01

### Fixed

- ISO read from Ricoh GR III (and other Pentax-family maker notes) was wrong (9 instead of 200):
  a bare `-ISO#` let ExifTool pick the maker-note raw index code. The extractor now requests
  `-ExifIFD:ISO#` explicitly. Existing photos need a full reindex to correct stored values.

## [0.14.8] - 2026-10-15

### Fixed

- Schema v6: composite index `files(directory, state)`. `/api/v1/photos/summary` (polled by
  PhotoHub) joined every folder context to the files of its directory with a full table scan;
  during an indexing pass it took minutes, blocked the single HTTP thread and made `/status`
  and PhotoHub time out ("morfPhoto injoignable"). The migration runs once at startup.
- The summary is cached (10 s when idle, 60 s during an indexing pass), so repeated polling no
  longer recomputes it on the single HTTP thread.

## [0.14.7] - 2026-10-15

### Fixed

- `/status` no longer runs the full `summary()` (DISTINCT and correlated EXISTS queries):
  during an indexing pass it took over 10 s on the Pi, so morfMonitor (3 s timeout) never
  saw the running activity. It now uses three light counters (`statusCounts`).

### Changed

- Resync the vendored morfBeacon (0.8.0).

## [0.14.6] - 2026-10-10

### Changed

- Resync the vendored morfDeploy (0.21.2): `config push` skips identical files.

## [0.14.5] - 2026-10-10

### Changed

- Resync the vendored morfDeploy (0.21.1): `install`/`update` now copy `VERSION` next to the binary.

## [0.14.4] - 2026-09-29

### Changed

- **Vendored morfDeploy 0.21.0.** An update now brings the installed config fully up
  to the example: new keys also reach modules already present (matched by `id`),
  documentation comments follow the example, and keys a version declares in
  `removed_keys` (service.json) are deleted after a backup.

## [0.14.3] - 2026-09-27

### Changed

- Re-vendored morfBeacon to 0.7.2 (documentation-only release; `include/` and
  `src/` unchanged).

## [0.14.2] - 2026-09-27

### Fixed

- **`ROADMAP.md` was the template's.** It still said "this repository is a template"
  and listed template chores. It now states morfPhoto's own scope and non-goals
  (no business analysis, no write to photos except a folder's `.morfphoto.json`, no
  implicit deletion).

### Changed

- Re-vendored morfDeploy to 0.20.7 (dead-code removal and punctuation only; no
  behaviour change).
- Em dashes replaced by `-` in the project's own files.

## [0.14.1] - 2026-09-07

### Changed

- **Resync vendored morfBeacon to 0.7.1.** Picks up the async `/status` reply fix:
  the beacon status server no longer blocks the event loop draining a reply to a
  slow client, so the heartbeat can no longer be starved (which produced false
  "service down" alerts across the parc). No API change.

## [0.14.0] - 2026-09-06

### Added

- **Representative folder sampling for the preview** (`GET /api/v1/photos?directory=…&sample=N`).
  Returns N image paths **spread across the whole folder** and **deduplicated by stem**
  (filename without extension), so a shot's RAW and JPEG count once and the preview never
  shows two near-identical frames. Distinct from pagination: taking the first N photos
  tended to return the same scene (a RAW+JPEG pair, or a burst), giving a poor overview.
  Reads the database only (no mount access, so a sleeping source cannot block it).

## [0.13.1] - 2026-09-06

### Fixed

- **A sleeping source no longer freezes morfPhoto's HTTP workers.** When a network
  source (SMB/CIFS) goes dead - the source PC asleep - any access to its mount blocks
  until the CIFS timeout (~180 s). Three endpoints touched the mount directly and could
  hang: `PUT`/`DELETE /api/v1/context` (writing/removing the `.morfphoto.json` sidecar)
  and `GET /api/v1/thumbnail` (preview). Each now runs a bounded accessibility probe
  (`probeAccessible`, `watch.availability_timeout_ms`, default 5 s) before touching the
  path - `thumbnail` probes before `isWithinRoots`, whose `canonicalFilePath()` would
  itself block. An unreachable source now returns a clear error fast instead of hanging.
  (`/status` and `/healthz` were already safe: they only read the database and
  `/proc/mounts`.)

### Changed

- **Mounts now fail fast on a dead share.** The privileged helper mounts CIFS with
  `soft,echo_interval=10`, so I/O on a source whose machine fell asleep errors in
  ~20 s instead of blocking ~180 s (the default CIFS timeout). Applies to both the test
  mount and the persisted `fstab` line; re-push a source to migrate its options.

## [0.13.0] - 2026-09-05

### Added

- **Per-source read/write mounts, so context qualification can actually write.**
  Pushed SMB sources were always mounted read-only, which made writing the
  `.morfphoto.json` sidecar beside the photos impossible - the qualification screen
  failed with "Read-only file system" even though
  morfPhoto only ever writes that one sidecar, never the photos. A source can now be
  declared **qualifiable** (`writable`), mounted read/write; archives stay read-only.
  - `POST /api/v1/sources` accepts a `writable` flag (default false, backward
    compatible), threaded through PhotoModule and SourceManager to the privileged
    helper. The stored source metadata records `writable`.
  - The privileged helper's `mount` verb takes an optional 6th argument `rw|ro`
    (default `ro`), writes the matching fstab option, and **remounts when the current
    mode no longer matches** - so re-pushing a source to make it qualifiable actually
    flips an existing read-only mount to read/write instead of silently keeping it ro.
  - When `rw` is requested the helper performs a real **write probe** (create then
    delete a temp file) after mounting: if the Windows share denies writes for the
    account, it fails immediately with a clear message instead of letting the failure
    surface later when saving a context.

## [0.12.1] - 2026-09-03

### Changed

- Re-vendored morfDeploy 0.20.5 (opt-in arm64 cross-packaging and the sysroot
  `.shlibs` Depends resolution). The VERSION is bumped so the source tag matches
  the rebuilt artifact after this vendored-tooling update; without it the release
  provenance check rejects a package built past the previous tag.

## [0.12.0] - 2026-09-02

### Added

- **Thumbnail endpoint** `GET /api/v1/thumbnail?path=<file>`: returns an `image/jpeg`
  preview (embedded thumbnail extracted by exiftool, JPEG as well as RAW), so pure
  clients (PhotoHub) can show a folder preview without ever reading the photo files.
  The path is validated as within an allowed root and pointing at an existing file;
  anything else returns 404.
- `GET /api/v1/photos` gains a `directory` filter (fully decoded), to fetch a sample
  of a folder's files for that preview.
- The API layer can now return non-JSON responses: `PhotoApi::Result` carries a
  `contentType` and the HTTP server honours it (JSON stays the default).

## [0.11.1] - 2026-09-02

### Fixed

- `GET /api/v1/context` and `DELETE /api/v1/context` now decode the `directory`
  query parameter fully: a directory path carries `/` characters that `QUrlQuery`
  keeps percent-encoded (`%2F`) by default, so the lookup missed and always returned
  `unqualified`. Reading the parameter as `QUrl::FullyDecoded` fixes both endpoints.

## [0.11.0] - 2026-09-02

### Added

- **Photographic context per folder** (contract `morfphoto-context/2`). Each photo
  directory may carry a `.morfphoto.json` file describing two independent dimensions:
  `context` (conditions/intent of the session: `LIBRE`, `DECOUVERTE`, `EVENEMENT`,
  `SPECTACLE`, `MISSION`, `SPECIALISEE`, `INCONNU`) and `subject` (dominant subject:
  `GENERAL`, `PERSONNES`, `ANIMAUX`, `PAYSAGE`, `ARCHITECTURE`, `DETAIL`). The file on
  disk is the source of truth; morfPhoto is its sole writer.
- Schema migration **v5**: new `folder_contexts` table, a reconstructible projection of
  the on-disk files keyed by directory (`files.directory`). No column added to `files`;
  the context is joined at read time.
- Context discovery during an indexing pass: after a complete scan on an available root,
  each seen directory's `.morfphoto.json` is read (idempotent by mtime) and projected.
  A missing or invalid file never blocks indexing or EXIF extraction; issues are logged
  under stage `context`.
- API (additive): `GET /api/v1/contexts[?status=qualified|unqualified|invalid]`,
  `GET /api/v1/context?directory=…`, `PUT /api/v1/context` (writes `.morfphoto.json`
  atomically; `context` and `subject` mandatory and validated), `DELETE /api/v1/context`.
  `GET /api/v1/photos/dataset` gains `context`/`subject` columns and dictionaries;
  `GET /api/v1/photos/summary` gains a `contexts` coverage block.
- The three states stay distinct everywhere: absent file → `unqualified`, `context=INCONNU`
  → qualified but deliberately undecided, broken file → `invalid`.

## [0.10.0] - 2026-08-24

### Added

- Support for the generic in-progress activity contract (`activity/1`,
  `morfSystem/docs/CONTRAT-ACTIVITE.md`). During indexing, `/status` returns an
  optional `activity` object with the type, state, start time, progress, and
  current folder for morfMonitor to read in real time. The object is omitted
  when idle and from the Beacon heartbeat.
- After an indexing pass, morfPhoto reports the completed activity to
  morfAnalytics (`POST /api/monitor/activity`) for its history. Reporting is
  best-effort and nonblocking. The ingestion URL comes from
  `MORFANALYTICS_ACTIVITY_URL` or `/etc/morfsystem/monitor-activity-url`, like
  morfDeploy. Reporting is skipped when no destination is configured.

## [0.9.10] - 2026-08-23

### Fixed

- An incorrect SMB password showed successful authentication followed by a
  failed mount with `mount error(13): Permission denied` (`cifs_mount_failed`).
  The underlying error was `STATUS_LOGON_FAILURE`, which `mount.cifs` omits.
  The privileged helper now reads the kernel log (`dmesg`) after a failed mount
  to classify the underlying error. Wrong passwords return `auth_failed`
  and the authentication step shows the failure.

## [0.9.9] - 2026-08-23

### Added

- `GET /api/v1/sources/ready` and the helper's `probe` command let PhotoHub verify
  that the setuid helper exists, is accessible, and can start before sending
  a password. `POST /sources` repeats the check.

## [0.9.8] - 2026-08-22

### Changed

- Indexing starts immediately without a counting pass. The total
  (`files_total`) grows as each folder is discovered or uses `files_seen` from
  the previous pass as an estimate. `files_total_final` becomes true once all
  folders have been listed. The percentage adapts and stays below 99% until
  the total is final. A single filesystem traversal avoids additional CPU
  load on local and SMB sources.

## [0.9.7] - 2026-08-22

### Changed

- During discovery, `folders_done` advances folder by folder and resets to
  zero for indexing. `files_seen` accumulates the files found, allowing
  PhotoHub to display a separate counting percentage.

## [0.9.6] - 2026-08-22

### Fixed

- SMB errors with `STATUS_ACCOUNT_LOCKED_OUT`, often followed by
  `return code = -13`, now return `account_locked` with `smb_auth` marked
  failed. Authentication messages clarify that Windows uses the account name
  and local or Microsoft account password, rather than an email or PIN.
- Indexing progress starts with a lightweight image count without EXIF and
  then reports `files_seen / files_total`. `GET /api/v1/index/status` exposes
  `progress.phase` (`discovering` or `indexing`). `files_total` and `percent`
  remain `null` until the total is reliable. Folder counts remain available.

## [0.9.5] - 2026-08-22

### Fixed

- The setuid helper sets the real UID to zero after retaining the calling
  service account because `mount.cifs` checks `getuid()`. Previously, the
  first mount could fail with
  `no match for /mnt/photos_<slug> found in /etc/fstab` after successful SMB
  authentication. CIFS still uses the caller's `uid=` and `gid=` options so
  morfPhoto can read the share.
- This error now returns `cifs_needs_root` when an older helper is installed,
  replacing the misleading Windows ACL error `permission_denied`.

## [0.9.4] - 2026-08-22

### Fixed

- The privileged helper uses `QString::fromLatin1` for the `kFstab` and
  `kConfigJson` variables because `QStringLiteral` requires a string literal.
  This fixes builds with GCC on Linux ARM.

## [0.9.3] - 2026-08-22

### Fixed

- SMB autoconfiguration uses each machine's normalized hostname to derive a
  dedicated mount `/mnt/photos_<slug>`, credential file
  `/etc/morfsystem/smb-photos-<slug>.cred`, and root. This replaces the shared
  `/mnt/photos` mount and `smb-photos.cred` file and stops using IP addresses
  as identities.
- The helper creates the mount point and verifies that CIFS is readable
  without `nofail` before editing `fstab`. It adds the root to
  `morfphoto.json`, preserves the existing roots, revalidates the JSON, and
  restarts morfPhoto only when settings change.
- PhotoHub receives classified authentication errors (`STATUS_LOGON_FAILURE`)
  and other failures, including missing shares, unreachable hosts, and
  invalid JSON, with the failing step.

## [0.9.2] - 2026-08-21

### Fixed

- The privileged helper explicitly allows setuid execution via
  `QCoreApplication::setSetuidAllowed`. This avoids Qt aborting with
  “running setuid, this is a security hole” when PhotoHub sends configuration.
- Updated the vendored morfDeploy to 0.17.4 so the service account can traverse
  the helper directory.

## [0.9.1] - 2026-08-21

### Added

- CMake build reporting (`record_compile`) reports compilation durations to
  morfAnalytics for direct `cmake --build`, `morf upgrade`, and morfDeploy builds.

## [0.9.0] - 2026-08-21

### Added

- When PhotoHub submits an SMB source, `POST /api/v1/sources` uses the setuid
  `morfphoto-helper` to mount the share read-only, adds the share to the
  configured roots, and persists metadata without the password. Each
  workstation gets its own `/mnt/photos-<host>` mount.

## [0.8.1] - 2026-08-21

### Changed

- Updated the vendored morfDeploy to 0.17.3.

## [0.8.0] - 2026-08-20

### Added

- Updated the vendored morfDeploy to 0.14.0 for packaging with verified provenance.

## [0.7.2] - 2026-08-18

### Added

- `service.json` declares `exiftool` (Debian package `libimage-exiftool-perl`)
  as an optional dependency for the `exif` capability. morfDeploy 0.7.0 offers
  to install it during `deploy` or `install`. Without it, morfPhoto indexes
  files and leaves their EXIF fields empty until installation and reindexing.

## [0.7.1] - 2026-08-17

### Added

- `service.json` declares a `database` purge category so morfDeploy can remove
  the rebuildable index `photos.db` under `$STATE_DIRECTORY` via
  `service.py purge database` or `morf purge morfPhoto database`. Both support
  `--dry-run`. Original photos are preserved.

## [0.7.0] - 2026-08-17

### Added

- `/api/v1/photos/dataset` adds one `fingerprint` per photo, an FNV-1a hash
  of filename, size, and capture date that is stable across machines.
  morfAnalytics can use it to count a photo only once across libraries,
  even if it was indexed on multiple machines. The dataset exposes only
  the opaque hash. Existing consumers can ignore the additional column.

## [0.6.0] - 2026-08-17

### Added

- Selections can be marked `removable` for CDs, DVDs, and archive drives.
  morfPhoto keeps the files indexed when the media is absent, even if an SMB
  mount remains present but empty after ejection. Indexed files remain in
  morfAnalytics after ejection and service restart. An optional
  `volume_label` identifies the disk, such as “PHOTOS-2015.”
- `analytics_excluded` lets users omit selections from the analytical dataset
  and year, camera, lens, and focal length aggregates. Files stay indexed and
  searchable, and the exclusion is reversible. Raw catalog totals
  (`files_total/present/missing` and folders) describe the full index.
- `POST /api/v1/purge` permanently removes index rows in the
  `folder|year|camera|all` scopes. The service refuses a purge during indexing
  and leaves the original files intact.
- `POST /api/v1/folders` accepts `removable` and `volume_label`.
  `PATCH /api/v1/folders/{id}` accepts any subset of `enabled`, `removable`,
  `volume_label`, and `analytics_excluded`. Selection details expose the
  three new fields.

### Changed

- SQLite schema v4 adds `removable`, `volume_label`, and
  `analytics_excluded` to `folders`. Existing databases migrate with
  neutral defaults and retain their history.

## [0.5.7] - 2026-08-16

### Removed

- Removed `scripts/linux/deploy-config.sh`. Use
  `service.py config push --force` or `morf config deploy morfPhoto` on Linux
  and Windows to deploy repository configuration, back up the previous
  file, and restart the service. Both language editions of the README
  document the shared commands.

## [0.5.6] - 2026-08-15

### Added

- `scripts/linux/deploy-config.sh` copies `config/morfphoto.json` or the example
  to `/etc/morfsystem/morfphoto/morfphoto.json`, backs up the old file
  (`.bak-<date>`), shows the diff, and restarts the service. It replaces
  deployed configuration after changes such as a new root or
  `watch.interval_ms`. The script supports `--no-restart`, `--if-absent`,
  and `--help`, and can be tested without root via `MORF_SUDO` and
  `MORF_CONFIG_DIR`.

## [0.5.5] - 2026-08-15

### Changed

- Indexing is now on demand by default. `watch.interval_ms` changes from
  86400000 (daily) to `0`, disabling startup and periodic passes. Trigger
  indexing in PhotoHub or via `POST /api/v1/index`. A positive interval
  restores periodic scans. The example configuration and both README
  editions reflect the new default.

## [0.5.4] - 2026-08-15

### Changed

- The default automatic indexing interval increases from five minutes to
  one day (`watch.interval_ms` changes from 300000 to 86400000). This
  reduces background traversal and stat calls, particularly on network
  mounts. PhotoHub and `POST /api/v1/index` still support on-demand scans.

### Added

- A zero or negative `watch.interval_ms` disables startup and periodic
  indexing. Setting zero previously ran the timer continuously.
- `/api/v1/index/status` includes `watch` (`{auto, interval_ms}`) so clients
  can see whether periodic indexing is active and how often it runs.

## [0.5.3] - 2026-08-15

### Added

- During indexing, `/api/v1/index/status` exposes a `progress` object with
  `folders_total`, `folders_done`, cumulative `files_seen`, and
  `current_folder`. `Indexer` publishes progress at startup, at each folder
  and every 200 entries in larger folders. `PhotoModule` copies it under
  lock for the HTTP thread so PhotoHub can display a progress bar.

## [0.5.2] - 2026-08-14

### Fixed

- `HttpServer::reply()` waits for `bytesToWrite()` to reach zero before
  calling `disconnectFromHost()`. This applies the fix from
  `morfTemplateService` for responses previously truncated at the socket
  buffer size (about 20 KB).
- Updated vendored morfBeacon (`third_party/morf/beacon`) to 0.6.1 for the
  same fix in its `StatusServer` for large `/status` responses.

## [0.5.1] - 2026-08-14

### Added

- `/api/v1/photos/dataset` adds a `folders` dictionary mapping each
  `folder_id` to its label (or path when no label is set). Analytics clients
  can use it to filter and label by folder.

## [0.5.0] - 2026-08-14

### Added

- `GET /api/v1/photos/dataset` exports currently present photos for morfAnalytics
  to aggregate, cross-reference, and filter. The compact columnar response
  contains `taken_at`, camera, lens, type, focal length, 35 mm focal length,
  aperture, ISO, shutter speed in seconds, and folder. Dictionaries encode
  repeated camera, lens, and type labels. Values are raw and preserve
  `null` for missing EXIF. The protocol remains `morfphoto/1`.

## [0.4.0] - 2026-08-14

### Added

- Indexing tolerates a network source disappearing mid-scan, for example when
  an SMB host sleeps and the CIFS kernel timeout lasts up to about 180 seconds.
  Files are marked missing only if their root was scanned in full and still
  responds at the end. When a source disappears, indexed files are retained,
  the failure is logged at the `availability` stage, and selections for that
  root are skipped. Each root is probed once per pass.
- `probeAccessible` runs a potentially blocking stat on a worker thread with
  a deadline, so SMB/CIFS, NFS, or other remote mounts can be marked
  unavailable before the mount timeout expires.
- An unavailable root marks `index_runs.state` as `interrupted`. The API
  exposes it in `GET /api/v1/index/status` (`last_run.state`,
  `last_run.files_unavailable`) and in `GET /status` and `GET /modules`
  (`last_index_state`).
- SQLite schema v3 adds `index_runs.files_unavailable` and automatically
  migrates v2 databases. The API protocol remains `morfphoto/1`.

### Configuration

- `watch.availability_timeout_ms` sets the root probe deadline and defaults
  to 5000. See `config/morfphoto.example.json`.

## [0.3.2] - 2026-08-14

### Fixed

- Removed the inherited `template: true` flag so `morf.py install --services`
  installs morfPhoto. Updated `status_url` to the reserved port **8793**
  instead of 8901 so `morf doctor` stops reporting a false “installed but not
  running” error. Updated the service and systemd unit descriptions.

## [0.3.1] - 2026-08-14

### Changed

- Updated the vendored morfBeacon (`third_party/morf/beacon`) to 0.6.0,
  matching upstream `IMetricsProvider.h` and `StatusServer.cpp`. Behavior is
  unchanged.

## [0.3.0] - 2026-08-13

### Added

- ExifTool is an explicit runtime requirement. `service.py` leaves system
  package installation to the administrator. Without ExifTool, files were
  indexed and their metadata silently left empty.
- `ExifExtractor::probe` runs `exiftool -ver` once at startup and records
  availability.
- `GET /api/v1/index/status` and `GET /modules` expose an `exiftool` block
  (`{available, binary, detail}`). When ExifTool is unavailable, `last_error`
  reports how to install `libimage-exiftool-perl`. The protocol remains
  `morfphoto/1`.

### Documentation

- Both README editions describe ExifTool installation with
  `libimage-exiftool-perl` and how to configure it on Windows through PATH
  or the full `binary` path.
- `config/morfphoto.example.json` explains the dependency and what happens
  when it is absent.

## [0.2.0] - 2026-08-13

### Added

- `POST /api/v1/folders/{id}/restore` reinstates a soft-deleted folder and
  immediately rescans its files.
- `GET /api/v1/folders` returns `deleted_at` to distinguish removed folders
  from merely disabled folders. PhotoHub can display removed folders
  separately.

### Changed

- `DELETE /api/v1/folders/{id}` records when a folder is soft-deleted in
  `deleted_at`.
- `POST /api/v1/folders` restores a previously removed path instead of
  failing on the uniqueness constraint. Already monitored paths return
  a clear message.
- SQLite schema v2 adds `folders.deleted_at` and automatically migrates
  v1 databases. The API protocol remains `morfphoto/1`.

## [0.1.1] - 2026-08-11

### Added

- `GET /api/v1/roots` returns the allowed roots as defined in the
  configuration. PhotoHub uses them to guide users to paths that can
  be selected.

## [0.1.0] - 2026-08-11

First release. morfPhoto is a C++/Qt service based on morfTemplateService.
A Python prototype established the schema, API, and state model before
the C++ implementation.

### Added

- morfPhoto continually maintains a SQLite index of the monitored folders.
  It detects new, modified, and missing files, extracts metadata, and
  updates the index automatically. The service owns photo metadata for
  the morfSystem ecosystem.
- ExifTool runs via a persistent `QProcess` (`-stay_open`). EXIF values
  are stored as captured. Focal lengths of 49, 50, and 51 mm stay distinct
  and RAW and JPEG files have separate rows.
- Incremental indexing uses the path, size, and modification time to
  extract only new or modified files. Missing files are marked absent
  and retained in the index.
- Continuous monitoring uses configurable periodic reconciliation.
  Indexing runs one pass at a time and refuses overlapping requests.
- morfPhoto owns the SQLite database, migrates schemas via
  `PRAGMA user_version`, and uses WAL to support reads during indexing.
- The `/api/v1` HTTP API includes paginated, filtered `photos`,
  `photos/{id}`, `photos/summary`, `photos/{cameras,lenses,focals,years}`,
  `index` for asynchronous indexing, `index/status`, and `folders` for
  managing selections with history-preserving removal.
- Configured roots restrict where users can select monitored folders.
  The API returns 403 for selections outside those roots.
- morfSystem endpoints `/status` and `/healthz`, morfBeacon advertisements
  for `photo_index`, and reserved service port **8793**.
- Supports Windows, Linux x86_64, and Raspberry Pi (ARM64). Qt 6 and
  ExifTool are the external dependencies. morfBeacon is vendored.
- The headless smoke test (`test/smoke_main.cpp`, option
  `MORFPHOTO_BUILD_SMOKE`, via `ctest`) covers file type classification,
  root restrictions, EXIF mapping, and the indexing lifecycle without ExifTool.
