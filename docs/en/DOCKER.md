# Deploy Immage Accelerator with Docker

The image contains everything Immage Accelerator needs (Qt, the SQLite driver and ExifTool). It runs on `linux/amd64`
and `linux/arm64`, including most NAS devices.

## Quick install

On the NAS, over SSH, download the setup wizard and run it. It checks Docker,
asks a few questions, downloads the release files, starts the server and
prints a connection code for Immage:

```sh
curl -fsSLO https://github.com/Rhettus/immage-accelerator/releases/latest/download/install.sh
sh install.sh
```

To skip the download step, pipe it straight to the shell:
`curl -fsSL https://github.com/Rhettus/immage-accelerator/releases/latest/download/install.sh | sh`.
The wizard keeps your questions and defaults visible, and `--yes` accepts them all.

To move an existing deployment to a newer release, run `sh install.sh upgrade`
in the same folder. It keeps `.env`, the API key and the catalog volume. Run
`sh install.sh help` for the other commands (`reconfigure`, `status`, `show-key`)
and options.

## Manual install

The steps below set up the same deployment by hand.

## Requirements

- Docker with the Compose plugin (`docker compose version` should print a version).
- A photo directory on the host.

## 1. Get the files

For a fresh deployment, download the Compose file and environment template from the
`v0.17.1` source tag. Set the image explicitly in `.env` to pin the deployment to that release.

```sh
mkdir immage-accelerator && cd immage-accelerator
curl -fLO https://raw.githubusercontent.com/Rhettus/immage-accelerator/v0.17.1/docker-compose.yml
curl -fLo .env.example https://raw.githubusercontent.com/Rhettus/immage-accelerator/v0.17.1/.env.example
cp .env.example .env
printf '\nMORFPHOTO_IMAGE=ghcr.io/rhettus/immage-accelerator:0.17.1\n' >> .env
```

The image is `ghcr.io/rhettus/immage-accelerator:0.17.1`. The versioned Compose file defaults to that same image tag. Keep the published
port and API key private to your trusted network, or configure the TLS override.


If you already have a clone of this repository, copy [`docker-compose.yml`](../../docker-compose.yml) and
[`.env.example`](../../.env.example) into the deployment directory instead.

## 2. Configure

Edit `.env`:

| Setting | Required | Description |
|---------|----------|-------------|
| `PHOTOS_DIR` | Yes | Absolute path of the photo directory on the host. It must already exist. |
| `PUID`, `PGID` | No | Account the service runs as. It must be able to read `PHOTOS_DIR`. Default `1000`. |
| `MORFPHOTO_PORT` | No | Port published on the host. Default `8793`. |
| `MORFPHOTO_API_KEY` | No | Key that protects the API, in images with API key support. Empty means no key. |
| `MORFPHOTO_EXIF_WORKERS` | No | Number of concurrent ExifTool readers (1–4). Default `2`. |
| `MORFPHOTO_IMAGE` | No | Image to run, for example to pin a version. |

For older deployments, update `docker-compose.yml` with the `MORFPHOTO_EXIF_WORKERS`
environment entry before setting it in `.env`. Recreate the container after changing the value.
The `MORFPHOTO_*` environment names are retained as legacy identifiers for compatibility.

To find the right `PUID` and `PGID`, run `id` as a user who can read the photos:

```sh
id
# uid=1000(photos) gid=1000(photos) ...
```

To generate an API key:

```sh
openssl rand -hex 32
```

Keep `.env` private if it holds a key.

## 3. Start

```sh
docker compose pull
docker compose up -d
```

On first start, Immage Accelerator registers `/photos` and begins indexing. A large library can take a while, because
metadata is read from every photo. On later starts, the container serves the saved
index immediately. Live watching handles changes while it runs. A daily scan
catches changes made while it was stopped. To catch up sooner, request an
incremental scan with `POST /api/v1/index`.

## 4. Check that it works

```sh
docker compose ps                                       # STATUS should become "healthy"
curl http://127.0.0.1:8793/healthz                      # {"status":"ok"}
curl http://127.0.0.1:8793/api/v1/index/status          # indexing progress
curl http://127.0.0.1:8793/api/v1/photos/summary        # photo counters
```

If you set an API key, add it to API requests:

```sh
curl -H "Authorization: Bearer YOUR_KEY" http://127.0.0.1:8793/api/v1/photos/summary
```

## Optional HTTPS

Copy [`docker-compose.tls.yml`](../../docker-compose.tls.yml) into the deployment
directory. With an image that includes Caddy, this override serves HTTPS on the
published port (8793 by default) and keeps the Immage Accelerator backend on container
loopback. You can combine it with the thumbnail and CLIP overrides.

Set these values in `.env`:

| Setting | Description |
|---------|-------------|
| `MORFPHOTO_TLS_HOSTNAME` | DNS hostname covered by the certificate and used by Immage. |
| `MORFPHOTO_TLS_CERT_FILE` | Absolute host path to the PEM certificate chain, leaf certificate first. |
| `MORFPHOTO_TLS_KEY_FILE` | Absolute host path to the matching unencrypted PEM private key. |
| `MORFPHOTO_TLS_CA_FILE` | Optional absolute host path to a PEM CA bundle for the health check when using a private CA. By default the probe uses the image's system trust store. |

Compose mounts the files read-only. Grant the configured `PUID` and `PGID`
read access while keeping the private key restricted. Include the TLS override
in your Compose commands:

```sh
docker compose -f docker-compose.yml -f docker-compose.tls.yml up -d
docker compose -f docker-compose.yml -f docker-compose.tls.yml ps
curl https://photos.example.com:8793/healthz
```

Use `--cacert /path/to/ca.pem` for the curl check if your CA is private.
In Immage, set the Accelerator URL to `https://photos.example.com:8793`
with your hostname and published port, and keep the existing bearer key.
For a private CA, install the CA in the system trust store on each Immage
computer as well.

You manage certificate renewal. After replacing the files, recreate the
container to reload them, including files replaced by atomic rename. Use the
same set of Compose files as for deployment:

```sh
docker compose -f docker-compose.yml -f docker-compose.tls.yml up -d --force-recreate
```

### Use a Let’s Encrypt certificate on a private NAS

Use a hostname under a domain you control, such as `photos.example.net`.
Configure local or VPN DNS so that Immage computers resolve that hostname to
the NAS. The DNS-01 challenge verifies a public TXT record, so you can keep
the NAS private without forwarding any ports. [Let’s Encrypt DNS-01 documentation](https://letsencrypt.org/docs/challenge-types/#dns-01-challenge)

1. Install [Certbot](https://certbot.eff.org/) on the NAS or on an admin computer.
   Request the certificate, substituting your own hostname.

   ```sh
   sudo certbot certonly --manual --preferred-challenges dns -d photos.example.net
   ```

2. Add the TXT record Certbot displays at `_acme-challenge.photos.example.net`
   in your public DNS zone. Wait until the record is visible in public DNS
   before continuing in Certbot. Remove the challenge record after issuance.
3. Copy the contents of the issued `fullchain.pem` and `privkey.pem` to
   restricted files on the NAS. Certbot prints their paths after issuance.
   Set `MORFPHOTO_TLS_CERT_FILE` to the NAS path of `fullchain.pem` and
   `MORFPHOTO_TLS_KEY_FILE` to the NAS path of `privkey.pem`. Give the
   configured container user read access to both files. Leave
   `MORFPHOTO_TLS_CA_FILE` unset for Let’s Encrypt.
4. Start with the TLS override above. From an Immage computer, check
   `curl https://photos.example.net:8793/healthz` using your hostname and
   published port. Enter the same HTTPS URL, without `/healthz`, in Immage
   and keep your existing API key.

Certbot runs outside Immage Accelerator. To renew a manual certificate, repeat the
Certbot command and complete the new TXT challenge when prompted. Replace both
PEM files and recreate the container with the same Compose overrides. For
unattended renewal, use a Certbot DNS plugin for your provider and a deploy
hook that updates the NAS files and recreates the container after a successful
renewal. [Certbot DNS plugins and renewal hooks](https://eff-certbot.readthedocs.io/en/stable/using.html#renewing-certificates)

## Optional thumbnail cache

Keep the preview cache on the photo storage disk by setting
`MORFPHOTO_THUMBNAIL_DIR=/storage/morfphoto/thumbnail-cache` in `.env`.
Create this directory with write access for the service's configured UID/GID.
Copy `docker-compose.thumbnails.yml` to `docker-compose.override.yml` alongside
the main Compose file, then recreate the container. The override bind-mounts
the host directory at `/thumbnail-cache`. The index remains on `/data`.

When the cache is enabled, Immage Accelerator also warms it in the background from the
existing index. Warming starts without a client request, yields to indexing,
and stops adding previews to a full shard. A preview requested by a client
may evict an older entry. There are 4,096 shards, each limited to 2 MiB.
Immage Accelerator skips writes when the cache filesystem has less than 512 MiB
available. Set `MORFPHOTO_THUMBNAIL_WORKERS` in `.env` to choose one through
four background workers. The default is four. Index status reports the worker
count and the number of thumbnails checked and written since startup.

Warming also decodes TIFF, PNG and BMP photos that have no embedded preview. A
large scan takes a moment and its decode can use several times the file size in
memory, so with many 100 MB+ scans lower `MORFPHOTO_THUMBNAIL_WORKERS`. The
first start after upgrading revisits the whole library once.

## Migrate an existing morfPhoto deployment

The release keeps the existing Compose service name (`morfphoto`), container name,
named volume (`morfphoto-data`), port, data path, and `MORFPHOTO_*` environment
variables. These are legacy runtime identifiers and must remain unchanged so the
existing index and Immage configuration continue to work. Update the Compose file
from the `v0.17.1` source tag, or change its image setting to:

```yaml
image: ghcr.io/rhettus/immage-accelerator:0.17.1
```

Back up the database first (see [Back up the database](#back-up-the-database)),
then pull and recreate the service using the same Compose files and deployment
directory as before. This preserves the named volume. Keep any TLS, thumbnail, or
CLIP overrides in the command.

```sh
docker compose pull
docker compose up -d
```

The Immage application can keep using its existing Accelerator URL and bearer key.
No API path or response field names changed as part of the product rename.

## Roll back

Set the image to the last morfPhoto release tag you used, then pull and recreate
with the same Compose files. The database volume is retained. Back up the database
before migration; if the older binary cannot read a database after a schema
migration, stop the service and restore that backup before starting the old image.
Do not run both versions against the same database at once.

## Update

```sh
docker compose pull
docker compose up -d
```

The database is kept.

## Back up the database

```sh
docker compose stop
docker run --rm -v morfphoto-data:/data:ro -v "$PWD":/backup debian:trixie-slim \
    tar czf /backup/morfphoto-data.tar.gz -C /data .
docker compose start
```

## Remove

```sh
docker compose down      # removes the container and keeps the database
docker compose down -v   # also deletes the database
```

Your photos are never modified or deleted.

## Limitations

- The photo directory is mounted read-only, so `PUT` and `DELETE /api/v1/context` return an error. Existing
  `.morfphoto.json` files are still read.
- SMB sources (`POST /api/v1/sources`) are not available in the container. Mount the share on the host and
  point `PHOTOS_DIR` at it instead.
- LAN announcement through morfBeacon is turned off.

## Troubleshooting

| Symptom | What to do |
|---------|------------|
| `Set PHOTOS_DIR in .env` | `.env` is missing, or it is not in the same directory as `docker-compose.yml`. |
| The bind mount fails at start | `PHOTOS_DIR` does not exist on the host. |
| No photos are found | Check that `PUID` and `PGID` can read `PHOTOS_DIR`, then read `docker compose logs morfphoto`. |
| The port is already in use | Change `MORFPHOTO_PORT` in `.env`, then run `docker compose up -d`. |
| `docker compose pull` is denied | The image is private or the name is wrong. Check `MORFPHOTO_IMAGE`. |
