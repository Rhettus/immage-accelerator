#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
set -eu

if [ "${MORFPHOTO_TLS:-0}" = 1 ]; then
    if [ "${MORFPHOTO_TLS_CUSTOM_CA:-0}" = 1 ]; then
        set -- --cacert /run/morfphoto-tls/ca.pem
    fi
    curl -fsS --noproxy '*' --resolve "${MORFPHOTO_TLS_HOSTNAME}:8793:127.0.0.1" \
        "$@" "https://${MORFPHOTO_TLS_HOSTNAME}:8793/healthz" >/dev/null || exit 1
    exit 0
fi
curl -fsS --noproxy '*' http://127.0.0.1:8793/healthz >/dev/null || exit 1
