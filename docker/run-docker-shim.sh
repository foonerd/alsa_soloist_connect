#!/bin/bash
# Builds the purpose-driven Soloist ALSA shim in a Bookworm container.
# Usage: ./docker/run-docker-shim.sh <arch> [--verbose]
#
# Output: out/<arch>/libpulse.so.0 and out/<arch>/SOURCE_REVISION, the commit
# the library was built from. Nothing else in the tree is written.

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"
cd "$REPO_DIR"

ARCH="$1"
shift || true
VERBOSE=0
for arg in "$@"; do
  if [[ "$arg" == "--verbose" ]]; then
    VERBOSE=1
  fi
done

if [ -z "$ARCH" ]; then
  echo "Usage: $0 <arch> [--verbose]"
  echo "  arch: amd64, arm64, armhf"
  exit 1
fi

declare -A PLATFORM_MAP=(
  ["amd64"]="linux/amd64"
  ["arm64"]="linux/arm64"
  ["armhf"]="linux/arm/v7"
)
if [[ -z "${PLATFORM_MAP[$ARCH]}" ]]; then
  echo "Error: unknown architecture: $ARCH"
  exit 1
fi

PLATFORM="${PLATFORM_MAP[$ARCH]}"
DOCKERFILE="docker/Dockerfile.shim.$ARCH"
IMAGE_NAME="soloist-shim-builder:$ARCH"
OUTPUT_DIR="out/$ARCH"

if [ ! -f "$DOCKERFILE" ]; then
  echo "Error: Dockerfile not found: $DOCKERFILE"
  exit 1
fi
if [ ! -f "$REPO_DIR/shim/CMakeLists.txt" ]; then
  echo "Error: shim sources not found"
  exit 1
fi

SHIM_REF="$(git -C "$REPO_DIR" rev-parse HEAD)"

echo "========================================"
echo "Building Soloist ALSA shim for $ARCH"
echo "========================================"
echo "  Platform: $PLATFORM"
echo "  Image:    $IMAGE_NAME"
echo "  Ref:      $SHIM_REF"
echo ""

echo "[+] Building Docker image..."
if [[ "$VERBOSE" -eq 1 ]]; then
  DOCKER_BUILDKIT=1 docker build --platform="$PLATFORM" --progress=plain \
    -t "$IMAGE_NAME" -f "$DOCKERFILE" .
else
  docker build --platform="$PLATFORM" --progress=auto \
    -t "$IMAGE_NAME" -f "$DOCKERFILE" .
fi

PAYLOAD_FILES=(
  libpulse.so.0
  SOURCE_REVISION
)

rm -rf "$OUTPUT_DIR"
mkdir -p "$OUTPUT_DIR"

echo "[+] Running build inside container..."
docker run --rm --platform="$PLATFORM" \
  -v "$REPO_DIR/shim:/build/shim:ro" \
  -v "$REPO_DIR/scripts:/build/scripts:ro" \
  -v "$REPO_DIR/$OUTPUT_DIR:/build/output" \
  -e "ARCH=$ARCH" \
  -e "SHIM_REF=$SHIM_REF" \
  "$IMAGE_NAME" \
  bash /build/scripts/build-shim.sh

echo "[+] Build complete for $ARCH"
ls -lh "$OUTPUT_DIR"

for f in "${PAYLOAD_FILES[@]}"; do
  if [ ! -f "$OUTPUT_DIR/$f" ]; then
    echo "[!] ERROR: build did not produce $OUTPUT_DIR/$f"
    exit 1
  fi
done
echo "[+] shim revision: $(cat "$OUTPUT_DIR/SOURCE_REVISION")"
echo "[+] sha256: $(sha256sum "$OUTPUT_DIR/libpulse.so.0" | cut -d' ' -f1)  $OUTPUT_DIR/libpulse.so.0"
