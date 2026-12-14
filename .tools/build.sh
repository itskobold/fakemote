#!/bin/bash
# Build FAKEMOTE.app in devkitPro's devkitARM container (same environment as upstream CI).
# Usage: .tools/build.sh [Debug|Release]
set -e
TYPE=${1:-Release}
cd "$(dirname "$0")/.."
docker run --rm -v "$PWD":/src -w /src devkitpro/devkitarm:latest bash -c "
  set -e
  if [ ! -x .tools/stripios ]; then
    (command -v g++ >/dev/null || (apt-get update -qq && apt-get install -y -qq g++ >/dev/null))
    g++ -O2 .tools/main.cpp -o .tools/stripios
  fi
  cp .tools/stripios \$DEVKITPRO/tools/bin/
  cmake --preset $TYPE >/dev/null
  cmake --build build/$TYPE 2>&1
"
ls -la build/$TYPE/FAKEMOTE.app
