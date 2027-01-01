#!/bin/bash
# Runs inside the Bookworm container. Builds the purpose-driven Soloist ALSA shim.
# Runtime deps: libasound2 + libc. No glib, no libpulse.

set -euo pipefail

echo "[+] Starting Soloist ALSA shim build"
echo "[+] Architecture: ${ARCH:-unknown}"

SOURCE_DIR="/build/shim"
OUTPUT_DIR="/build/output"
mkdir -p "$OUTPUT_DIR"

if [ ! -f "$SOURCE_DIR/CMakeLists.txt" ]; then
  echo "[!] ERROR: shim sources not mounted at $SOURCE_DIR"
  exit 1
fi

if [ -z "${SHIM_REF:-}" ]; then
  echo "[!] ERROR: SHIM_REF must be set by the caller"
  exit 1
fi

rm -rf /build/shim-build
cmake -S "$SOURCE_DIR" -B /build/shim-build -DSHIM_WERROR=ON
cmake --build /build/shim-build -j"$(nproc)"

SO="$(find /build/shim-build -name 'libpulse.so.0*' -type f | head -n 1)"
if [ -z "$SO" ]; then
  echo "[!] ERROR: libpulse.so.0 was not produced"
  exit 1
fi

cp -a "$SO" "$OUTPUT_DIR/libpulse.so.0"
chmod 0755 "$OUTPUT_DIR/libpulse.so.0"
echo "$SHIM_REF" > "$OUTPUT_DIR/SOURCE_REVISION"

echo "[+] Dynamic dependencies:"
ldd "$OUTPUT_DIR/libpulse.so.0"
if ldd "$OUTPUT_DIR/libpulse.so.0" | grep -E 'libpulse\.so|libglib|libpcre'; then
  echo "[!] ERROR: shim must not link libpulse or glib"
  exit 1
fi

# What the compiler and the linker put in against a fault in memory. A change
# of the flags, or of the build image, that loses one of them stops here.
echo "[+] Hardening:"
HEADERS="$(readelf -W -l -d "$OUTPUT_DIR/libpulse.so.0")"
NAMES="$(nm -D --undefined-only "$OUTPUT_DIR/libpulse.so.0")"
missing=0
hardened() {
  if grep -qE "$2" <<< "$3"; then echo "    $1"; else echo "[!] ERROR: not in the library: $1"; missing=1; fi
}
hardened "tables read-only once the library is loaded (RELRO)" "GNU_RELRO" "$HEADERS"
hardened "every name found as the library is loaded (BIND_NOW)" "BIND_NOW|FLAGS_1.*NOW" "$HEADERS"
hardened "a stack that is not executable" "GNU_STACK .* RW +0x" "$HEADERS"
hardened "stack protector" "__stack_chk_fail" "$NAMES"
hardened "checked libc calls (_FORTIFY_SOURCE)" "__[a-z]+_chk(@|\$)" "$NAMES"
[ "$missing" -eq 0 ] || exit 1

# The names Soloist looks up, and nothing beside what ABI.txt lists.
echo "[+] Exported names, against ABI.txt:"
nm -D --defined-only "$OUTPUT_DIR/libpulse.so.0" | awk '{print $3}' | LC_ALL=C sort > /tmp/exported
awk '/^pa_[a-z_]+$/ {print $1} /^\+ pa_[a-z_]+$/ {print $2}' "$SOURCE_DIR/ABI.txt" | LC_ALL=C sort > /tmp/listed
if ! diff /tmp/listed /tmp/exported; then
  echo "[!] ERROR: the library and ABI.txt differ (<: not in the library, >: not in the list)"
  exit 1
fi
echo "    $(wc -l < /tmp/exported) names, all of the list and no other"

# The oldest glibc the library loads with, as the guide gives it. It moves
# with the build image and with the calls the library makes.
GLIBC_FLOOR=2.34
needs="$(readelf -W -V "$OUTPUT_DIR/libpulse.so.0" | grep -oE 'GLIBC_[0-9.]+' | cut -d_ -f2 | sort -uV | tail -n 1)"
echo "[+] Needs glibc $needs"
if [ "$(printf '%s\n' "$needs" "$GLIBC_FLOOR" | sort -V | tail -n 1)" != "$GLIBC_FLOOR" ]; then
  echo "[!] ERROR: the library needs glibc $needs, the guide says $GLIBC_FLOOR"
  exit 1
fi
echo "[+] Build complete"
