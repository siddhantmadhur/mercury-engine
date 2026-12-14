#!/usr/bin/env bash
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Checks that required Fedora packages/tools are installed on the shell runner.
# Never installs packages itself; if anything is missing, prints the exact
# `sudo dnf install -y ...` command and exits with status 1.
#
# Usage:
#   scripts/check_fedora_deps.sh [profile]
#
# Profiles:
#   format-cpp | license | format-go | go-test | build | release | pages | all

set -euo pipefail

PROFILE="${1:-all}"

if [[ -r /etc/os-release ]]; then
  # shellcheck disable=SC1091
  . /etc/os-release
  if [[ "${ID:-}" != "fedora" && " ${ID_LIKE:-} " != *" fedora "* ]]; then
    echo "error: Mercury Linux CI only supports Fedora (detected: ${PRETTY_NAME:-unknown})." >&2
    exit 1
  fi
fi

MISSING_REASONS=()
MISSING_PKGS=()

add_missing_pkg() {
  local pkg="$1"
  local existing
  for existing in "${MISSING_PKGS[@]+"${MISSING_PKGS[@]}"}"; do
    if [[ "$existing" == "$pkg" ]]; then
      return 0
    fi
  done
  MISSING_PKGS+=("$pkg")
}

require_cmd() {
  local cmd="$1"
  local pkg="$2"
  if ! command -v "$cmd" >/dev/null 2>&1; then
    MISSING_REASONS+=("command '${cmd}' (package: ${pkg})")
    add_missing_pkg "$pkg"
  fi
}

require_rpm() {
  local pkg="$1"
  if ! command -v rpm >/dev/null 2>&1; then
    MISSING_REASONS+=("rpm tool unavailable to verify package '${pkg}'")
    add_missing_pkg "$pkg"
    return 0
  fi
  if ! rpm -q --whatprovides "$pkg" >/dev/null 2>&1; then
    MISSING_REASONS+=("package '${pkg}'")
    add_missing_pkg "$pkg"
  fi
}

check_format_cpp() {
  require_cmd git git
  require_cmd clang-format clang-tools-extra
}

check_license() {
  require_cmd python3 python3
}

check_format_go() {
  require_cmd gofmt golang
}

check_go_test() {
  require_cmd bash bash
  require_cmd go golang
}

check_build() {
  require_cmd clang clang
  require_cmd clang++ clang
  require_cmd ld.lld lld
  require_cmd llvm-profdata llvm
  require_cmd llvm-cov llvm
  require_cmd cmake cmake
  require_cmd ninja ninja-build
  require_cmd ccache ccache
  require_cmd git git
  require_cmd perl perl
  require_cmd python3 python3
  require_cmd pkg-config pkgconf-pkg-config
  require_cmd go golang
  require_cmd curl curl

  require_rpm gcc-c++
  require_rpm compiler-rt
  require_rpm vulkan-loader-devel
  require_rpm vulkan-headers
  require_rpm vulkan-validation-layers
  require_rpm vulkan-tools
  require_rpm spirv-tools
  require_rpm mesa-vulkan-drivers
  require_rpm libX11-devel
  require_rpm libXrandr-devel
  require_rpm libXinerama-devel
  require_rpm libXcursor-devel
  require_rpm libXi-devel
  require_rpm libxcb-devel
  require_rpm wayland-devel
  require_rpm libxkbcommon-devel
  require_rpm wayland-protocols-devel
  require_rpm freetype-devel
  require_rpm fontconfig-devel
  require_cmd cargo cargo
  require_rpm libcurl-devel
}

check_release() {
  require_cmd bash bash
  require_cmd curl curl
  require_cmd python3 python3
  require_cmd git git
}

check_pages() {
  require_cmd doxygen doxygen
}

case "$PROFILE" in
  format-cpp) check_format_cpp ;;
  license)    check_license ;;
  format-go)  check_format_go ;;
  go-test)    check_go_test ;;
  build)      check_build ;;
  release)    check_release ;;
  pages)      check_pages ;;
  all)
    check_format_cpp
    check_license
    check_format_go
    check_go_test
    check_build
    check_release
    check_pages
    ;;
  *)
    echo "error: unknown profile '${PROFILE}'" >&2
    echo "usage: $0 [format-cpp|license|format-go|go-test|build|release|pages|all]" >&2
    exit 2
    ;;
esac

if [[ ${#MISSING_PKGS[@]} -gt 0 ]]; then
  echo "ERROR: Missing required Fedora dependencies for CI profile '${PROFILE}':" >&2
  for reason in "${MISSING_REASONS[@]}"; do
    echo "  - ${reason}" >&2
  done
  echo "" >&2
  echo "Install the missing packages on the Fedora runner with:" >&2
  echo "  sudo dnf install -y ${MISSING_PKGS[*]}" >&2
  exit 1
fi

echo "All required Fedora dependencies for '${PROFILE}' are installed."
