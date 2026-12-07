#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
build_dir=${LANREMOTE_UBUNTU_BUILD_DIR:-"$root/build-ubuntu"}
dependencies=(
  build-essential cmake ninja-build pkg-config python3-venv ca-certificates
  qt6-base-dev libqt6opengl6-dev qt6-qpa-plugins qt6-wayland libgl1-mesa-dev
  libavcodec-dev libavutil-dev libswscale-dev libssl-dev libspdlog-dev nlohmann-json3-dev
  libasio-dev libgtest-dev libx11-dev libxext-dev libxdamage-dev libxfixes-dev libxtst-dev libxrandr-dev
  libpipewire-0.3-dev libdbus-1-dev libva-dev libdrm-dev pipewire xdg-desktop-portal
  dpkg-dev desktop-file-utils
)
if [[ $(uname -s) == Linux && -r /etc/os-release ]]; then
  if (source /etc/os-release; [[ ${ID:-} == ubuntu ]] && dpkg --compare-versions "${VERSION_ID:-0}" ge 24.04); then
    dependencies+=(libei-dev)
  fi
fi

print_dependencies() {
  printf 'sudo apt update\nsudo apt install'
  printf ' %s' "${dependencies[@]}"
  printf '\n'
}

case "${1:-}" in
  --deps) print_dependencies; exit 0 ;;
  --help|-h)
    printf 'Usage: %s [--deps | --install-deps]\n' "$0"
    exit 0 ;;
  --install-deps|'') ;;
  *) printf 'Unrecognized argument: %s\n' "$1" >&2; exit 2 ;;
esac
if [[ $# -gt 1 || $(uname -s) != Linux ]]; then
  printf 'Run this build on the target Ubuntu release. Use --deps to print dependencies.\n' >&2
  exit 2
fi

if [[ ${1:-} == --install-deps ]]; then
  if [[ $EUID -eq 0 ]]; then
    apt-get update
    apt-get install -- "${dependencies[@]}"
  else
    sudo apt-get update
    sudo apt-get install -- "${dependencies[@]}"
  fi
else
  print_dependencies
fi

cmake_bin=$(command -v "${LANREMOTE_CMAKE:-cmake}" || true)
version=
if [[ -n $cmake_bin ]]; then
  version=$("$cmake_bin" --version | awk 'NR == 1 {print $3}')
fi
if [[ -z $version ]] || ! dpkg --compare-versions "$version" ge 3.24; then
  venv="$build_dir/cmake-venv"
  python3 -m venv "$venv"
  "$venv/bin/python" -m pip install --disable-pip-version-check 'cmake==3.31.6'
  cmake_bin="$venv/bin/cmake"
fi
ctest_bin="$(dirname -- "$cmake_bin")/ctest"
"$cmake_bin" -S "$root" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr \
  -DCMAKE_INSTALL_BINDIR=bin -DCMAKE_INSTALL_DATADIR=share \
  -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_BUILD_TESTS=ON -DLANREMOTE_ENABLE_WAYLAND=ON
"$cmake_bin" --build "$build_dir"
"$ctest_bin" --test-dir "$build_dir" --output-on-failure
printf 'Ubuntu build verified: %s/lanremote\n' "$build_dir"
