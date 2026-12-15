#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Generates SHA256SUMS for packaged Mercury release artifacts and creates (or
# updates) a GitHub Release as a draft, uploads all assets, then publishes it.
#
# Usage:
#   scripts/create_github_release.sh [--dry-run] [--prerelease] [--tag <tag>] [--target <ref>] [--notes-file <file>] [dist_dir]

set -euo pipefail

DRY_RUN=0
FORCE_PRERELEASE=0
TAG=""
TARGET=""
NOTES_FILE=""
DIST_DIR=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    --prerelease)
      FORCE_PRERELEASE=1
      shift
      ;;
    --tag)
      TAG="${2:?missing value for --tag}"
      shift 2
      ;;
    --target)
      TARGET="${2:?missing value for --target}"
      shift 2
      ;;
    --notes-file)
      NOTES_FILE="${2:?missing value for --notes-file}"
      shift 2
      ;;
    -h|--help)
      sed -n '6,12p' "$0"
      exit 0
      ;;
    -*)
      echo "error: unknown flag: $1" >&2
      exit 2
      ;;
    *)
      if [[ -n "$DIST_DIR" ]]; then
        echo "error: unexpected extra argument: $1" >&2
        exit 2
      fi
      DIST_DIR="$1"
      shift
      ;;
  esac
done

DIST_DIR="${DIST_DIR:-dist}"
if [[ ! -d "$DIST_DIR" ]]; then
  echo "error: artifact directory not found: $DIST_DIR" >&2
  exit 1
fi

TAG="${TAG:-${MERCURY_RELEASE_TAG:-${GITHUB_REF_NAME:-}}}"
if [[ -z "$TAG" ]]; then
  echo "error: release tag must be provided via --tag, MERCURY_RELEASE_TAG, or GITHUB_REF_NAME" >&2
  exit 1
fi

# Generate SHA256SUMS deterministically for all mercury-* artifacts.
(
  cd "$DIST_DIR"
  rm -f SHA256SUMS
  files=()
  while IFS= read -r f; do
    [[ -f "$f" ]] && files+=("$f")
  done < <(find . -maxdepth 1 -type f -name 'mercury-*' -exec basename {} \; | LC_ALL=C sort)
  if [[ ${#files[@]} -eq 0 ]]; then
    echo "error: no mercury-* artifacts found in $DIST_DIR" >&2
    exit 1
  fi
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "${files[@]}" > SHA256SUMS
  else
    shasum -a 256 "${files[@]}" > SHA256SUMS
  fi
)

echo "Checksums:"
cat "${DIST_DIR}/SHA256SUMS"

# Determine prerelease flag from tag name unless forced.
IS_PRERELEASE="$FORCE_PRERELEASE"
LOWER_TAG="$(printf '%s' "$TAG" | tr '[:upper:]' '[:lower:]')"
if [[ "$LOWER_TAG" == *"-rc"* || "$LOWER_TAG" == *"-alpha"* || "$LOWER_TAG" == *"-beta"* || "$LOWER_TAG" == *"-nightly"* || "$LOWER_TAG" == *"-dev"* ]]; then
  IS_PRERELEASE=1
fi

# Extract release notes from --notes-file, env var, or annotated tag message.
TMP_NOTES="$(mktemp)"
trap 'rm -f "$TMP_NOTES"' EXIT

if [[ -n "$NOTES_FILE" ]]; then
  cp "$NOTES_FILE" "$TMP_NOTES"
elif [[ -n "${MERCURY_RELEASE_NOTES:-}" ]]; then
  printf '%s\n' "$MERCURY_RELEASE_NOTES" > "$TMP_NOTES"
else
  TAG_MSG=""
  if command -v git >/dev/null 2>&1; then
    TAG_MSG="$(git tag -l --format='%(contents)' "$TAG" 2>/dev/null || true)"
  fi
  if [[ -n "${TAG_MSG//[[:space:]]/}" ]]; then
    printf '%s\n' "$TAG_MSG" > "$TMP_NOTES"
  else
    printf 'Release %s\n' "$TAG" > "$TMP_NOTES"
  fi
fi

UPLOAD_FILES=()
while IFS= read -r f; do
  [[ -f "$f" ]] && UPLOAD_FILES+=("$f")
done < <(find "$DIST_DIR" -maxdepth 1 -type f \( -name 'mercury-*' -o -name 'SHA256SUMS' \) | LC_ALL=C sort)

if [[ ${#UPLOAD_FILES[@]} -eq 0 ]]; then
  echo "error: no uploadable release assets found in $DIST_DIR" >&2
  exit 1
fi

echo "Release tag: ${TAG}"
echo "Prerelease:  ${IS_PRERELEASE}"
echo "Assets:"
printf '  - %s\n' "${UPLOAD_FILES[@]}"
echo "Release notes:"
cat "$TMP_NOTES"

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "(dry-run: skipping GitHub release creation and asset upload)"
  exit 0
fi

REPO_ARGS=()
if [[ -n "${GITHUB_REPOSITORY:-}" ]]; then
  REPO_ARGS=(--repo "$GITHUB_REPOSITORY")
fi

# Create draft release if it does not already exist; otherwise update it.
if gh release view "$TAG" "${REPO_ARGS[@]}" >/dev/null 2>&1; then
  echo "Release ${TAG} already exists; refreshing assets and metadata..."
  gh release upload "$TAG" "${UPLOAD_FILES[@]}" --clobber "${REPO_ARGS[@]}"
else
  CREATE_ARGS=(
    "$TAG"
    --draft
    --title "$TAG"
    --notes-file "$TMP_NOTES"
  )
  if [[ -n "$TARGET" ]]; then
    CREATE_ARGS+=(--target "$TARGET")
  fi
  if [[ "$IS_PRERELEASE" -eq 1 ]]; then
    CREATE_ARGS+=(--prerelease)
  fi
  gh release create "${CREATE_ARGS[@]}" "${REPO_ARGS[@]}"
  gh release upload "$TAG" "${UPLOAD_FILES[@]}" --clobber "${REPO_ARGS[@]}"
fi

# Publish the release after all assets are uploaded.
EDIT_ARGS=(
  "$TAG"
  --draft=false
  --title "$TAG"
  --notes-file "$TMP_NOTES"
)
if [[ "$IS_PRERELEASE" -eq 1 ]]; then
  EDIT_ARGS+=(--prerelease=true --latest=false)
else
  EDIT_ARGS+=(--prerelease=false --latest=true)
fi
gh release edit "${EDIT_ARGS[@]}" "${REPO_ARGS[@]}"

echo "Published GitHub release ${TAG}."
