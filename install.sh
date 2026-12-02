#!/bin/sh
# Immage Accelerator setup wizard. Run it on the NAS over SSH:
#
#   curl -fsSLO https://github.com/Rhettus/immage-accelerator/releases/latest/download/install.sh
#   sh install.sh
#
# or pipe it: curl -fsSL .../install.sh | sh. Prompts read /dev/tty, so the
# piped form still asks questions. The steps follow docs/en/DOCKER.md.
set -eu
LC_ALL=C
export LC_ALL

REPO=Rhettus/immage-accelerator
IMAGE=ghcr.io/rhettus/immage-accelerator
DEFAULT_PORT=8793
WAIT_SECONDS=120
# Pinned revision: the worker checks the hashes of these exact model files.
MODEL_URL=https://huggingface.co/Xenova/clip-vit-base-patch32/resolve/6b7c523703ae26e39be4b03774966f8571c7f523
TTY_DEV=${IMMAGE_INSTALL_TTY:-/dev/tty}

# Shared state. POSIX sh has no `local`, so helpers use these globals.
CMD=install
ASSUME_YES=0
DRY_RUN=0
DIR_ARG=
PHOTOS_ARG=
PORT_ARG=
VERSION_ARG=
NO_THUMBS=0
NO_CLIP=0

DIR=
PHOTOS=
PUID=
PGID=
PORT=
KEY=
TAG=
CUR_TAG=
CUR_IMAGE=
THUMBS=0
THUMB_DIR=
CLIP=0
CLIP_DIR=
TLS=0
TLS_HOST=
TLS_CERT=
TLS_KEY=
TLS_CA=
PRIV=
COMPOSE_MODE=
TMP=
ANSWER=

info() { printf '%s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# Temporary files hold the API key until .env is in place, so clean up on any exit.
cleanup() {
  if [ -n "$TMP" ]; then
    rm -rf "$TMP"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

need_tmp() {
  if [ -z "$TMP" ]; then
    TMP=$(mktemp -d "${TMPDIR:-/tmp}/immage-install.XXXXXX") || die "Could not create a temporary folder."
  fi
}

usage() {
  cat <<'EOF'
Immage Accelerator setup wizard

Usage: sh install.sh [command] [options]

Commands:
  install       set up a new deployment (default)
  upgrade       move the deployment to a newer release; keeps .env, the API key and the catalog
  reconfigure   change the photo folder, port, caches or HTTPS; keeps the API key
  status        show the containers and the health check
  show-key      print the connection code again
  help          show this help

Options:
  --yes             accept every default without prompting
  --dir PATH        deployment folder (default /storage/immage-accelerator, or ~/immage-accelerator)
  --photos PATH     photo folder, mounted read-only
  --port N          published port (default 8793)
  --no-thumbnails   leave the thumbnail cache off
  --no-clip         leave CLIP Smart Search off
  --version vX.Y.Z  release to install (default: the latest release)
  --dry-run         print the .env that would be written; change nothing

Quick install:
  curl -fsSLO https://github.com/Rhettus/immage-accelerator/releases/latest/download/install.sh
  sh install.sh

Upgrade later with: sh install.sh upgrade
EOF
}

parse_args() {
  while [ $# -gt 0 ]; do
    case $1 in
      install|upgrade|reconfigure|status|show-key|help) CMD=$1 ;;
      -h|--help) CMD=help ;;
      --yes|-y) ASSUME_YES=1 ;;
      --dry-run) DRY_RUN=1 ;;
      --no-thumbnails) NO_THUMBS=1 ;;
      --no-clip) NO_CLIP=1 ;;
      --dir|--photos|--port|--version)
        [ $# -ge 2 ] || die "$1 needs a value."
        case $1 in
          --dir) DIR_ARG=$2 ;;
          --photos) PHOTOS_ARG=$2 ;;
          --port) PORT_ARG=$2 ;;
          --version) VERSION_ARG=$2 ;;
        esac
        shift
        ;;
      *) die "unknown argument: $1 (see: sh install.sh help)" ;;
    esac
    shift
  done
}

# Prompts go to stderr; answers come from the terminal, so `curl | sh` still asks.
ask() { # label default -> ANSWER
  if [ "$ASSUME_YES" = 1 ]; then
    printf '%s: %s\n' "$1" "$2"
    ANSWER=$2
    return 0
  fi
  if [ -n "$2" ]; then
    printf '%s [%s]: ' "$1" "$2" >&2
  else
    printf '%s: ' "$1" >&2
  fi
  IFS= read -r ANSWER < "$TTY_DEV" || die "No terminal to answer on. Run again with --yes to accept the defaults."
  if [ -z "$ANSWER" ]; then
    ANSWER=$2
  fi
}

ask_until() { # label default check -> ANSWER holds a value the check accepts
  while :; do
    ask "$1" "$2"
    if "$3" "$ANSWER"; then
      return 0
    fi
    if [ "$ASSUME_YES" = 1 ]; then
      die "Invalid $1: '$ANSWER'. Pass a valid value with its option (see: sh install.sh help)."
    fi
  done
}

ask_yes_no() { # question Y|N -> status 0 for yes
  while :; do
    ask "$1" "$2"
    case $ANSWER in
      [Yy]|[Yy][Ee][Ss]) return 0 ;;
      [Nn]|[Nn][Oo]) return 1 ;;
    esac
    if [ "$ASSUME_YES" = 1 ]; then
      die "Invalid answer: '$ANSWER'."
    fi
    warn "Answer y or n."
  done
}

yes_no_default() {
  if [ "$1" = 1 ]; then printf 'Y'; else printf 'N'; fi
}

# Relative paths are taken from the folder the wizard runs in.
absolute() {
  case $1 in
    /*) printf '%s\n' "$1" ;;
    "~"/*) printf '%s/%s\n' "${HOME:-}" "${1#"~/"}" ;;
    *) printf '%s/%s\n' "$PWD" "$1" ;;
  esac
}

default_dir() {
  if [ -d /storage ] && [ -w /storage ]; then
    printf '%s\n' /storage/immage-accelerator
  else
    printf '%s/immage-accelerator\n' "${HOME:-}"
  fi
}

check_nonempty() {
  if [ -n "$1" ]; then return 0; fi
  warn "Enter a value."
  return 1
}

check_photos() {
  if [ -z "$1" ]; then
    warn "Enter the photo folder."
    return 1
  fi
  if [ -d "$(absolute "$1")" ]; then return 0; fi
  warn "No such folder: $1"
  return 1
}

is_number() {
  case $1 in
    ''|*[!0-9]*) return 1 ;;
  esac
  return 0
}

check_id() {
  if is_number "$1"; then return 0; fi
  warn "Enter a number."
  return 1
}

check_port() {
  if is_number "$1" && [ "$1" -ge 1 ] && [ "$1" -le 65535 ]; then return 0; fi
  warn "Enter a port between 1 and 65535."
  return 1
}

check_host() {
  if printf '%s\n' "$1" | grep -Eq '^[A-Za-z0-9]([A-Za-z0-9.-]*[A-Za-z0-9])?$'; then return 0; fi
  warn "Enter a host name such as photos.example.net."
  return 1
}

check_file() {
  if [ -n "$1" ] && [ -f "$(absolute "$1")" ] && [ -r "$(absolute "$1")" ]; then return 0; fi
  warn "Cannot read a file at: $1"
  return 1
}

check_optional_file() {
  if [ -z "$1" ]; then return 0; fi
  check_file "$1"
}

# Returns 0 when the account uid:gid can read the path, judging by its permission
# bits. Supplementary groups are ignored, so a false "no" is possible. $4 is "x"
# when the path must also be traversable (directories).
readable_by() { # path uid gid [x]
  _s=$(stat -c '%u %g %a' "$1" 2>/dev/null) || _s=$(stat -f '%u %g %Lp' "$1" 2>/dev/null) || return 1
  printf '%s\n' "$_s" | awk -v u="$2" -v g="$3" -v wx="${4:-}" '{
    m = substr($3, length($3) - 2)
    if ($1 == u) d = substr(m, 1, 1)
    else if ($2 == g) d = substr(m, 2, 1)
    else d = substr(m, 3, 1)
    r = int(d / 4) % 2
    x = d % 2
    exit !(r && (wx != "x" || x))
  }'
}

check_account_can_read() {
  if [ "$(id -u)" -ne 0 ]; then return 0; fi
  if readable_by "$PHOTOS" "$PUID" "$PGID" x; then return 0; fi
  warn "Account $PUID:$PGID cannot read $PHOTOS, judging by its permission bits."
  warn "Give that account read access, or choose another PUID and PGID."
  if [ "$ASSUME_YES" = 1 ]; then return 0; fi
  ask_yes_no "Continue anyway? (y/n)" N || die "Stopped. Fix the permissions and run again."
}

owner_ids() { # path -> "uid gid"
  stat -c '%u %g' "$1" 2>/dev/null || stat -f '%u %g' "$1"
}

count_photos() {
  _n=$(find "$1" -type f 2>/dev/null | head -n 100000 | wc -l | tr -d ' ')
  if [ "$_n" -ge 100000 ]; then
    info "  Found more than 100000 files; the count stops there."
  else
    info "  Found about $_n files."
  fi
}

mem_kib() {
  awk '/^MemTotal:/ { print $2 }' /proc/meminfo 2>/dev/null || true
}

# Free space on the nearest existing ancestor, so it works before the folder exists.
free_kib() {
  _p=$1
  while [ ! -e "$_p" ] && [ "$_p" != / ]; do
    _p=$(dirname "$_p")
  done
  df -Pk "$_p" 2>/dev/null | awk 'NR == 2 { print $4 }' || true
}

port_busy() {
  _t=$(ss -ltn 2>/dev/null || netstat -ltn 2>/dev/null || true)
  printf '%s\n' "$_t" | awk -v p="$1" '($4 ~ (":" p "$")) { found = 1 } END { exit !found }'
}

lan_ip() {
  _ip=$(hostname -I 2>/dev/null | tr ' ' '\n' | grep -E '^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$' | grep -v '^127\.' | head -n 1 || true)
  if [ -z "$_ip" ] && command -v ip >/dev/null 2>&1; then
    _ip=$(ip -4 -o addr show 2>/dev/null | awk '{ print $4 }' | cut -d/ -f1 | grep -v '^127\.' | head -n 1 || true)
  fi
  printf '%s\n' "$_ip"
}

# Unreserved characters stay; every byte of the rest is %XX (LC_ALL=C makes
# the loop work on bytes, so multi-byte paths encode correctly).
urlenc() {
  _in=$1
  _out=
  while [ -n "$_in" ]; do
    _c=${_in%"${_in#?}"}
    _in=${_in#?}
    case $_c in
      [A-Za-z0-9._~-]) _out=$_out$_c ;;
      *) _out=$_out$(printf '%%%02X' "'$_c") ;;
    esac
  done
  printf '%s' "$_out"
}

connection_code() { # base-url key root
  printf 'immage-accelerator:?url=%s&key=%s&root=%s' "$(urlenc "$1")" "$(urlenc "$2")" "$(urlenc "$3")"
}

gen_key() {
  _k=$(openssl rand -hex 32 2>/dev/null) || _k=
  if [ -z "$_k" ]; then
    _k=$(od -An -tx1 -N32 /dev/urandom | tr -d ' \n')
  fi
  if printf '%s\n' "$_k" | grep -Eq '^[0-9a-f]{64}$'; then
    printf '%s\n' "$_k"
  else
    die "Could not generate an API key."
  fi
}

valid_tag() {
  printf '%s\n' "$1" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'
}

# The releases/latest redirect names the newest tag, as the guide does.
resolve_latest() {
  _url=$(curl -fsSL -o /dev/null -w '%{url_effective}' "https://github.com/$REPO/releases/latest") \
    || die "Could not reach GitHub to find the latest release."
  case $_url in
    https://github.com/Rhettus/immage-accelerator/releases/tag/v*) TAG=${_url##*/} ;;
    *) die "Could not resolve the latest release (got $_url)." ;;
  esac
  valid_tag "$TAG" || die "Unexpected release tag: $TAG"
}

resolve_tag() { # fallback tag, used when --version is not given (may be empty)
  if [ -n "$VERSION_ARG" ]; then
    valid_tag "$VERSION_ARG" || die "--version must look like v1.2.3."
    TAG=$VERSION_ARG
  elif [ -n "$1" ]; then
    TAG=$1
  else
    resolve_latest
  fi
  info "Release: $TAG"
}

as_root() {
  if [ "$(id -u)" -eq 0 ]; then
    "$@"
    return
  fi
  command -v sudo >/dev/null 2>&1 || die "Root access is needed for: $*"
  sudo "$@"
}

run_priv() {
  if [ -n "$PRIV" ]; then
    sudo "$@"
  else
    "$@"
  fi
}

dc() {
  if [ "$COMPOSE_MODE" = plugin ]; then
    run_priv docker compose "$@"
  else
    run_priv docker-compose "$@"
  fi
}

# Docker often needs sudo on a NAS. The wizard detects that once and prefixes
# every docker call, rather than running the whole script as root.
preflight() {
  command -v curl >/dev/null 2>&1 || die "curl is not installed. Install it with your package manager, then run this again."
  command -v docker >/dev/null 2>&1 || die "Docker is not installed. Install Docker with the Compose plugin, then run this again."
  if docker info >/dev/null 2>&1; then
    PRIV=
  elif command -v sudo >/dev/null 2>&1 && sudo docker info >/dev/null 2>&1; then
    PRIV=sudo
    warn "Docker needs sudo on this machine, so docker commands will run with sudo."
  else
    die "Cannot reach the Docker daemon. Start Docker, then check 'docker info' (or 'sudo docker info')."
  fi
  if run_priv docker compose version >/dev/null 2>&1; then
    COMPOSE_MODE=plugin
  elif command -v docker-compose >/dev/null 2>&1; then
    COMPOSE_MODE=standalone
  else
    die "Docker Compose is not installed. Install the compose plugin (docker compose version), or docker-compose."
  fi
}

# Reads a key from the active line of $DIR/.env; commented example lines are ignored.
env_get() {
  awk -v k="$1" 'index($0, k "=") == 1 { v = substr($0, length(k) + 2) } END { print v }' "$DIR/.env"
}

load_settings() {
  PHOTOS=$(env_get PHOTOS_DIR)
  PUID=$(env_get PUID)
  PGID=$(env_get PGID)
  PORT=$(env_get MORFPHOTO_PORT)
  KEY=$(env_get MORFPHOTO_API_KEY)
  CUR_IMAGE=$(env_get MORFPHOTO_IMAGE)
  THUMB_DIR=$(env_get MORFPHOTO_THUMBNAIL_DIR)
  CLIP_DIR=$(env_get MORFPHOTO_CLIP_DIR)
  TLS_HOST=$(env_get MORFPHOTO_TLS_HOSTNAME)
  TLS_CERT=$(env_get MORFPHOTO_TLS_CERT_FILE)
  TLS_KEY=$(env_get MORFPHOTO_TLS_KEY_FILE)
  TLS_CA=$(env_get MORFPHOTO_TLS_CA_FILE)
  PORT=${PORT:-$DEFAULT_PORT}
  THUMBS=0
  if [ -n "$THUMB_DIR" ]; then THUMBS=1; fi
  CLIP=0
  if [ -n "$CLIP_DIR" ]; then CLIP=1; fi
  TLS=0
  if [ -n "$TLS_HOST" ]; then TLS=1; fi
  CUR_TAG=
  _ver=${CUR_IMAGE##*:}
  if valid_tag "v$_ver"; then CUR_TAG=v$_ver; fi
}

require_install() {
  if [ ! -f "$DIR/.env" ]; then
    die "No Immage Accelerator deployment in $DIR (no .env). Use --dir PATH, or run 'sh install.sh' to set one up."
  fi
}

ask_dir() {
  ask_until "Deployment folder" "${DIR_ARG:-$(default_dir)}" check_nonempty
  DIR=$(absolute "$ANSWER")
}

apply_flags() {
  if [ -n "$PHOTOS_ARG" ]; then PHOTOS=$(absolute "$PHOTOS_ARG"); fi
  if [ -n "$PORT_ARG" ]; then PORT=$PORT_ARG; fi
  if [ "$NO_THUMBS" = 1 ]; then THUMBS=0; fi
  if [ "$NO_CLIP" = 1 ]; then CLIP=0; fi
}

ask_settings() {
  ask_until "Photo folder (absolute path on this NAS)" "$PHOTOS" check_photos
  PHOTOS=$(absolute "$ANSWER")
  count_photos "$PHOTOS"
  if [ -z "$PUID" ] || [ -z "$PGID" ]; then
    _o=$(owner_ids "$PHOTOS") || _o=
    if [ -z "$PUID" ]; then PUID=${_o%% *}; fi
    if [ -z "$PGID" ]; then PGID=${_o#* }; fi
  fi
  ask_until "Account the container runs as, user ID (PUID)" "$PUID" check_id
  PUID=$ANSWER
  ask_until "Account the container runs as, group ID (PGID)" "$PGID" check_id
  PGID=$ANSWER
  check_account_can_read
  ask_until "Published port" "${PORT:-$DEFAULT_PORT}" check_port
  PORT=$ANSWER
  if port_busy "$PORT"; then
    warn "Something is already listening on port $PORT. If that is an earlier Immage Accelerator container, ignore this; otherwise pick another port."
  fi
  ask_features
}

ask_features() {
  THUMB_DIR=${THUMB_DIR:-$DIR/thumbnails}
  CLIP_DIR=${CLIP_DIR:-$DIR/clip}
  info ""
  info "Thumbnail cache: keeps grid-sized previews on NAS storage, so browsing stays quick."
  if ask_yes_no "Enable the thumbnail cache at $THUMB_DIR? (y/n)" "$(yes_no_default "$THUMBS")"; then
    THUMBS=1
  else
    THUMBS=0
  fi
  ask_clip
  info ""
  if ask_yes_no "Enable HTTPS with your own certificate? (y/n)" "$(yes_no_default "$TLS")"; then
    ask_https
  else
    TLS=0
  fi
}

ask_clip() {
  info ""
  info "CLIP Smart Search (semantic search) needs:"
  info "  - a one-time download of about 608 MB of model files"
  info "  - about 1 GB or more of free disk space for the model and embeddings"
  info "  - about 2 GiB of RAM or more; it uses one CPU thread by default"
  _mem=$(mem_kib)
  if [ -n "$_mem" ] && [ "$_mem" -lt 2097152 ]; then
    warn "This machine reports less than 2 GiB of RAM. CLIP may fail or slow other work down."
  fi
  _free=$(free_kib "$CLIP_DIR")
  if [ -n "$_free" ] && [ "$_free" -lt 1048576 ]; then
    warn "Less than 1 GiB is free near $CLIP_DIR."
  fi
  if ask_yes_no "Enable CLIP Smart Search at $CLIP_DIR? (y/n)" "$(yes_no_default "$CLIP")"; then
    CLIP=1
  else
    CLIP=0
  fi
}

ask_https() {
  TLS=1
  info "HTTPS needs a PEM certificate chain and an unencrypted PEM private key for the host name."
  ask_until "Host name Immage will use (for example photos.example.net)" "$TLS_HOST" check_host
  TLS_HOST=$ANSWER
  ask_until "Certificate chain file on this NAS (absolute path)" "$TLS_CERT" check_file
  TLS_CERT=$(absolute "$ANSWER")
  ask_until "Private key file on this NAS (absolute path)" "$TLS_KEY" check_file
  TLS_KEY=$(absolute "$ANSWER")
  ask_until "Private CA bundle, for a private CA (Enter to skip)" "$TLS_CA" check_optional_file
  TLS_CA=
  if [ -n "$ANSWER" ]; then TLS_CA=$(absolute "$ANSWER"); fi
  for _f in "$TLS_CERT" "$TLS_KEY"; do
    if ! readable_by "$_f" "$PUID" "$PGID"; then
      warn "Account $PUID:$PGID may not be able to read $_f. Give it read access."
    fi
  done
  info "For a Let's Encrypt certificate, follow the guide: https://github.com/$REPO/blob/$TAG/docs/en/DOCKER.md"
}

plan_line() {
  printf '  %-19s %s\n' "$1" "$2"
}

show_plan() {
  info ""
  info "Plan for Immage Accelerator $TAG:"
  plan_line "Deployment folder:" "$DIR"
  plan_line "Photo folder:" "$PHOTOS (mounted read-only)"
  plan_line "Runs as:" "$PUID:$PGID"
  plan_line "Port:" "$PORT"
  if [ "$THUMBS" = 1 ]; then plan_line "Thumbnail cache:" "on, at $THUMB_DIR"; else plan_line "Thumbnail cache:" "off"; fi
  if [ "$CLIP" = 1 ]; then plan_line "CLIP Smart Search:" "on, at $CLIP_DIR"; else plan_line "CLIP Smart Search:" "off"; fi
  if [ "$TLS" = 1 ]; then plan_line "HTTPS:" "on, host $TLS_HOST"; else plan_line "HTTPS:" "off"; fi
  info ""
}

confirm_plan() {
  if [ "$ASSUME_YES" = 1 ]; then return 0; fi
  ask_yes_no "Continue? (y/n)" Y || die "Cancelled. Nothing was changed."
}

make_install_dir() {
  if mkdir -p "$DIR" 2>/dev/null && [ -w "$DIR" ]; then return 0; fi
  as_root mkdir -p "$DIR" || die "Cannot create $DIR."
  as_root chown "$(id -u):$(id -g)" "$DIR" || die "Cannot take ownership of $DIR."
}

# Cache folders belong to the container account, so the container can write them.
make_cache_dir() {
  if ! mkdir -p "$1" 2>/dev/null; then
    as_root mkdir -p "$1" || die "Cannot create $1."
  fi
  if ! chown "$PUID:$PGID" "$1" 2>/dev/null; then
    as_root chown "$PUID:$PGID" "$1" || die "Cannot give $1 to $PUID:$PGID."
  fi
}

# Files are fetched into the temporary folder and renamed into place, so an
# interrupted download never looks complete.
fetch() { # url name-in-tmp
  curl -fSL --retry 3 -o "$TMP/$2" "$1" || die "Download failed: $1"
}

download_release_files() {
  need_tmp
  _base=https://raw.githubusercontent.com/$REPO/$TAG
  for _f in docker-compose.yml docker-compose.thumbnails.yml docker-compose.clip.yml docker-compose.tls.yml .env.example; do
    info "Downloading $_f"
    fetch "$_base/$_f" "$_f"
    mv -f "$TMP/$_f" "$DIR/$_f"
  done
}

download_clip_model() { # clip dir
  make_cache_dir "$1/model"
  make_cache_dir "$1/model/onnx"
  for _a in tokenizer.json onnx/text_model.onnx onnx/vision_model.onnx; do
    _dest=$1/model/$_a
    if [ -s "$_dest" ]; then
      info "CLIP file already present: $_a"
      continue
    fi
    need_tmp
    _name=$(basename "$_a")
    info "Downloading CLIP file $_a (this can take a while)"
    curl -fL --retry 3 -o "$TMP/$_name.part" "$MODEL_URL/$_a" || die "Could not download $_a. Run the command again to resume."
    mv -f "$TMP/$_name.part" "$TMP/$_name"
    if ! mv -f "$TMP/$_name" "$_dest" 2>/dev/null; then
      as_root mv -f "$TMP/$_name" "$_dest" || die "Cannot place $_dest."
    fi
    chown "$PUID:$PGID" "$_dest" 2>/dev/null || as_root chown "$PUID:$PGID" "$_dest"
  done
}

prepare_caches() {
  if [ "$THUMBS" = 1 ]; then
    make_cache_dir "$THUMB_DIR"
  fi
  if [ "$CLIP" = 1 ]; then
    make_cache_dir "$CLIP_DIR"
    download_clip_model "$CLIP_DIR"
  fi
}

# Set KEY=value in place of the first matching line (active or commented out),
# so the example file's layout stays intact. Extra active copies are dropped.
set_env() { # file key value
  need_tmp
  _tmp=$(mktemp "$TMP/env.XXXXXX")
  ENV_KEY=$2 ENV_VALUE=$3 awk '
    BEGIN { k = ENVIRON["ENV_KEY"]; line = k "=" ENVIRON["ENV_VALUE"]; done = 0 }
    index($0, k "=") == 1 { if (!done) print line; done = 1; next }
    !done && ($0 ~ ("^# *" k "=")) { print line; done = 1; next }
    { print }
    END { if (!done) print line }
  ' "$1" > "$_tmp"
  mv -f "$_tmp" "$1"
}

unset_env() { # file key: comment out active lines
  need_tmp
  _tmp=$(mktemp "$TMP/env.XXXXXX")
  ENV_KEY=$2 awk '
    BEGIN { k = ENVIRON["ENV_KEY"] }
    index($0, k "=") == 1 { print "# " $0; next }
    { print }
  ' "$1" > "$_tmp"
  mv -f "$_tmp" "$1"
}

compose_files() {
  _files=docker-compose.yml
  if [ "$THUMBS" = 1 ]; then _files=${_files}:docker-compose.thumbnails.yml; fi
  if [ "$CLIP" = 1 ]; then _files=${_files}:docker-compose.clip.yml; fi
  if [ "$TLS" = 1 ]; then _files=${_files}:docker-compose.tls.yml; fi
  printf '%s\n' "$_files"
}

# COMPOSE_FILE in .env makes plain `docker compose pull && up -d` keep the overrides.
apply_settings() { # file
  set_env "$1" PHOTOS_DIR "$PHOTOS"
  set_env "$1" PUID "$PUID"
  set_env "$1" PGID "$PGID"
  set_env "$1" MORFPHOTO_PORT "$PORT"
  set_env "$1" MORFPHOTO_API_KEY "$KEY"
  set_env "$1" MORFPHOTO_IMAGE "$IMAGE:${TAG#v}"
  if [ "$THUMBS" = 1 ]; then
    set_env "$1" MORFPHOTO_THUMBNAIL_DIR "$THUMB_DIR"
  else
    unset_env "$1" MORFPHOTO_THUMBNAIL_DIR
  fi
  if [ "$CLIP" = 1 ]; then
    set_env "$1" MORFPHOTO_CLIP_DIR "$CLIP_DIR"
  else
    unset_env "$1" MORFPHOTO_CLIP_DIR
  fi
  if [ "$TLS" = 1 ]; then
    set_env "$1" MORFPHOTO_TLS_HOSTNAME "$TLS_HOST"
    set_env "$1" MORFPHOTO_TLS_CERT_FILE "$TLS_CERT"
    set_env "$1" MORFPHOTO_TLS_KEY_FILE "$TLS_KEY"
  else
    unset_env "$1" MORFPHOTO_TLS_HOSTNAME
    unset_env "$1" MORFPHOTO_TLS_CERT_FILE
    unset_env "$1" MORFPHOTO_TLS_KEY_FILE
  fi
  if [ "$TLS" = 1 ] && [ -n "$TLS_CA" ]; then
    set_env "$1" MORFPHOTO_TLS_CA_FILE "$TLS_CA"
  else
    unset_env "$1" MORFPHOTO_TLS_CA_FILE
  fi
  set_env "$1" MORFPHOTO_PUBLIC_URL "$(public_url)"
  set_env "$1" COMPOSE_FILE "$(compose_files)"
}

# Writes the new .env into the temporary folder with mode 600. The base is the
# template on install, or the current .env on upgrade and reconfigure, so
# settings this wizard does not own are kept.
build_env() { # base
  need_tmp
  cp "$1" "$TMP/env.new"
  chmod 600 "$TMP/env.new"
  apply_settings "$TMP/env.new"
}

install_env() {
  mv -f "$TMP/env.new" "$DIR/.env"
}

backup_env() {
  cp "$DIR/.env" "$DIR/.env.bak"
  chmod 600 "$DIR/.env.bak"
}

dry_run() { # base file: print the .env that would be written
  build_env "$1"
  info "--- $DIR/.env (dry run: nothing was written) ---"
  cat "$TMP/env.new"
  info "--- end of dry run ---"
}

health_url() {
  if [ "$TLS" = 1 ]; then
    printf 'https://127.0.0.1:%s/healthz\n' "$PORT"
  else
    printf 'http://127.0.0.1:%s/healthz\n' "$PORT"
  fi
}

# With HTTPS the certificate names the host, not 127.0.0.1, so verification is off here.
probe_health() {
  if [ "$TLS" = 1 ]; then
    curl -ksf --max-time 5 -o /dev/null "$(health_url)"
  else
    curl -sf --max-time 5 -o /dev/null "$(health_url)"
  fi
}

wait_healthy() {
  info "Waiting up to $WAIT_SECONDS s for the health check..."
  _waited=0
  while [ "$_waited" -lt "$WAIT_SECONDS" ]; do
    if probe_health; then
      info "Health check passed."
      return 0
    fi
    sleep 2
    _waited=$((_waited + 2))
  done
  warn "No answer from $(health_url) after $WAIT_SECONDS s."
  return 1
}

start_stack() {
  cd "$DIR" || die "Cannot enter $DIR."
  info "Pulling $IMAGE:${TAG#v} (this can take a few minutes)..."
  dc pull || die "docker compose pull failed. Check the messages above, then run this again."
  info "Starting the server..."
  dc up -d || die "docker compose up failed. Check the messages above."
  wait_healthy
}

# The address Immage reaches the server on. Written to .env as MORFPHOTO_PUBLIC_URL
# too, so the container log prints the same connection code as this summary.
public_url() {
  if [ "$TLS" = 1 ]; then
    printf 'https://%s:%s\n' "$TLS_HOST" "$PORT"
  else
    _ip=$(lan_ip)
    printf 'http://%s:%s\n' "${_ip:-$(hostname 2>/dev/null || printf 'localhost')}" "$PORT"
  fi
}

print_summary() {
  _host=$(hostname 2>/dev/null || printf 'localhost')
  _url=$(public_url)
  if [ "$TLS" = 1 ]; then
    _name=$_url
  else
    _name=http://$_host:$PORT
  fi
  _code=$(connection_code "$_url" "$KEY" /photos)
  info ""
  info "============================================================"
  info " Immage Accelerator is set up."
  info ""
  info "  Server URL (name): $_name"
  info "  Server URL (IP):   $_url"
  info "  Server folder:     /photos"
  info "  API key:           $KEY"
  info ""
  info "  Connection code:"
  info "  $_code"
  info ""
  info " In Immage, open Preferences → Immage Accelerator and choose Paste connection."
  warn "Keep this code private: anyone who has it can read your catalog."
  info "============================================================"
}

finish_setup() {
  if ! start_stack; then
    print_summary
    die "The server did not become healthy. Run 'sh install.sh status', then 'docker compose logs' in $DIR."
  fi
  print_summary
}

do_install() {
  if [ "$DRY_RUN" != 1 ]; then preflight; fi
  resolve_tag ""
  ask_dir
  if [ -e "$DIR/.env" ]; then
    die "$DIR/.env already exists. Use 'sh install.sh reconfigure' to change settings or 'sh install.sh upgrade' to update."
  fi
  THUMBS=1
  CLIP=1
  apply_flags
  PORT=${PORT:-$DEFAULT_PORT}
  ask_settings
  show_plan
  confirm_plan
  KEY=$(gen_key)
  if [ "$DRY_RUN" = 1 ]; then
    dry_run "$(dirname "$0")/.env.example"
    return 0
  fi
  make_install_dir
  download_release_files
  prepare_caches
  build_env "$DIR/.env.example"
  install_env
  finish_setup
}

do_upgrade() {
  if [ "$DRY_RUN" != 1 ]; then preflight; fi
  ask_dir
  require_install
  load_settings
  resolve_tag ""
  if [ -z "$KEY" ]; then KEY=$(gen_key); fi
  info "Upgrading from ${CUR_TAG:-an unknown release} to $TAG."
  if [ "$DRY_RUN" = 1 ]; then
    dry_run "$DIR/.env"
    return 0
  fi
  confirm_plan
  download_release_files
  prepare_caches
  backup_env
  build_env "$DIR/.env"
  install_env
  info "Your catalog volume, API key and override list are kept. Nothing is removed."
  finish_setup
}

do_reconfigure() {
  if [ "$DRY_RUN" != 1 ]; then preflight; fi
  ask_dir
  require_install
  load_settings
  resolve_tag "$CUR_TAG"
  if [ -z "$KEY" ]; then KEY=$(gen_key); fi
  apply_flags
  ask_settings
  show_plan
  confirm_plan
  if [ "$DRY_RUN" = 1 ]; then
    dry_run "$DIR/.env"
    return 0
  fi
  download_release_files
  prepare_caches
  backup_env
  build_env "$DIR/.env"
  install_env
  finish_setup
}

do_status() {
  preflight
  ask_dir
  require_install
  load_settings
  cd "$DIR" || die "Cannot enter $DIR."
  info "Deployment: $DIR"
  dc ps || warn "docker compose ps failed."
  if probe_health; then
    info "Health check: ok ($(health_url))"
  else
    info "Health check: no answer at $(health_url)"
  fi
}

do_show_key() {
  ask_dir
  require_install
  load_settings
  if [ -z "$KEY" ]; then die "No API key in $DIR/.env."; fi
  print_summary
}

main() {
  parse_args "$@"
  case $CMD in
    help) usage ;;
    install) do_install ;;
    upgrade) do_upgrade ;;
    reconfigure) do_reconfigure ;;
    status) do_status ;;
    show-key) do_show_key ;;
  esac
}

if [ "${IMMAGE_INSTALL_SOURCE_ONLY:-0}" != 1 ]; then
  main "$@"
fi
