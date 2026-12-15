#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Installs the Mercury Engine CLI (`mercury`) from GitHub Releases.
#
# Usage:
#   curl -fsSL https://reocelot.com/mercury/install.sh | bash
#   curl -fsSL https://reocelot.com/mercury/install.sh | bash -s -- 1.0.6
#   curl -fsSL https://reocelot.com/mercury/install.sh | INSTALL_DIR="$HOME/bin" bash

set -euo pipefail

# Configuration (overridable via environment variables)
GITHUB_REPO="${GITHUB_REPO:-siddhantmadhur/mercury-engine}"
GITHUB_API_HOST="${GITHUB_API_HOST:-https://api.github.com}"
GITHUB_WEB_HOST="${GITHUB_WEB_HOST:-https://github.com}"
BINARY_NAME="mercury"
INSTALL_DIR="${INSTALL_DIR:-${HOME}/.local/bin}"

TMP_DIR=""
TMP_DEST=""
cleanup() {
  if [ -n "${TMP_DEST:-}" ]; then
    rm -f "$TMP_DEST"
  fi
  if [ -n "${TMP_DIR:-}" ]; then
    rm -rf "$TMP_DIR"
  fi
}
trap cleanup EXIT

# Helpers for logging (only emit ANSI colors when connected to a TTY)
if [ -t 1 ]; then
  info() { printf "\033[1;34m==>\033[0m %s\n" "$1"; }
  warn() { printf "\033[1;33mWarning:\033[0m %s\n" "$1" >&2; }
else
  info() { printf "==> %s\n" "$1"; }
  warn() { printf "Warning: %s\n" "$1" >&2; }
fi

if [ -t 2 ]; then
  err() { printf "\033[1;31mError:\033[0m %s\n" "$1" >&2; exit 1; }
else
  err() { printf "Error: %s\n" "$1" >&2; exit 1; }
fi

require_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    err "Required command '$1' not found. Please install it and try again."
  fi
}

main() {
  require_cmd curl
  require_cmd tar

  # 1. Detect OS
  local os
  os="$(uname -s | tr '[:upper:]' '[:lower:]')"
  case "$os" in
    darwin) os="macos" ;;
    linux)  os="linux" ;;
    *)      err "Unsupported operating system: $os" ;;
  esac

  # 2. Detect Architecture
  local arch
  arch="$(uname -m)"
  case "$arch" in
    x86_64|amd64)  arch="amd64" ;;
    arm64|aarch64) arch="arm64" ;;
    *)             err "Unsupported architecture: $arch" ;;
  esac

  # Validate supported combinations
  if [ "$os" = "macos" ] && [ "$arch" != "arm64" ]; then
    err "macOS builds are currently only available for arm64 (Apple Silicon)."
  fi
  if [ "$os" = "linux" ] && [ "$arch" != "amd64" ]; then
    err "Linux builds are currently only available for amd64."
  fi

  # 3. Determine Release Tag (use argument, env var, or fetch latest from GitHub)
  local tag="${1:-${VERSION:-}}"
  local explicit_version=0
  if [ -n "$tag" ]; then
    explicit_version=1
  else
    info "Fetching latest release version..."
    local api_url="${GITHUB_API_HOST}/repos/${GITHUB_REPO}/releases/latest"
    local release_json
    if ! release_json="$(curl --proto '=https' --tlsv1.2 -fsSL \
      -H "Accept: application/vnd.github+json" \
      -H "User-Agent: mercury-installer" \
      "$api_url")"; then
      err "Could not fetch latest release metadata from ${api_url}."
    fi

    # Parse tag_name without requiring jq (sed consumes stdin so pipefail never trips SIGPIPE)
    tag="$(printf '%s\n' "$release_json" \
      | grep -o '"tag_name"[[:space:]]*:[[:space:]]*"[^"]*"' \
      | sed -n '1s/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' || true)"

    if [ -z "$tag" ]; then
      err "Could not determine latest version from GitHub. Pass a version explicitly (e.g., 1.0.6)."
    fi
  fi

  # 4. Construct Download URL
  # Release archive filenames strip leading 'release/' and 'v' prefixes from the tag.
  local archive_version="${tag#release/}"
  archive_version="${archive_version#v}"
  local archive_name="${BINARY_NAME}-${archive_version}-${os}-${arch}.tar.gz"
  local encoded_tag="${tag//\//%2F}"
  local base_download_url="${GITHUB_WEB_HOST}/${GITHUB_REPO}/releases/download/${encoded_tag}"
  local download_url="${base_download_url}/${archive_name}"

  # 5. Download and Extract in a Temporary Directory
  TMP_DIR="$(mktemp -d)"

  info "Downloading ${BINARY_NAME} ${tag} for ${os}/${arch}..."
  if ! curl --proto '=https' --tlsv1.2 -fsSL "$download_url" -o "${TMP_DIR}/${archive_name}"; then
    # If the user passed a bare version like "1.0.6" for a v-prefixed tag, retry with "v".
    if [ "$explicit_version" -eq 1 ] && [ "${tag#v}" = "$tag" ] && [ "${tag#release/}" = "$tag" ]; then
      local v_tag="v${tag}"
      local encoded_v_tag="${v_tag//\//%2F}"
      local v_base_url="${GITHUB_WEB_HOST}/${GITHUB_REPO}/releases/download/${encoded_v_tag}"
      local v_download_url="${v_base_url}/${archive_name}"
      if curl --proto '=https' --tlsv1.2 -fsSL "$v_download_url" -o "${TMP_DIR}/${archive_name}"; then
        tag="$v_tag"
        base_download_url="$v_base_url"
        download_url="$v_download_url"
      else
        err "Failed to download from ${download_url} (also tried ${v_download_url})."
      fi
    else
      err "Failed to download from ${download_url}"
    fi
  fi

  # Verify SHA-256 checksum against the release's SHA256SUMS when available
  if [ "${MERCURY_SKIP_CHECKSUM:-0}" != "1" ]; then
    local checksums_url="${base_download_url}/SHA256SUMS"
    if curl --proto '=https' --tlsv1.2 -fsSL "$checksums_url" -o "${TMP_DIR}/SHA256SUMS" 2>/dev/null; then
      local expected_sha
      expected_sha="$(awk -v f="$archive_name" '$2 == f || $2 == ("*" f) { print $1; exit }' "${TMP_DIR}/SHA256SUMS")"
      if [ -n "$expected_sha" ]; then
        info "Verifying SHA-256 checksum..."
        local actual_sha=""
        if command -v sha256sum >/dev/null 2>&1; then
          actual_sha="$(sha256sum "${TMP_DIR}/${archive_name}" | awk '{ print $1 }')"
        elif command -v shasum >/dev/null 2>&1; then
          actual_sha="$(shasum -a 256 "${TMP_DIR}/${archive_name}" | awk '{ print $1 }')"
        else
          err "Neither sha256sum nor shasum found; cannot verify download integrity (set MERCURY_SKIP_CHECKSUM=1 to bypass)."
        fi
        if [ "$actual_sha" != "$expected_sha" ]; then
          err "SHA-256 checksum mismatch for ${archive_name}! Expected ${expected_sha}, got ${actual_sha}."
        fi
      else
        warn "No entry for ${archive_name} in SHA256SUMS; skipping checksum verification."
      fi
    else
      warn "SHA256SUMS not available for release ${tag}; skipping checksum verification."
    fi
  fi

  info "Extracting archive..."
  tar -xzf "${TMP_DIR}/${archive_name}" -C "$TMP_DIR"

  # Locate the extracted binary (handles both root-level and nested directories in the tarball)
  local binary_path
  binary_path="$(find "$TMP_DIR" -type f -name "$BINARY_NAME" | sed -n '1p')"
  if [ -z "$binary_path" ]; then
    err "Could not find '${BINARY_NAME}' binary inside the downloaded archive."
  fi

  chmod 0755 "$binary_path"

  # 6. Install Binary atomically without elevated privileges
  info "Installing to ${INSTALL_DIR}/${BINARY_NAME}..."
  local dest="${INSTALL_DIR}/${BINARY_NAME}"

  if ! mkdir -p "$INSTALL_DIR" 2>/dev/null || [ ! -w "$INSTALL_DIR" ]; then
    err "Cannot write to ${INSTALL_DIR}. Re-run with a user-writable directory, e.g. INSTALL_DIR=\"\$HOME/.local/bin\"."
  fi

  TMP_DEST="$(mktemp "${INSTALL_DIR}/.${BINARY_NAME}.tmp.XXXXXX")"
  cp "$binary_path" "$TMP_DEST"
  chmod 0755 "$TMP_DEST"
  mv -f "$TMP_DEST" "$dest"
  TMP_DEST=""

  info "Successfully installed ${BINARY_NAME} (${tag}) to ${dest}!"

  case ":${PATH}:" in
    *":${INSTALL_DIR}:"*) ;;
    *)
      local path_expr="\"${INSTALL_DIR}:\$PATH\""
      if [ -n "${HOME:-}" ] && [ "${INSTALL_DIR#"${HOME}/"}" != "$INSTALL_DIR" ]; then
        path_expr="\"\$HOME/${INSTALL_DIR#"${HOME}/"}:\$PATH\""
      fi
      local export_line="export PATH=${path_expr}"
      local rc_file=""
      if [ -n "${HOME:-}" ]; then
        local shell_name
        shell_name="$(basename "${SHELL:-}")"
        case "$shell_name" in
          zsh) rc_file="${HOME}/.zshrc" ;;
          bash)
            if [ "$os" = "macos" ] && [ -f "${HOME}/.bash_profile" ] && [ ! -f "${HOME}/.bashrc" ]; then
              rc_file="${HOME}/.bash_profile"
            else
              rc_file="${HOME}/.bashrc"
            fi
            ;;
          *)
            if [ "$os" = "macos" ]; then
              rc_file="${HOME}/.zshrc"
            elif [ -f "${HOME}/.bashrc" ]; then
              rc_file="${HOME}/.bashrc"
            else
              rc_file="${HOME}/.profile"
            fi
            ;;
        esac
      fi

      local rc_updated=0
      if [ -n "$rc_file" ]; then
        if [ -f "$rc_file" ] && grep -Fqs "$export_line" "$rc_file" 2>/dev/null; then
          rc_updated=1
          info "${INSTALL_DIR} is already configured in ${rc_file}. Restart your terminal or run: source ${rc_file}"
        elif ( printf '\n# Added by Mercury installer\n%s\n' "$export_line" >> "$rc_file" ) 2>/dev/null; then
          rc_updated=1
          info "Added ${INSTALL_DIR} to PATH in ${rc_file}. Restart your terminal or run: source ${rc_file}"
        fi
      fi

      if [ "$rc_updated" -eq 0 ]; then
        warn "${INSTALL_DIR} is not on your PATH. Add it to your shell profile:"
        printf '  %s\n' "$export_line"
      fi
      ;;
  esac
}

main "$@"
