#!/usr/bin/env bash
# Fetch the Tourmaline demo content - the rolling 'demo-content' GitHub
# release carrying the cooked sponza_10 project (the .tapp runtime
# manifest + its content-addressed .pak) and the Animated Knight
# (knight.pak) - into a build's content/paks directory. Linux twin of
# fetch_demo_content.ps1 (same contract, same explicit file set).
#
#   1. queries the release metadata by tag (public API, no auth),
#   2. downloads the demo assets + the SHA256SUMS.txt manifest,
#   3. verifies every downloaded file against the published SHA-256,
#   4. installs them into $1 (default: the conventional Linux build dir
#      under the repo root, resolved from this script's location),
#   5. removes STALE sponza_10-*.pak files left by earlier fetches
#      (recooks change the content-addressed name). knight.pak is a FIXED
#      name (overwritten in place), so it needs no stale-name cleanup.
#
# Invoked by the CMake `demo_content` target (which passes the build's
# content/paks as $1), or directly:
#   tools/fetch_demo_content.sh [dest-dir]
#
# The demo file set is deliberately explicit (sponza_10.tapp +
# sponza_10-*.pak + sponza_grid-*.pak + sponza_grid32-*.pak +
# knight.pak): the destination also hosts engine-shaders.pak and the
# user's own cooked paks, so the install/cleanup NEVER touches files it
# does not own. If a demo ever changes identity, update the patterns here
# and in fetch_demo_content.ps1 alongside the release.

set -euo pipefail

REPO="${REPO:-striker-samuel/tourmaline}"
TAG="${TAG:-demo-content}"
DEST="${1:-}"

# Default destination: <repo-root>/out/build/linux-Release/content/paks
# (resolved from the script's own location so CWD does not matter).
script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [ -z "$DEST" ]; then
  DEST="$script_dir/../out/build/linux-Release/content/paks"
fi

fail() { echo "error: $1" >&2; exit 1; }

api="https://api.github.com/repos/$REPO/releases/tags/$TAG"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

if ! curl -fsSL --max-time 30 -H 'User-Agent: tourmaline-demo-fetch' "$api" -o "$tmp/release.json"; then
  fail "could not query the '$TAG' release ($api). Check the network, or browse https://github.com/$REPO/releases/tag/$TAG and download the assets manually into '$DEST'."
fi

# The release JSON's browser_download_url rows (one per asset). Parsed
# with grep/sed on purpose: no jq dependency, and the shape is stable.
urls="$(grep -o '"browser_download_url": *"[^"]*"' "$tmp/release.json" \
  | sed -E 's/.*: *"([^"]*)"/\1/')" || true
[ -n "$urls" ] || fail "the '$TAG' release carries no downloadable assets."

# Download the demo assets (sponza manifest + content-addressed pak, the
# Animated Knight pak) and the checksum manifest; anything else on the
# release is ignored.
for url in $urls; do
  name="$(basename "$url")"
  case "$name" in
    sponza_10.tapp|sponza_10-*.pak|sponza_grid-*.pak|sponza_grid32-*.pak|knight.pak|SHA256SUMS.txt)
      echo "  downloading $name"
      curl -fsSL --retry 3 -o "$tmp/$name" "$url" \
        || fail "download failed: $name"
      ;;
  esac
done

[ -f "$tmp/sponza_10.tapp" ] || fail "the '$TAG' release carries no sponza_10.tapp."
[ -f "$tmp/knight.pak" ] || fail "the '$TAG' release carries no knight.pak."
[ -f "$tmp/SHA256SUMS.txt" ] || fail "the '$TAG' release carries no SHA256SUMS.txt manifest - cannot verify downloads."
ls "$tmp"/sponza_10-*.pak >/dev/null 2>&1 || fail "the '$TAG' release carries no sponza_10 pak."
ls "$tmp"/sponza_grid-*.pak >/dev/null 2>&1 || fail "the '$TAG' release carries no sponza_grid pak."
ls "$tmp"/sponza_grid32-*.pak >/dev/null 2>&1 || fail "the '$TAG' release carries no sponza_grid32 pak."

# Verify: sha256sum -c covers every checksum line, so a half-updated
# release (a checksum without its file, or vice versa) fails loudly
# here and never installs. CR characters are stripped first: a manifest
# regenerated on Windows could carry CRLF, which sha256sum would treat
# as part of the filename.
( cd "$tmp" && tr -d '\r' < SHA256SUMS.txt > SHA256SUMS.lf \
    && sha256sum -c SHA256SUMS.lf --quiet ) \
  || fail "SHA-256 verification failed - the downloaded assets do not match SHA256SUMS.txt."
echo "  checksums verified"

# Install (overwrite in place).
mkdir -p "$DEST"
cp "$tmp/sponza_10.tapp" "$tmp"/sponza_10-*.pak "$tmp"/sponza_grid-*.pak "$tmp"/sponza_grid32-*.pak "$tmp/knight.pak" "$DEST"/

# The GitHub release has data + checksums; stage the checked-in source
# attribution notices next to the fetched content as well.
credits="$script_dir/../THIRD_PARTY_NOTICES.md"
[ -f "$credits" ] || fail "THIRD_PARTY_NOTICES.md is missing from this checkout; cannot stage demo attribution."
cp "$credits" "$DEST/THIRD_PARTY_NOTICES.md"

# Drop stale demo paks from earlier fetches whose content-addressed
# names are no longer current (the .tapp only ever names the newest).
if [ "${2:-}" != "--keep-old" ]; then
  for pat in sponza_10 sponza_grid sponza_grid32; do
    for old in "$DEST"/${pat}-*.pak; do
      [ -e "$old" ] || continue
      base="$(basename "$old")"
      if [ ! -f "$tmp/$base" ]; then
        echo "  removing stale demo pak: $base"
        rm -f "$old"
      fi
    done
  done
fi

echo ""
echo "demo content installed into $DEST (credits: THIRD_PARTY_NOTICES.md):"
for f in "$tmp"/sponza_10.tapp "$tmp"/sponza_10-*.pak "$tmp"/sponza_grid-*.pak "$tmp"/sponza_grid32-*.pak "$tmp/knight.pak"; do
  du -h "$f" | cut -f1 | xargs -I{} echo "  $(basename "$f")  ({})"
done
echo ""
echo "run it from the build directory:"
echo "  App --project content/paks/sponza_10.tapp"
echo "  App --pak content/paks/knight.pak"
