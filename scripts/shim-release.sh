#!/bin/bash
# The release line, one tool for the two moves a release is made of:
#
#   scripts/shim-release.sh version
#   scripts/shim-release.sh archive <arch>
#
# A release is the tag shim-v<version> on this repository, built and
# published by .github/workflows/shim-release.yml: one archive per
# architecture, soloist-shim-<version>-<arch>.tar.gz, holding libpulse.so.0,
# SOURCE_REVISION and LICENSE, and the same library on its own as
# libpulse-<arch>.so.0, for a consumer that downloads one file by address and
# digest. SHA256SUMS carries the digest of every asset.
#
# version  prints the shim version, the project's VERSION in shim/CMakeLists.txt.
# archive  takes out/<arch>/ as docker/run-docker-shim.sh leaves it and writes
#          the archive into dist/, and beside it the bare library,
#          dist/libpulse-<arch>.so.0, the same bytes as the archive's
#          libpulse.so.0. The build must be of HEAD with a clean shim/, so
#          SOURCE_REVISION names the commit the archive came from. The
#          archive is reproducible: entries sorted, owner 0:0, the same modes
#          whatever the umask of the checkout, mtime the commit time, gzip
#          without a name or timestamp.
#
# A consumer takes a release by digest and does not build or patch the
# library; the tools for that live with the consumer.
set -euo pipefail
ROOT=$(CDPATH='' cd -- "$(dirname "$0")/.." && pwd)
cd "$ROOT"

PAYLOAD=(libpulse.so.0 SOURCE_REVISION)

die() { echo "shim-release: $*" >&2; exit 1; }

arch_ok() {
  case "$1" in
    amd64|arm64|armhf) ;;
    *) die "unknown arch '$1' (amd64, arm64, armhf)" ;;
  esac
}

version() {
  local v
  v=$(grep -oE '^project\(soloist_pulse_shim VERSION [0-9.]+ ' shim/CMakeLists.txt | cut -d' ' -f3) || true
  [ -n "$v" ] || die "shim/CMakeLists.txt has no project(... VERSION ...) line"
  [ "$(printf '%s\n' "$v" | wc -l)" -eq 1 ] || die "shim/CMakeLists.txt has more than one project(... VERSION ...) line"
  printf '%s\n' "$v"
}

archive() {
  local arch=$1 v out head rev tarball bare f
  arch_ok "$arch"
  v=$(version)
  out=out/$arch
  for f in "${PAYLOAD[@]}"; do
    [ -f "$out/$f" ] || die "$out/$f is missing; docker/run-docker-shim.sh $arch builds it"
  done
  head=$(git rev-parse HEAD)
  rev=$(tr -d '[:space:]' < "$out/SOURCE_REVISION")
  [ "$rev" = "$head" ] || die "$out was built from $rev, HEAD is $head; rebuild"
  [ -z "$(git status --porcelain -- shim)" ] || die "shim/ has uncommitted changes; an archive is of a commit"
  mkdir -p dist
  tarball=dist/soloist-shim-$v-$arch.tar.gz
  # The modes are given here and not taken from the files: a checkout may have
  # others, and on some file systems it has all of them.
  staged=$(mktemp -d)
  trap 'rm -rf "$staged"' EXIT
  install -m 0755 "$out/libpulse.so.0" "$staged"
  install -m 0644 "$out/SOURCE_REVISION" LICENSE "$staged"
  tar --owner=0 --group=0 --numeric-owner --mtime="@$(git log -1 --format=%ct)" -cf - \
      -C "$staged" "${PAYLOAD[@]}" LICENSE | gzip -n -9 > "$tarball"
  echo "shim-release: $tarball: $(stat -c %s "$tarball") bytes, sha256 $(sha256sum "$tarball" | cut -d' ' -f1), from $rev"
  bare=dist/libpulse-$arch.so.0
  install -m 0755 "$out/libpulse.so.0" "$bare"
  echo "shim-release: $bare: $(stat -c %s "$bare") bytes, sha256 $(sha256sum "$bare" | cut -d' ' -f1), from $rev"
}

usage() {
  echo "usage: scripts/shim-release.sh version | archive <arch>" >&2
  exit 2
}

case "${1:-}" in
  version) [ $# -eq 1 ] || usage; version ;;
  archive) [ $# -eq 2 ] || usage; archive "$2" ;;
  *) usage ;;
esac
