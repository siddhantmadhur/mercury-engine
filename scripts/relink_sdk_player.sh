#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Points a staged SDK's bin/mercury_player at the shared libraries the SDK ships
# in ../lib (embree, tbb) instead of the build machine's Homebrew copies:
# rewrites matching dependencies to @rpath, adds @executable_path/../lib, drops
# absolute run paths, and ad-hoc re-signs (arm64 refuses unsigned code).
#
# Usage: scripts/relink_sdk_player.sh <sdk-dir>
set -euo pipefail

sdk="${1:?usage: relink_sdk_player.sh <sdk-dir>}"
player="$sdk/bin/mercury_player"
[[ -f "$player" ]] || { echo "missing $player" >&2; exit 1; }

otool -L "$player" | tail -n +2 | awk '{print $1}' | while read -r dep; do
  name="$(basename "$dep")"
  if [[ -f "$sdk/lib/$name" && "$dep" != "@rpath/$name" ]]; then
    install_name_tool -change "$dep" "@rpath/$name" "$player"
  fi
done

otool -l "$player" | awk '/cmd LC_RPATH/{r=1} r && $1=="path"{print $2; r=0}' | while read -r rp; do
  [[ "$rp" == @* ]] || install_name_tool -delete_rpath "$rp" "$player"
done
if ! otool -l "$player" | grep -q "path @executable_path/../lib "; then
  install_name_tool -add_rpath @executable_path/../lib "$player"
fi
codesign -f -s - "$player"
