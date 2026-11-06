#!/bin/sh
# Build one arch (or "all") inside the container and leave the binary in /src/bin/<arch>/.
set -eu
ARCHES="macos-arm64 linux-arm64 linux-amd64 linux-armv7 linux-mips linux-mipsle windows-arm64 windows-amd64 linux-arm64-musldyn linux-amd64-musldyn linux-armv7-musldyn linux-mips-musldyn linux-mipsle-musldyn"
cd /src
TARGET=${1:-${ARCHES_TARGET:-all}}
if [ "$TARGET" = "all" ]; then
  # macOS binaries cannot be built in a Linux container.
  for a in $ARCHES; do
    [ "$a" = "macos-arm64" ] && { echo "skip macos-arm64 (native build only)"; continue; }
    echo "=== build $a ==="
    make "$a"
  done
else
  echo "=== build $TARGET ==="
  make "$TARGET"
fi
echo "=== outputs ==="
find /src/bin -type f | xargs -I{} sh -c 'ls -la {}; file {} 2>/dev/null || true'
