#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Builds and packages Mercury Engine macOS release archives:
#   - mercury-<version>-macos-<arch>.tar.gz
#   - mercury-editor-<version>-macos-<arch>.zip
#   - mercury-sdk-<version>-macos-<arch>.tar.gz
#
# Verifies that every bundled Mach-O binary and dylib targets macOS <= 26.0.
#
# Usage:
#   scripts/package_macos.sh [--no-cache] [--max-macos 26.0] [--output dist] [tag_or_version]

set -euo pipefail

NO_CACHE=0
MAX_MACOS="26.0"
DIST_DIR="dist"
RAW_TAG=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --no-cache)
      NO_CACHE=1
      shift
      ;;
    --max-macos)
      MAX_MACOS="${2:?missing value for --max-macos}"
      shift 2
      ;;
    --output)
      DIST_DIR="${2:?missing value for --output}"
      shift 2
      ;;
    -h|--help)
      sed -n '6,16p' "$0"
      exit 0
      ;;
    -*)
      echo "error: unknown flag: $1" >&2
      exit 2
      ;;
    *)
      if [[ -z "$RAW_TAG" ]]; then
        RAW_TAG="$1"
      elif [[ "$DIST_DIR" == "dist" ]]; then
        DIST_DIR="$1"
      else
        echo "error: unexpected extra argument: $1" >&2
        exit 2
      fi
      shift
      ;;
  esac
done

if [[ -z "$RAW_TAG" ]]; then
  RAW_TAG="${MERCURY_RELEASE_TAG:-${GITHUB_REF_NAME:-${CI_COMMIT_TAG:-}}}"
fi
if [[ -z "$RAW_TAG" ]]; then
  echo "error: release tag or version required (pass as argument or set MERCURY_RELEASE_TAG)" >&2
  exit 1
fi

export COPYFILE_DISABLE=1
VERSION="${RAW_TAG#release/}"
VERSION="${VERSION#v}"
ARCH="$(go env GOARCH)"

ICON_PATH="assets/icon.png"
if [[ ! -s "$ICON_PATH" ]]; then
  echo "error: missing app icon at ${ICON_PATH}" >&2
  exit 1
fi

echo "==> Packaging Mercury ${VERSION} (tag: ${RAW_TAG}) for macos/${ARCH}"

go -C cli mod download

CMAKE_ARGS=(
  --preset release
  -DMERCURY_BUILD_EXAMPLES=OFF
  -DMERCURY_BUILD_TESTS=OFF
  "-DMERCURY_RELEASE_TAG=${RAW_TAG}"
)
if [[ "$NO_CACHE" -eq 1 ]]; then
  CMAKE_ARGS+=(
    -DCMAKE_C_COMPILER_LAUNCHER=
    -DCMAKE_CXX_COMPILER_LAUNCHER=
  )
fi

cmake "${CMAKE_ARGS[@]}"
cmake --build build/release --target mercury_cli mercury_editor mercury_player mercury_runtime_host mercury_model_cook mercury-cook mercury_materials_web

mkdir -p "$DIST_DIR"
rm -rf "${DIST_DIR}/macos-editor" "${DIST_DIR}/sdk-stage"

# 1. CLI archive
tar --no-mac-metadata -C build/release/bin -czf \
  "${DIST_DIR}/mercury-${VERSION}-macos-${ARCH}.tar.gz" mercury

# 2. Editor app bundle + zip
./build/release/bin/mercury editor package \
  --target editor \
  --name "Mercury" \
  --publisher "Copyright © 2026 Siddhant Madhur" \
  --icon "$ICON_PATH" \
  --version "${VERSION}" \
  --output "${DIST_DIR}/macos-editor" \
  --build-dir build/release \
  --skip-build \
  --strip-sdk \
  --zip

mv "${DIST_DIR}/macos-editor/Mercury-${VERSION}-macos.zip" \
   "${DIST_DIR}/mercury-editor-${VERSION}-macos-${ARCH}.zip"

# 3. Standalone SDK archive
cmake --install build/release --prefix "${DIST_DIR}/sdk-stage" --component sdk
mkdir -p "${DIST_DIR}/sdk-stage/sdk/bin"
cp build/release/bin/mercury_player "${DIST_DIR}/sdk-stage/sdk/bin/mercury_player"
cp build/release/bin/mercury_runtime_host "${DIST_DIR}/sdk-stage/sdk/bin/mercury_runtime_host"
cp build/release/bin/mercury_model_cook "${DIST_DIR}/sdk-stage/sdk/bin/mercury_model_cook"
cp build/release/bin/mercury-cook "${DIST_DIR}/sdk-stage/sdk/bin/mercury-cook"
# Point bundled SDK binaries at the SDK's own embree/tbb (sdk/lib), not Homebrew.
bash scripts/relink_sdk_player.sh "${DIST_DIR}/sdk-stage/sdk"
find "${DIST_DIR}/sdk-stage/sdk/lib" -name '*.a' -exec strip -S {} +

# 4. Verify minimum macOS deployment target across every bundled Mach-O image.
echo "==> Verifying macOS minimum version (<= ${MAX_MACOS}) across all bundled binaries..."
python3 scripts/check_macos_minos.py --max-version "${MAX_MACOS}" \
  build/release/bin/mercury \
  "${DIST_DIR}/macos-editor/Mercury.app" \
  "${DIST_DIR}/sdk-stage/sdk"

tar --no-mac-metadata -C "${DIST_DIR}/sdk-stage" -czf \
  "${DIST_DIR}/mercury-sdk-${VERSION}-macos-${ARCH}.tar.gz" sdk

rm -rf "${DIST_DIR}/macos-editor" "${DIST_DIR}/sdk-stage"

echo "==> Packaged artifacts:"
ls -lh "${DIST_DIR}/mercury-${VERSION}-macos-${ARCH}.tar.gz" \
       "${DIST_DIR}/mercury-editor-${VERSION}-macos-${ARCH}.zip" \
       "${DIST_DIR}/mercury-sdk-${VERSION}-macos-${ARCH}.tar.gz"
