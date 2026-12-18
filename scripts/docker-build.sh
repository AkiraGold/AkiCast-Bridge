#!/bin/bash
# Build context must include the lib as ./lib (copied or bind).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LIB="$(cd "$ROOT/../AkiCast lib" && pwd)"
STAGE="$ROOT/.docker-context"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -R "$ROOT" "$STAGE/bridge-tmp"
# Flatten: Dockerfile expects bridge files at context root and lib/ beside
rm -rf "$STAGE/out"
mkdir -p "$STAGE/out/lib"
rsync -a --exclude '.docker-context' --exclude 'build' --exclude '.build' \
  "$ROOT/" "$STAGE/out/"
rsync -a --exclude 'build' --exclude '.build' "$LIB/" "$STAGE/out/lib/"
docker build -t akicast-bridge:latest -f "$STAGE/out/Dockerfile" "$STAGE/out"
echo "Run: docker run --rm --network host --device /dev/snd -v akicast-bridge-data:/var/lib/akicast-bridge akicast-bridge:latest"
