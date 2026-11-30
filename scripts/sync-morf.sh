#!/usr/bin/env bash
# Resync the vendored copy of morfBeacon under third_party/morf/beacon
# from the neighboring source checkout.
#
# Default source: the project parent directory (e.g. 01-Travail/).
# Override: MORF_SRC_BASE=/path/to/checkouts scripts/sync-morf.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"           # project root
SRC_BASE="${MORF_SRC_BASE:-$(cd "$ROOT/.." && pwd)}"

sync_one() {
  local name="$1" srcdir="$2" dstdir="$3"
  if [ ! -d "$srcdir" ]; then
    echo "!! Source not found for $name: $srcdir" >&2
    echo "   (set MORF_SRC_BASE if the checkouts are elsewhere)" >&2
    return 1
  fi
  rm -rf "$dstdir/include" "$dstdir/src"
  cp -r "$srcdir/include" "$dstdir/include"
  cp -r "$srcdir/src"     "$dstdir/src"
  cp    "$srcdir/VERSION" "$dstdir/VERSION"
  echo "OK  $name  (version $(cat "$dstdir/VERSION"))"
}

# morfPhoto vendors only morfBeacon. The source checkout may be named
# morfBeacon or morfBeacon_travail; use the first one found.
if [ -d "$SRC_BASE/morfBeacon" ]; then
  BEACON_SRC="$SRC_BASE/morfBeacon"
else
  BEACON_SRC="$SRC_BASE/morfBeacon_travail"
fi

sync_one morfBeacon "$BEACON_SRC" "$ROOT/third_party/morf/beacon"

# The deployment core (morfdeploy) is a Python package (no include/ or src/),
# copied as-is. Its source of truth is the dedicated morfDeploy checkout (promoted
# following the morfBeacon model). Temporarily fall back to morfTools/lib/morfdeploy
# while some projects have not migrated yet.
DEPLOY_SRC="" ; DEPLOY_VER=""
if [ -d "$SRC_BASE/morfDeploy" ]; then
  DEPLOY_SRC="$SRC_BASE/morfDeploy/morfdeploy"       ; DEPLOY_VER="$SRC_BASE/morfDeploy/VERSION"
elif [ -d "$SRC_BASE/morfDeploy_travail" ]; then
  DEPLOY_SRC="$SRC_BASE/morfDeploy_travail/morfdeploy"; DEPLOY_VER="$SRC_BASE/morfDeploy_travail/VERSION"
elif [ -d "$SRC_BASE/morfTools" ]; then
  DEPLOY_SRC="$SRC_BASE/morfTools/lib/morfdeploy"      # fallback: previous source
elif [ -d "$SRC_BASE/morfTools_travail" ]; then
  DEPLOY_SRC="$SRC_BASE/morfTools_travail/lib/morfdeploy"
fi
DEPLOY_DST="$ROOT/third_party/morf/morfdeploy"
if [ -n "$DEPLOY_SRC" ] && [ -d "$DEPLOY_SRC" ]; then
  rm -rf "$DEPLOY_DST"
  mkdir -p "$DEPLOY_DST"
  cp -r "$DEPLOY_SRC/." "$DEPLOY_DST/"
  find "$DEPLOY_DST" -name __pycache__ -type d -prune -exec rm -rf {} +
  [ -n "$DEPLOY_VER" ] && [ -f "$DEPLOY_VER" ] && cp "$DEPLOY_VER" "$DEPLOY_DST/VERSION"
  echo "OK  morfdeploy$([ -f "$DEPLOY_DST/VERSION" ] && echo "  (version $(cat "$DEPLOY_DST/VERSION"))")"
else
  echo "!! Source not found for morfdeploy (morfDeploy or morfTools/lib/morfdeploy)" >&2
  echo "   (set MORF_SRC_BASE if the checkouts are elsewhere)" >&2
fi

echo "Synchronization complete. The vendored CMakeLists is unchanged."
