#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
./build.sh build
./bindings/test.sh c cpp
