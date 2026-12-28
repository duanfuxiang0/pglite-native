#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
root="$(cd ../.. && pwd)"
export PKG_CONFIG_PATH="${PGLITE_NATIVE_DIST:-$root/dist}/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
headers="${NODE_INCLUDE:-$(node -p 'require("path").resolve(process.execPath, "../../include/node")')}"
[[ -f "$headers/node_api.h" ]] || { echo 'Set NODE_INCLUDE to the directory containing node_api.h' >&2; exit 1; }
link=(-shared)
if [[ "$(uname -s)" = Darwin ]]; then link=(-bundle -undefined dynamic_lookup); fi
mkdir -p ../build
"${CXX:-c++}" -fPIC -std=c++17 -O2 -Wall -I"$headers" "${link[@]}" addon.cpp \
    $(pkg-config --cflags --libs pglite) -o ../build/pglite.node
