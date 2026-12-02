#!/bin/sh
# Immage Accelerator Docker entrypoint.
# SPDX-License-Identifier: GPL-3.0-only
set -eu

# Root uniquement le temps d'attribuer le volume au compte demande, puis on l'abandonne.
if [ "$(id -u)" = "0" ]; then
    PUID="${PUID:-1000}"
    PGID="${PGID:-1000}"
    if [ "$PUID" -eq 0 ]; then
        echo "Immage Accelerator: PUID must be a non-root UID" >&2
        exit 1
    fi
    if [ "$(stat -c %u:%g /data)" != "$PUID:$PGID" ]; then
        chown -R "$PUID:$PGID" /data
    fi
    # NAS folders created by Docker are root-owned. Hand over only the folder itself;
    # the service creates the files inside it as PUID.
    for dir in "${MORFPHOTO_THUMBNAIL_CACHE_DIR:-}" "${MORFPHOTO_CLIP_DIR:-}"; do
        if [ -n "$dir" ] && [ -d "$dir" ] && [ "$(stat -c %u:%g "$dir")" != "$PUID:$PGID" ]; then
            chown "$PUID:$PGID" "$dir" || true
        fi
    done
    export HOME=/data
    exec setpriv --reuid="$PUID" --regid="$PGID" --clear-groups "$0" "$@"
fi

MORFPHOTO_BACKEND_PORT=8793
if [ "${MORFPHOTO_TLS:-0}" = 1 ]; then
    MORFPHOTO_BACKEND_PORT=8794
    hostname="${MORFPHOTO_TLS_HOSTNAME:-}"
    case "$hostname" in
        ""|*[!A-Za-z0-9.-]*|[.-]*|*[.-]|*..*)
            echo "Immage Accelerator: set MORFPHOTO_TLS_HOSTNAME to the certificate's DNS hostname" >&2
            exit 1
            ;;
    esac
    for file in /run/morfphoto-tls/cert.pem /run/morfphoto-tls/key.pem; do
        if [ ! -f "$file" ] || [ ! -r "$file" ]; then
            echo "Immage Accelerator: $file must be readable by UID $(id -u)" >&2
            exit 1
        fi
    done
    if [ "${MORFPHOTO_TLS_CUSTOM_CA:-0}" = 1 ] && [ ! -r /run/morfphoto-tls/ca.pem ]; then
        echo "Immage Accelerator: the TLS CA bundle must be readable by UID $(id -u)" >&2
        exit 1
    fi
    if ! caddy validate --config /etc/morfsystem/morfphoto/Caddyfile --adapter caddyfile; then
        echo "Immage Accelerator: check the mounted TLS certificate chain and matching private key" >&2
        exit 1
    fi
fi
export MORFPHOTO_BACKEND_PORT
BASE_URL="http://127.0.0.1:$MORFPHOTO_BACKEND_PORT"
MARKER="/data/.photos-registered"

# Percent-encode a value for the connection code. Unreserved characters stay as they are;
# every other byte becomes %XX. The subshell keeps the C locale to the encoding only.
url_encode() (
    export LC_ALL=C
    rest="$1"
    out=""
    while [ -n "$rest" ]; do
        c="${rest%"${rest#?}"}"
        rest="${rest#?}"
        case "$c" in
            [A-Za-z0-9._~-]) out="$out$c" ;;
            *) out="$out$(printf '%%%02X' "'$c")" ;;
        esac
    done
    printf '%s\n' "$out"
)

# MORFPHOTO_API_KEY=generate keeps one key in /data/api-key, created on the first start.
# This runs as PUID, so the file is owned by the account that reads it.
KEY_FILE=/data/api-key
generate_key() {
    if command -v openssl >/dev/null 2>&1; then
        openssl rand -hex 32
    else
        od -An -tx1 -N32 /dev/urandom | tr -d ' \n'
    fi
}
if [ "${MORFPHOTO_API_KEY:-}" = generate ]; then
    key=""
    if [ -f "$KEY_FILE" ]; then
        key="$(tr -d ' \t\r\n' < "$KEY_FILE")"
    fi
    if [ -z "$key" ]; then
        key="$(generate_key)"
        if [ "${#key}" -ne 64 ]; then
            echo "Immage Accelerator: could not generate an API key" >&2
            exit 1
        fi
        if ! ( umask 077 && printf '%s\n' "$key" > "$KEY_FILE.tmp" && mv -f "$KEY_FILE.tmp" "$KEY_FILE" ); then
            echo "Immage Accelerator: could not write $KEY_FILE" >&2
            exit 1
        fi
        echo "Immage Accelerator: created an API key in $KEY_FILE"
    fi
    MORFPHOTO_API_KEY="$key"
    export MORFPHOTO_API_KEY
fi

# Print the connection code for Immage. Without a public address the container cannot
# know the NAS address, so the user types it into Immage and pastes only the key.
if [ -n "${MORFPHOTO_API_KEY:-}" ]; then
    public_url="${MORFPHOTO_PUBLIC_URL:-}"
    if [ -z "$public_url" ] && [ "${MORFPHOTO_TLS:-0}" = 1 ]; then
        public_url="https://$MORFPHOTO_TLS_HOSTNAME:8793"
    fi
    if [ -n "$public_url" ]; then
        echo "Immage Accelerator connection code: immage-accelerator:?url=$(url_encode "$public_url")&key=$(url_encode "$MORFPHOTO_API_KEY")&root=%2Fphotos"
    else
        echo "Immage Accelerator: set MORFPHOTO_PUBLIC_URL to the address Immage uses, such as http://192.168.1.20:8793, to get a connection code here."
        echo "Immage Accelerator: or enter that address in Immage and paste only this key: $MORFPHOTO_API_KEY"
    fi
fi

for dir in "${MORFPHOTO_THUMBNAIL_CACHE_DIR:-}" "${MORFPHOTO_CLIP_DIR:-}"; do
    if [ -n "$dir" ] && { [ ! -d "$dir" ] || [ ! -w "$dir" ]; }; then
        echo "Immage Accelerator: $dir is not writable by UID $(id -u) GID $(id -g); set PUID and PGID to the owner of that folder on the host" >&2
    fi
done

# Print the HTTP status. Pass the key via stdin to keep it out of the process list.
api() {
    if [ -n "${MORFPHOTO_API_KEY:-}" ]; then
        printf 'header = "Authorization: Bearer %s"\n' "$MORFPHOTO_API_KEY" |
            curl -s -o /dev/null -w '%{http_code}' -K - -X POST \
                -H 'Content-Type: application/json' -d "$2" "$BASE_URL$1"
    else
        curl -s -o /dev/null -w '%{http_code}' -X POST \
            -H 'Content-Type: application/json' -d "$2" "$BASE_URL$1"
    fi
}

# Register /photos on first startup. Record it on the data volume so a deliberate
# removal is respected on later starts.
register_photos() {
    tries=0
    until curl -fs "$BASE_URL/healthz" >/dev/null 2>&1; do
        tries=$((tries + 1))
        [ "$tries" -lt 60 ] || { echo "Immage Accelerator: service could not be reached" >&2; return 0; }
        sleep 1
    done

    code="$(api /api/v1/folders '{"path":"/photos","label":"photos"}' || true)"
    if [ "$code" != "201" ]; then
        echo "Immage Accelerator: could not register /photos (HTTP $code)" >&2
        return 0
    fi
    : > "$MARKER"

    # 409 : la passe de demarrage tourne encore, on reessaie brievement.
    tries=0
    while [ "$tries" -lt 30 ]; do
        code="$(api /api/v1/index '{"mode":"incremental"}' || true)"
        [ "$code" = "409" ] || return 0
        tries=$((tries + 1))
        sleep 2
    done
}

if [ ! -e "$MARKER" ]; then
    register_photos &
fi

CLIP_MODEL_URL="https://huggingface.co/Xenova/clip-vit-base-patch32/resolve/6b7c523703ae26e39be4b03774966f8571c7f523"

# Same hashes that docker/clip/model.py verifies at worker start.
clip_asset_ok() {
    case "$1" in
        tokenizer.json)
            size="$(wc -c < "$2" | tr -d ' ')"
            actual="$({ printf 'blob %s\000' "$size"; cat "$2"; } | sha1sum | cut -d ' ' -f 1)"
            [ "$actual" = bc1f77d20440541dd073ebae6f6c401087c7d34e ] ;;
        onnx/text_model.onnx)
            [ "$(sha256sum "$2" | cut -d ' ' -f 1)" = 3f6571f5bad13a97c469c1622e1cfc4d9aef78b79fdbfcff804ca357bfada8cc ] ;;
        onnx/vision_model.onnx)
            [ "$(sha256sum "$2" | cut -d ' ' -f 1)" = fd6e1402a588279d1723c7534d4bcba5bc0b14b47dfab0e46f8c47b8270d7d40 ] ;;
        *) return 1 ;;
    esac
}

# Fetch the CLIP model files into MORFPHOTO_CLIP_DIR/model. Runs in the background; the
# worker starts only after it returns. Failed files are retried with a capped backoff.
download_clip_model() {
    clip_model="$MORFPHOTO_CLIP_DIR/model"
    delay=30
    while :; do
        failed=""
        for asset in tokenizer.json onnx/text_model.onnx onnx/vision_model.onnx; do
            if [ -s "$clip_model/$asset" ] && clip_asset_ok "$asset" "$clip_model/$asset"; then
                continue
            fi
            echo "Immage Accelerator: downloading CLIP model file $asset"
            if mkdir -p "$clip_model/onnx" &&
                curl -fL --retry 3 -o "$clip_model/$asset.part" "$CLIP_MODEL_URL/$asset" &&
                clip_asset_ok "$asset" "$clip_model/$asset.part"; then
                mv -f "$clip_model/$asset.part" "$clip_model/$asset"
                echo "Immage Accelerator: downloaded CLIP model file $asset"
            else
                rm -f "$clip_model/$asset.part"
                failed="$asset"
                break
            fi
        done
        if [ -z "$failed" ]; then
            echo "Immage Accelerator: CLIP model files are ready"
            return 0
        fi
        echo "Immage Accelerator: CLIP model download failed for $failed (check the network and disk space); retrying in ${delay}s" >&2
        sleep "$delay"
        delay=$((delay * 2))
        if [ "$delay" -gt 1800 ]; then
            delay=1800
        fi
    done
}

run_clip_worker() {
    if [ "${MORFPHOTO_CLIP_DOWNLOAD:-0}" = 1 ]; then
        download_clip_model
    fi
    backoff=2
    while :; do
        start_ts="$(date +%s)"
        rc=0
        /opt/morfphoto-clip/bin/python /opt/morfphoto-clip/worker.py || rc=$?
        if [ "$rc" -eq 0 ]; then
            return 0
        fi
        end_ts="$(date +%s)"
        if [ $((end_ts - start_ts)) -ge 60 ]; then
            backoff=2
        fi
        echo "Immage Accelerator: CLIP worker exited with code $rc, restarting in ${backoff}s" >&2
        sleep "$backoff"
        backoff=$((backoff * 2))
        if [ "$backoff" -gt 30 ]; then
            backoff=30
        fi
    done
}

export OPENBLAS_NUM_THREADS="${OPENBLAS_NUM_THREADS:-1}"
export OMP_NUM_THREADS="${OMP_NUM_THREADS:-1}"
export MKL_NUM_THREADS="${MKL_NUM_THREADS:-1}"

if [ -n "${MORFPHOTO_CLIP_DIR:-}" ]; then
    run_clip_worker &
fi

if [ "${MORFPHOTO_TLS:-0}" = 1 ]; then
    exec python3 /usr/local/lib/morfphoto/supervise.py "$@" --loopback-http-port "$MORFPHOTO_BACKEND_PORT"
fi
exec "$@"
