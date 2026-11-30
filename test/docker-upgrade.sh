#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail

# Run only on a disposable Docker host. Compose intentionally uses the
# production volume and container names to exercise the real upgrade path.
if docker volume inspect morfphoto-data >/dev/null 2>&1 ||
   docker container inspect morfphoto >/dev/null 2>&1; then
    echo "An existing deployment uses the test volume or container name" >&2
    exit 1
fi

repo="$(cd "$(dirname "$0")/.." && pwd)"
fixture="$(mktemp -d)"
export PHOTOS_DIR="$fixture/photos"
export MORFPHOTO_PORT=18793
export MORFPHOTO_API_KEY="$(openssl rand -hex 32)"
export MORFPHOTO_THUMBNAIL_DIR="$fixture/thumbnails"
export MORFPHOTO_CLIP_DIR="$fixture/clip"
export MORFPHOTO_TLS_HOSTNAME=localhost
export MORFPHOTO_TLS_CERT_FILE="$fixture/chain.pem"
export MORFPHOTO_TLS_KEY_FILE="$fixture/key.pem"
export MORFPHOTO_TLS_CA_FILE="$MORFPHOTO_TLS_CERT_FILE"
export PUID="$(id -u)" PGID="$(id -g)"
old_image=ghcr.io/rhettus/morfphoto:sha-4d7cc59
new_image="ghcr.io/rhettus/immage-accelerator:$(tr -d '[:space:]' < "$repo/VERSION")"
export MORFPHOTO_IMAGE="$old_image"

base_compose=(docker compose --project-name accelerator-upgrade
    -f "$repo/docker-compose.yml" -f "$repo/docker-compose.thumbnails.yml")
compose=("${base_compose[@]}")
scheme=http
cleanup() {
    local result=$?
    if (( result != 0 )); then
        "${compose[@]}" logs --tail 100 || true
    fi
    "${compose[@]}" down --volumes || true
    rm -rf -- "$fixture"
}
trap cleanup EXIT

mkdir -p "$PHOTOS_DIR" "$MORFPHOTO_THUMBNAIL_DIR" "$MORFPHOTO_CLIP_DIR"
chmod 755 "$fixture"
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost \
    -addext subjectAltName=DNS:localhost -keyout "$MORFPHOTO_TLS_KEY_FILE" \
    -out "$MORFPHOTO_TLS_CERT_FILE"
convert -size 48x32 xc:steelblue "$PHOTOS_DIR/test.jpg"

api() {
    curl --silent --show-error --fail --max-time 5 --cacert "$MORFPHOTO_TLS_CA_FILE" \
        --header "Authorization: Bearer $MORFPHOTO_API_KEY" \
        "$scheme://localhost:$MORFPHOTO_PORT$1"
}

start_image() {
    export MORFPHOTO_IMAGE="$1"
    scheme="$2"
    compose=("${base_compose[@]}")
    if [ "$scheme" = https ]; then
        compose+=(-f "$repo/docker-compose.tls.yml")
    fi
    "${compose[@]}" pull
    "${compose[@]}" up -d --force-recreate
    for ((i = 0; i < 90; i++)); do
        if api /api/v1/index/status 2>/dev/null | jq -e '.high_water > 0' >/dev/null; then
            return 0
        fi
        if [ "$(docker inspect --format '{{.RestartCount}}' morfphoto)" -ge 2 ]; then
            break
        fi
        sleep 2
    done
    echo "Catalog did not become ready for $1" >&2
    return 1
}

feed=/api/v1/library/changes
thumbnail="/api/v1/thumbnail?path=%2Fphotos%2Ftest.jpg"
cached_thumbnail="/api/v1/thumbnail/cached?path=%2Fphotos%2Ftest.jpg"
start_image "$old_image" http
before="$(api "$feed")"
catalog="$(jq -er '.catalog_id | select(length > 0)' <<<"$before")"
sequence="$(jq -er '.high_water | select(. > 0)' <<<"$before")"
api "$thumbnail" > "$fixture/thumbnail.jpg"
test -s "$fixture/thumbnail.jpg"
for ((i = 0; i < 15; i++)); do
    if api "$cached_thumbnail" > /dev/null 2>&1; then
        break
    fi
    sleep 1
done
api "$cached_thumbnail" | cmp "$fixture/thumbnail.jpg"

verify_catalog() {
    api "$feed?after_seq=$sequence&after_id=0" |
        jq -e --arg catalog "$catalog" --argjson sequence "$sequence" \
            '.catalog_id == $catalog and .high_water >= $sequence' >/dev/null
    # The cached-only endpoint cannot generate a replacement on a cache miss.
    api "$cached_thumbnail" | cmp "$fixture/thumbnail.jpg"
    local unauthenticated_status
    unauthenticated_status="$(curl --silent --show-error --max-time 5 \
        --cacert "$MORFPHOTO_TLS_CA_FILE" -o /dev/null -w '%{http_code}' \
        "$scheme://localhost:$MORFPHOTO_PORT/api/v1/index/status")"
    test "$unauthenticated_status" = 401
}

start_image "$new_image" https
verify_catalog
start_image "$old_image" http
verify_catalog

# A new installation must create its own catalog with the same Compose files.
"${compose[@]}" down --volumes
export MORFPHOTO_THUMBNAIL_DIR="$fixture/fresh-thumbnails"
mkdir "$MORFPHOTO_THUMBNAIL_DIR"
start_image "$new_image" https
api "$feed" | jq -e --arg catalog "$catalog" '.catalog_id != $catalog' >/dev/null
