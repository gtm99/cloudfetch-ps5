#!/usr/bin/env bash
# Builds the CloudFetch home-screen app (a title folder for /data/homebrew).
#
#   app/build-app.sh /path/to/ps5-native-app-boilerplate
#
# The kit is BlackBearReloaded's ps5-native-app-boilerplate (GPL-3.0); a copy is also in
# MiladRTX/ps5-homebrew-starter under kit/. It fetches its own pinned payload SDK and zlib.
# Output: app/build/PPSA99595/ and app/build/PPSA99595.zip
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
top=$(cd -- "$here/.." && pwd)
kit=${1:?usage: app/build-app.sh /path/to/ps5-native-app-boilerplate}
kit=$(cd -- "$kit" && pwd)
[[ -f $kit/Makefile && -f $kit/src/demo_renderer.cpp ]] || { echo "not a ps5-native-app-boilerplate checkout: $kit" >&2; exit 2; }
[[ -f $top/cloudfetch.elf ]] || { echo "build cloudfetch.elf first (make in $top)" >&2; exit 2; }

work=${CF_APP_WORK:-$HOME/.cloudfetch-app-kit}   # the kit wants a path without spaces
mkdir -p "$work"
# Fresh copy of the kit, keeping its downloaded dependencies and built tools between runs.
if [[ -d $work/kit/.deps ]]; then mv "$work/kit/.deps" "$work/deps.keep"; fi
rm -rf "$work/kit"
cp -a "$kit" "$work/kit"
rm -rf "$work/kit/dist"
if [[ -d $work/deps.keep ]]; then rm -rf "$work/kit/.deps"; mv "$work/deps.keep" "$work/kit/.deps"; fi
cd "$work/kit"
rm -f src/main.cpp
cp "$here/src/main.cpp" src/main.cpp
rm -rf sce_sys assets
cp -r "$here/sce_sys" sce_sys
mkdir -p assets
cp "$top/cloudfetch.elf" assets/cloudfetch.elf
make USE_CCACHE="${USE_CCACHE:-0}"

rm -rf "$here/build"
mkdir -p "$here/build"
cp -r dist/PPSA99595 "$here/build/"
cp dist/PPSA99595.zip "$here/build/"
echo "App folder: $here/build/PPSA99595  (copy it to /data/homebrew/ on the PS5)"
