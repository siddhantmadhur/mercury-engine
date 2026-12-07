#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Uploads release artifacts from a directory (default: dist/) to the GitLab
# Generic Package Registry and creates (or updates) a GitLab Release for
# $CI_COMMIT_TAG using the tag's description as the release notes.
#
# Usage:
#   scripts/create_gitlab_release.sh [--dry-run] [dist_dir]

set -euo pipefail

DRY_RUN=0
if [[ "${1:-}" == "--dry-run" ]]; then
  DRY_RUN=1
  shift
fi
DIST_DIR="${1:-dist}"

if [[ ! -d "$DIST_DIR" ]]; then
  echo "error: artifact directory not found: $DIST_DIR" >&2
  exit 1
fi

TAG="${CI_COMMIT_TAG:?CI_COMMIT_TAG must be set}"
API_URL="${CI_API_V4_URL:?CI_API_V4_URL must be set}"
PROJECT_ID="${CI_PROJECT_ID:?CI_PROJECT_ID must be set}"
if [[ "$DRY_RUN" -eq 0 ]]; then
  : "${CI_JOB_TOKEN:?CI_JOB_TOKEN must be set}"
fi

# Normalize package version for GitLab Generic Packages (strip release/ or v
# prefix and replace any slashes).
VERSION="${TAG#release/}"
VERSION="${VERSION#v}"
PKG_VERSION="$(printf '%s' "$VERSION" | tr '/' '-')"
PACKAGE_URL="${API_URL}/projects/${PROJECT_ID}/packages/generic/mercury/${PKG_VERSION}"

# Generate SHA256SUMS for all release archives so `mercury update` can verify
# every downloaded artifact.
(
  cd "$DIST_DIR"
  rm -f SHA256SUMS
  shopt -s nullglob
  files=(mercury-*)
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

# Upload every artifact and SHA256SUMS to the Generic Package Registry.
if [[ "$DRY_RUN" -eq 0 ]]; then
  for file in "${DIST_DIR}"/*; do
    [[ -f "$file" ]] || continue
    name="$(basename "$file")"
    echo "Uploading ${name} to ${PACKAGE_URL}/${name}..."
    curl --fail --silent --show-error \
      --header "JOB-TOKEN: ${CI_JOB_TOKEN}" \
      --upload-file "$file" \
      "${PACKAGE_URL}/${name}"
    echo ""
  done
fi

# Extract tag description (annotated tag message) for the release notes.
TAG_DESCRIPTION="${CI_COMMIT_TAG_MESSAGE:-}"
if [[ -z "${TAG_DESCRIPTION//[[:space:]]/}" ]] && command -v git >/dev/null 2>&1; then
  TAG_DESCRIPTION="$(git tag -l --format='%(contents)' "$TAG" 2>/dev/null || true)"
fi
if [[ -z "${TAG_DESCRIPTION//[[:space:]]/}" ]]; then
  TAG_DESCRIPTION="Release ${TAG}"
fi

export MERCURY_RELEASE_TAG="$TAG"
export MERCURY_RELEASE_DESC="$TAG_DESCRIPTION"
export MERCURY_PACKAGE_URL="$PACKAGE_URL"
export MERCURY_DIST_DIR="$DIST_DIR"
export MERCURY_DRY_RUN="$DRY_RUN"

# Use curl for all HTTP requests (Cloudflare blocks Python-urllib's default
# User-Agent with HTTP 403 / error code 1010); python3 only builds/parses JSON.
python3 - <<'PY'
import json
import os
import subprocess
import sys
import urllib.parse

tag = os.environ["MERCURY_RELEASE_TAG"]
description = os.environ["MERCURY_RELEASE_DESC"].strip()
package_url = os.environ["MERCURY_PACKAGE_URL"].rstrip("/")
dist_dir = os.environ["MERCURY_DIST_DIR"]
dry_run = os.environ["MERCURY_DRY_RUN"] == "1"
api_url = os.environ["CI_API_V4_URL"].rstrip("/")
project_id = os.environ["CI_PROJECT_ID"]
job_token = os.environ.get("CI_JOB_TOKEN", "")

files = sorted(
    f for f in os.listdir(dist_dir)
    if os.path.isfile(os.path.join(dist_dir, f))
)
if not files:
    sys.exit(f"error: no files found in {dist_dir}")

links = []
for name in files:
    encoded = urllib.parse.quote(name, safe="")
    links.append({
        "name": name,
        "url": f"{package_url}/{encoded}",
        "direct_asset_path": f"/{name}",
        "link_type": "other" if name == "SHA256SUMS" else "package",
    })

payload = {
    "name": tag,
    "tag_name": tag,
    "description": description,
    "assets": {
        "links": links,
    },
}

if dry_run:
    print(json.dumps(payload, indent=2))
    sys.exit(0)


def curl_request(method, url, body=None):
    cmd = [
        "curl",
        "--silent",
        "--show-error",
        "--request", method,
        "--header", f"JOB-TOKEN: {job_token}",
        "--write-out", "\n%{http_code}",
    ]
    stdin_data = None
    if body is not None:
        cmd += ["--header", "Content-Type: application/json", "--data-binary", "@-"]
        stdin_data = json.dumps(body).encode("utf-8")
    cmd.append(url)
    proc = subprocess.run(cmd, input=stdin_data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        sys.exit(f"error: curl {method} {url} failed: {proc.stderr.decode('utf-8', errors='replace')}")
    raw = proc.stdout.decode("utf-8", errors="replace")
    body_text, _, code_str = raw.rpartition("\n")
    try:
        status = int(code_str.strip())
    except ValueError:
        sys.exit(f"error: unexpected curl response for {method} {url}: {raw}")
    return status, body_text


def require_ok(action, status, resp_body):
    if not (200 <= status < 300):
        sys.exit(f"error: {action} failed (HTTP {status}): {resp_body}")


releases_url = f"{api_url}/projects/{project_id}/releases"
status, resp_body = curl_request("POST", releases_url, payload)
if 200 <= status < 300:
    print(f"Created GitLab release {tag} (HTTP {status}).")
elif status == 409:
    # Release already exists (e.g. retried pipeline): update notes and refresh links.
    encoded_tag = urllib.parse.quote(tag, safe="")
    release_url = f"{releases_url}/{encoded_tag}"
    st, rb = curl_request("PUT", release_url, {"name": tag, "description": description})
    require_ok(f"updating release {tag}", st, rb)
    links_url = f"{release_url}/assets/links"
    st, existing_raw = curl_request("GET", links_url)
    require_ok(f"listing links for {tag}", st, existing_raw)
    existing = {item.get("name"): item.get("id") for item in json.loads(existing_raw)}
    for link in links:
        if link["name"] in existing:
            st, rb = curl_request("DELETE", f"{links_url}/{existing[link['name']]}")
            require_ok(f"deleting old link {link['name']}", st, rb)
        st, rb = curl_request("POST", links_url, link)
        require_ok(f"adding link {link['name']}", st, rb)
    print(f"Updated existing GitLab release {tag}.")
else:
    sys.exit(f"error: creating release {tag} failed (HTTP {status}): {resp_body}")
PY
