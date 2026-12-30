#!/bin/bash
# Build the Soloist ALSA shim for every architecture the releases ship (amd64,
# arm64, armhf) into out/<arch>/. Same matrix style as
# peppyalsa-builds/build-matrix.sh.

set -e

VERBOSE=""
for arg in "$@"; do
  if [[ "$arg" == "--verbose" ]]; then
    VERBOSE="--verbose"
  fi
done

echo "========================================"
echo "Soloist ALSA shim build matrix (Debian 12 containers)"
echo "========================================"
echo ""

ARCHITECTURES=("amd64" "arm64" "armhf")

for ARCH in "${ARCHITECTURES[@]}"; do
  echo ""
  echo "----------------------------------------"
  echo "Building for: $ARCH"
  echo "----------------------------------------"
  ./docker/run-docker-shim.sh "$ARCH" $VERBOSE
done

echo ""
echo "========================================"
echo "Build matrix complete"
echo "========================================"
echo ""
echo "Output:"
for ARCH in "${ARCHITECTURES[@]}"; do
  PAYLOAD_DIR="out/$ARCH"
  if [ -d "$PAYLOAD_DIR" ]; then
    echo "  $PAYLOAD_DIR/"
    # Indent with a builtin loop, not sed.
    sha256sum "$PAYLOAD_DIR"/libpulse*.so.0 2>/dev/null | while IFS= read -r line; do
      printf '    %s\n' "$line"
    done
  fi
done
