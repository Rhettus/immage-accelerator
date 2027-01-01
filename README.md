# Immage Accelerator

[![Version](https://img.shields.io/badge/version-0.19.0-blue)](CHANGELOG.md)
![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus)
![Qt](https://img.shields.io/badge/Qt-6-41CD52?logo=qt)
![Build](https://img.shields.io/badge/CMake-3.21+-064F8C?logo=cmake)
![License](https://img.shields.io/badge/License-GPL--3.0--only-blue)

**Immage Accelerator is the local photo-library indexing service used by Immage.** It builds a searchable metadata index and exposes it through a stable HTTP API.

This repository is the standalone server project: [Rhettus/immage-accelerator](https://github.com/Rhettus/immage-accelerator). It continues the work of [morfPhoto](https://github.com/morfredus/morfphoto); internal service names, configuration keys, routes, and storage identifiers retain their legacy `morfphoto` names for compatibility.

It is a **permanent service**: as long as it runs it owns the photo metadata and
serves it over HTTP. It reconciles the configured folders - detecting new, modified
and missing files and extracting their metadata with ExifTool - **on demand by
default**, or on a periodic schedule when `watch.interval_ms` sets one. The database
is not an export of the folders: it is their representation. Immage Accelerator produces **no business analysis**: grouping, deduplication and interpretation belong to a separate
layer (morfAnalytics).

## What it does

- **Indexes a local photo library.** Configured roots are walked recursively; the
  `(path, size, mtime)` triple decides what needs re-processing (no full hashing).
- **Extracts EXIF via ExifTool** (`QProcess`, persistent `-stay_open` mode) and
  stores values **raw**: 49, 50 and 51 mm stay 49, 50 and 51; a RAW and its JPEG
  are two distinct rows. Shutter speed is kept both as `1/250` and in seconds.
  Set `exiftool.workers` to 1–4 concurrent EXIF readers during indexing.
  `MORFPHOTO_EXIF_WORKERS` overrides it. The NAS image defaults to two readers.
- **Indexes on demand by default**: `watch.interval_ms` defaults to `0`, meaning no
  background pass runs - the database updates only when asked (PhotoHub button or
  `POST /api/v1/index`), for zero background pressure on the machine. Set a positive
  cadence (e.g. `86400000`, once a day) to run periodic reconciliation. With a
  positive cadence, set `watch.scan_on_startup` to `false` to skip the immediate
  pass and serve the saved index while waiting for the first scheduled scan.
  One pass runs at a time. Concurrent requests are refused.
- **Never destroys implicitly**: a vanished file is marked missing; removing a
  folder is a soft retire that preserves its history. Permanent deletion exists
  (`POST /api/v1/purge`, by folder, year, camera or all), but it stays an **explicit**,
  confirmed action, never automatic.
- **Handles removable media** (CD/DVD, archive disks). A selection flagged removable
  never has its photos marked missing while the medium is absent - even if the mount
  point stayed present but empty (the ejected-CD trap). Burned photos therefore remain
  in the database and in morfAnalytics, medium removed and after a restart. An optional
  volume label helps recognise the disk.
- **Separates analysis from preservation**: a selection can be taken out of analytics
  (`analytics_excluded`) without erasing its data - reversible at any time.
- **Tolerates a disappearing remote source**: a root may be a network mount
  (SMB/CIFS, NFS...) that becomes unreachable mid-pass. Immage Accelerator does not mistake an
  absent source for deletion: a file is only marked missing when its root was scanned
  to completion reliably. Otherwise the pass is cleanly interrupted
  (`last_run.state = interrupted`), already-indexed files stay, and a later pass
  resumes when the source returns. The accessibility-probe timeout is configurable
  (`watch.availability_timeout_ms`).
- **Serves a stable HTTP API** and announces itself on the LAN via morfBeacon with
  the `photo_index` capability.

## HTTP contract (`/api/v1`)

```
GET  /status                     rich diagnostic (morfBeacon-compatible)
GET  /healthz                    liveness
GET  /api/v1/photos              paginated + filtered list (year, camera, lens, type, folder, directory, state)
GET  /api/v1/photos/{id}         one file
GET  /api/v1/photos/summary      global counters
GET  /api/v1/photos/cameras|lenses|focals|years
POST /api/v1/index               trigger a pass (async): {"mode":"incremental|full"}
GET  /api/v1/index/status        indexing state + last run
                                 (progress.phase, files_seen, files_total, files_total_final, percent;
                                  percent adapts until files_total_final is true)
GET  /api/v1/folders             watched selections
POST /api/v1/folders             declare a selection (403 outside an allowed root); optional removable, volume_label
PATCH  /api/v1/folders/{id}      update enabled, removable, volume_label, analytics_excluded (any subset)
DELETE /api/v1/folders/{id}      soft retire (history preserved)
GET  /api/v1/contexts            directories + photographic context (filter ?status=qualified|unqualified|invalid)
GET  /api/v1/context             one directory's context (?directory=...); unqualified if no valid .morfphoto.json
PUT  /api/v1/context             write .morfphoto.json: {directory, context, subject, motif?, description?} (context+subject required)
DELETE /api/v1/context           remove .morfphoto.json (?directory=...): the folder becomes unqualified again
GET  /api/v1/thumbnail           image/jpeg thumbnail of a file (?path=...); embedded preview via exiftool (JPEG and RAW) or decoded pixels (TIFF, PNG, BMP), up to 400 × 400 pixels
GET  /api/v1/thumbnail/variant   on-demand preview (?path=...&edge=800|1600|2400), cached by size
GET  /api/v1/thumbnail/edited    thumbnail of an edited photo uploaded by Immage (?path=...&version=&edge=&renderer=); 404 once the photo or its sidecar changed
GET  /api/v1/thumbnail/edited/changes    the edited thumbnails kept, in the order they came (?feed=&since=&limit=)
PUT  /api/v1/thumbnail/edited    upload one (JPEG body, 1 MiB at most); needs an API key. See docs/en/DOCKER.md
GET  /api/v1/roots               allowed roots (config + validated SMB mounts)
GET  /api/v1/sources             pushed SMB sources (+ mounted, reachable)
GET  /api/v1/sources/ready       privileged helper startable
POST /api/v1/sources             mount a Windows share under /mnt/photos_<hostname>
POST /api/v1/purge               PERMANENT deletion: {"scope":"folder|year|camera|all","value":...}
```

Allowed roots are declared in the configuration; selections managed through the API
always stay inside them.

### API key

The API is open by default. To protect it, set a key with the `MORFPHOTO_API_KEY` environment variable or
`api_key` in the configuration (the environment variable wins). Every `/api/` request must then send it:

```sh
curl -H "Authorization: Bearer YOUR_KEY" http://127.0.0.1:8793/api/v1/photos/summary
```

A missing or wrong key returns `401`. `/healthz`, `/status` and `/modules` stay open for monitoring. HTTP is
not encrypted, so use a TLS reverse proxy if the port is reachable beyond a trusted network.

## Build

Needs **Qt 6** (Core, Network, Sql, Concurrent) and, at runtime, **ExifTool**.
morfBeacon is vendored under `third_party/morf/beacon`.

**ExifTool is a required runtime dependency**, and `service.py` does not install it
(it is a system package, not something the build produces). Without it the service
still runs and still indexes files, but every metadata extraction fails and the EXIF
columns stay empty (no cameras, lenses or years). Install it from your distribution:

```sh
sudo apt install libimage-exiftool-perl   # Debian, Ubuntu, Raspberry Pi OS
```

TIFF thumbnails also need Qt's TIFF reader, a plugin loaded at run time. Without it
TIFF photos that have no embedded preview get no server thumbnail (PNG and BMP are
built into Qt):

```sh
sudo apt install qt6-image-formats-plugins   # Debian, Ubuntu, Raspberry Pi OS
```

On Windows, install ExifTool and either put `exiftool.exe` on the `PATH` or point
`modules[].exiftool.binary` in the configuration at its full path. Once installed,
`GET /api/v1/index/status` reports `exiftool.available: true`; if it is missing, the
same endpoint says so in `last_error`.

```sh
cmake --preset mingw        # or linux / linux-arm64
cmake --build --preset mingw
```

## Library API (EXIF + XMP)

Set `xmp.enabled` to `true` in the module configuration to index EXIF and XMP together, including darktable
sidecars, keywords, colour labels, ratings, rejected state, edit status and virtual copies. Sidecars are read
only. The next pass reads each photo once, and extra formats such as CRW, SR2, AVIF and JXL are indexed too.

The library also indexes MOV, MP4, M4V, MTS, M2TS, AVI, WebM and MKV during normal scans.
Video entries include available container metadata and one version with XMP metadata. A sidecar
such as `clip.MOV.xmp` takes precedence over `clip.xmp`. In listings and the change feed,
`file_type` is `video`, `kind` is `VIDEO`, and `file_ext` is the uppercase extension.
Use `kind=VIDEO` for all videos or `kind=MOV` for a specific format. Immage plays a video
through its configured local path mapping.

```
GET /api/v1/library          filtered files, each with its nested versions
GET /api/v1/library/facets   filterable values with counts
GET /api/v1/library/{id}     one file, with raw_exif and raw_xmp
GET /api/v1/library/changes  what changed after a cursor (delta feed for local mirrors)
```

Filters: `min_rating`, `rejected` (`hide`, `only`), `edited` (`edited`, `unedited`), `labels` (bits: red 1, yellow 2,
green 4, blue 8, purple 16), `unlabeled`, `taken_from`, `taken_to`, `folder_path`, `recursive`, `filename`, and the
repeatable `kind`, `camera`, `body`, `lens`, `keyword`, `iso`, `aperture`, `focal`, `shutter`. All conditions must
match the same version, and `matched_versions` lists the ones that did.

Library responses include `first_seen_at`, the date Immage Accelerator first indexed the file, plus
`original_width` and `original_height` in source pixels when available. Each version includes nullable
`publisher` and `notes` from its XMP metadata. Existing entries receive these fields as their originals
and sidecars are scanned again.

### Change feed

A client that keeps a local copy of the catalogue reads `GET /api/v1/library/changes` instead of re-reading
`/library`. Every real change to a file (new, modified, sidecar or keyword change, gone missing, back, folder
removed, purged) gets the next number of a persistent counter, taken in the same transaction that writes it, so
numbers follow commit order. A pass that finds nothing new changes nothing.

```
GET /api/v1/library/changes?after_seq=S&after_id=I&limit=N
```

Items come ordered by `(seq, id)`, strictly after the cursor `(after_seq, after_id)` (both default to 0). `limit`
defaults to 500 and is at most 1000. Page with the cursor, not with `seq` alone: many files can share one `seq`.

```json
{ "catalog_id": "3f9c1a7e5b2d4c80", "high_water": 912345,
  "next": { "seq": 901000, "id": 77 },
  "items": [
    { "id": 42, "seq": 900001, "state": "present", "path": "/photos/a.ARW", "...": "every /library field, all versions" },
    { "id": 43, "seq": 900002, "state": "missing", "path": "/photos/b.ARW" },
    { "id": 44, "seq": 900003, "state": "deleted", "path": "/photos/c.ARW" } ] }
```

- `present` items are whole files, with every field `/library` returns and the complete current `versions`
  list: replace what you hold for that id. `missing` covers files that disappeared and files of a removed
  folder. `deleted` is a purged file (a tombstone): drop it.
- `next` is the cursor of the following page, or `null` when this page reaches the end. Everything up to
  `high_water` has then been delivered: keep `(after_seq=high_water, after_id=9223372036854775807)` to resume.
  All of it is read in one transaction, so a pass writing at the same time cannot make a page skip a row.
- `catalog_id` identifies the catalogue. It changes when the database is reset (`purge` scope `all`) or
  recreated; a client holding another one must discard its copy and start from 0.
- The response carries `ETag: "chg-<catalog_id>-<high_water>"`; `If-None-Match` with it answers `304`.
  `GET /api/v1/index/status` also reports `catalog_id` and `high_water`, enough to tell a copy is current.
- Same authentication, compression and error shape as `/library`; `404 library_disabled` without `xmp.enabled`.

## Run

```sh
./build-mingw/service/morfphoto.exe --config config/morfphoto.json
curl http://127.0.0.1:8793/api/v1/photos/summary
```

## Near-real-time updates (Linux)

Set `watch.realtime` to `true` in the module configuration to update the database within seconds of a photo
being added, changed, renamed or removed. Immage Accelerator watches the selections with inotify and runs its normal
incremental pass on the affected selection, after `watch.debounce_ms` of quiet (default `2000`). It is off by
default. `GET /api/v1/index/status` reports the state under `watch.realtime`.

Network mounts (SMB, NFS) are not watched, because inotify cannot see changes made by other machines. Each
directory uses one watch: if `fs.inotify.max_user_watches` is too low, raise it with `sysctl`.

## Install as a service

```sh
# Any platform: Linux, Windows, Raspberry Pi
sudo ./service.py install      # build if needed, install, start
sudo ./service.py update       # rebuild, replace the binary, restart
sudo ./service.py uninstall    # deregister, keeping your configuration
./service.py status            # what the system says about it
```

Deployment is vendored under `third_party/morf/morfdeploy`; resynchronise the
vendored copies with `scripts/sync-morf.sh`.

To **redeploy the configuration** to `/etc/morfsystem/morfphoto/` after editing it
(a root, `watch.interval_ms`, ExifTool path...), without a full rebuild, use the
parc's unified command (backs up a timestamped copy, then restarts; Linux and
Windows alike):

```sh
sudo ./service.py config push --force     # or, from the parc root: morf config deploy morfPhoto
```

Unlike `service.py update` (which only adds missing keys, never overwrites), `config
push` replaces the deployed file with the one from the repo - keep a real
`config/morfphoto.json` in your clone, with your roots, as the deployed reference.
(Use `service.py config` with no mode to only add a new version's keys while keeping
your settings.)

## Run with Docker

The published image is `ghcr.io/rhettus/immage-accelerator:0.19.0` for `linux/amd64` and `linux/arm64`. See the
[Docker deployment guide](docs/en/DOCKER.md) for a fresh install, migration from morfPhoto, and rollback instructions. Enable HTTPS on the
published port with the optional [TLS override](docs/en/DOCKER.md#optional-https).

## License

GPL-3.0-only - © 2026 morfredus (Frédéric Biron).

### Experimental semantic search on the NAS

Add `docker-compose.clip.yml` to the Compose files used for the deployment.
Set `MORFPHOTO_CLIP_DIR` in `.env` to a writable directory on NAS storage,
for example `/storage/morfphoto/clip`. The directory must already exist and be
writable by the configured PUID and PGID. Set `MORFPHOTO_CLIP_THREADS` to a
number from 1 to 16 to change the CPU thread budget (default 1).

Place the pinned Xenova CLIP assets in `$MORFPHOTO_CLIP_DIR/model` before
recreating the container. Use revision
`6b7c523703ae26e39be4b03774966f8571c7f523` of
[clip-vit-base-patch32](https://huggingface.co/Xenova/clip-vit-base-patch32)
and preserve the paths `tokenizer.json`, `onnx/text_model.onnx`, and
`onnx/vision_model.onnx`. The worker verifies all three files at startup.
The models and embedding database live on the same NAS mount.

Keep the thumbnail override in your Compose command if it is already in use.
The CLIP worker can use those JPEGs and fetches a preview when one is missing.
Check the `clip` object of the authenticated `GET /api/v1/index/status`
response for progress. Authenticated clients can query originals with
`POST /api/v1/search/semantic`, passing `text`, `folder_path`, and optionally
`recursive`, `filters`, `size`, and the previous response's `next` cursor.

Send exactly one query: a non-empty `text`, or a `vector` (a JSON array of 512
floats, the CLIP embedding of an image or text from the same model). A vector
must have 512 finite values and a non-zero norm; it is L2-normalized before
ranking, like text queries. Anything else returns 400
`invalid_semantic_query`. The optional `exclude_path` (an absolute server path,
in the same path space as `folder_path`) removes that photo from the results
and from `eligible`; it works with text or a vector, for example to leave the
photo itself out of a "more like this" search. Cursors are tied to the query,
including the vector and `exclude_path`, and are refused for any other.

`POST /api/v1/search/embedding` with `{"path": "<absolute server path>"}`
returns a photo's stored embedding as `{"vector": [...], "model_revision": "...",
"embedding_version": "..."}`, so a client can use it as a `vector` query or
compare it with its own index (scores are comparable between clients using the
same `model_revision`). It needs the same authentication as semantic search and
never computes an embedding on request. A path that is not in the catalog or not
present returns 404 and a photo with no current embedding yet returns 409; both
bodies are `{"error":"seed-not-indexed","message":"..."}`.

Clients can detect both from the `clip` object of `GET /api/v1/index/status`:
`clip.semantic_vector` is `true` and `clip.model_revision` names the model
revision.

Range bounds go in `filters` as numbers: `iso_min`/`iso_max`, `aperture_min`/`aperture_max`,
`focal_min`/`focal_max` (millimeters), `shutter_min`/`shutter_max` (seconds), and
`megapixels_min`/`megapixels_max`. Bounds are inclusive. A bound of 0 or an absent
bound is open. Values are compared as the app displays them: focal length and ISO to
the whole number, aperture and megapixels to 0.1, shutter to 0.1 s at 0.3 s and longer
and to 1/n below that. Add `focal_35mm: true` to compare focal lengths as 35 mm
equivalents; a photo without a usable equivalent uses its real focal length. A photo
without a recorded value fails any bound on that setting. Bounds must be finite
numbers of 0 or more; anything else returns 400 `invalid_semantic_query`. Megapixel
bounds need a catalog with the original image size (schema 12 or later). Send range
bounds only when `clip.filter_ranges` is `true`; older servers reject the unknown keys.

Grid thumbnails fit within 400 × 400 pixels. Immage Accelerator prefers a larger
embedded camera preview when the small thumbnail cannot fill that size, keeps
the aspect ratio, and never enlarges smaller previews. After an upgrade,
background warming revisits indexed photos and gradually replaces their older
thumbnail files within the existing cache budget.

TIFF, PNG and BMP photos usually have no embedded preview, or only a tiny one, so
Immage Accelerator decodes their pixels (the first image of a multi-page TIFF) and
scales them down, also for the larger thumbnail variants. 16-bit and floating-point
images are converted to 8-bit and transparency is flattened on white. Camera RAW
files, including TIFF-based ones such as NEF and DNG, keep using their embedded
preview. Decoding a large scan reads the whole file and can use several times its size in
memory; background warming does this ahead of time. TIFF decoding needs the Qt TIFF
plugin (`qt6-image-formats-plugins`; included in the Docker image).

The `thumbnails.cached` index-status counter reports JPEG files currently on
thumbnail-cache storage, including files written before the last container
restart. Immage Accelerator refreshes the count in the background about every 30 seconds
while thumbnail warming is available.

### Face detection on the NAS

Add `docker-compose.faces.yml` to the Compose files used for the deployment.
Set `MORFPHOTO_FACES_DIR` in `.env` to a writable directory on NAS storage,
for example `/storage/morfphoto/faces`. The directory must already exist and be
writable by the configured PUID and PGID.

By default (`MORFPHOTO_FACES_DOWNLOAD=1`), the container downloads the pinned
YuNet (`face_detection_yunet_2023mar.onnx`) and SFace
(`face_recognition_sface_2021dec.onnx`) models (~39 MB total, verified by
SHA-256) into `$MORFPHOTO_FACES_DIR/models/` on first startup. Set
`MORFPHOTO_FACES_DOWNLOAD=0` for offline deployments and place those files
there manually. Optional tuning variables: `MORFPHOTO_FACES_THREADS` (default
`1`), `MORFPHOTO_FACES_DETECT_SIZE` (`1024`, `1600`, or `2048`), and
`MORFPHOTO_FACES_RECOGNIZER` (`sface` default; `arcface` requires placing
`w600k_r50.onnx` in `$MORFPHOTO_FACES_DIR/models/`).

When CLIP is also enabled, face detection waits until CLIP finishes warming so
both do not compete for NAS CPU/RAM and faces immediately receive CLIP
`person_share` scores. Check the `faces` object of `GET /api/v1/index/status`
for progress. Clients sync changes via `GET /api/v1/faces/changes?since=<seq>`,
query single photos via `POST /api/v1/faces/photo`, and fetch face crops via
`GET /api/v1/faces/crop`.
