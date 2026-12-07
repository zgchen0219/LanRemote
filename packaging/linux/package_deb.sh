#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
build_dir=${1:-${LANREMOTE_UBUNTU_BUILD_DIR:-"$root/build-ubuntu"}}
dist_dir=${LANREMOTE_DIST_DIR:-"$root/dist"}
maintainer=${LANREMOTE_DEB_MAINTAINER:-"LanRemote Contributors <lanremote@localhost>"}
if [[ ${1:-} == --help || ${1:-} == -h ]]; then
  printf 'Usage: %s [release-build-directory]\n' "$0"
  exit 0
fi
if [[ $# -gt 1 || $(uname -s) != Linux ]]; then
  printf 'Run this packaging script on the target Ubuntu release.\n' >&2
  exit 2
fi
if [[ $maintainer == *$'\n'* || $maintainer == *$'\r'* ]]; then
  printf 'Invalid Debian Maintainer field.\n' >&2
  exit 2
fi

cache="$build_dir/CMakeCache.txt"
if [[ ! -x $build_dir/lanremote || ! -f $cache ]]; then
  printf 'Build first with packaging/linux/build_ubuntu.sh.\n' >&2
  exit 1
fi
if ! grep -qx 'LANREMOTE_BUILD_GUI:BOOL=ON' "$cache" ||
   ! grep -qx 'LANREMOTE_ENABLE_WAYLAND:BOOL=ON' "$cache" ||
   ! grep -qx 'CMAKE_BUILD_TYPE:STRING=Release' "$cache"; then
  printf 'The package needs a Release GUI build with Wayland enabled.\n' >&2
  exit 1
fi
if ! grep -qx 'CMAKE_INSTALL_PREFIX:PATH=/usr' "$cache"; then
  printf 'Rebuild with the /usr install prefix.\n' >&2
  exit 1
fi
cmake_bin=$(sed -n 's/^CMAKE_COMMAND:INTERNAL=//p' "$cache")
version=$("$build_dir/lanremote" --version | awk '$1 == "LanRemote" {print $2}')
if [[ -z $version ]]; then
  printf 'Unable to identify the LanRemote version.\n' >&2
  exit 1
fi
dpkg --validate-version "$version"
arch=$(dpkg-architecture -qDEB_HOST_ARCH)
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
package="$stage/package"
work="$stage/dependencies"
mkdir -p "$package/DEBIAN" "$work/debian" "$dist_dir"
cat > "$work/debian/control" <<CONTROL
Source: lanremote
Section: net
Priority: optional
Maintainer: $maintainer

Package: lanremote
Architecture: any
Description: Local network remote desktop
CONTROL

DESTDIR="$package" "$cmake_bin" --install "$build_dir"
test -x "$package/usr/bin/lanremote"
test -f "$package/usr/share/icons/hicolor/scalable/apps/lanremote.svg"
desktop-file-validate "$package/usr/share/applications/lanremote.desktop"
deps=$(
  cd "$work"
  dpkg-shlibdeps -O -e"$package/usr/bin/lanremote"
)
case "$deps" in
  shlibs:Depends=*) deps=${deps#shlibs:Depends=} ;;
  *) printf 'Unable to determine Debian shared-library dependencies.\n' >&2; exit 1 ;;
esac
if [[ -z $deps ]]; then
  printf 'Unable to determine Debian shared-library dependencies.\n' >&2
  exit 1
fi
cat > "$package/DEBIAN/control" <<CONTROL
Package: lanremote
Version: $version
Section: net
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Depends: $deps, qt6-qpa-plugins, qt6-wayland, pipewire, xdg-desktop-portal
Recommends: xdg-desktop-portal-gnome | xdg-desktop-portal-kde
Description: Local network remote desktop
 Remote desktop host and viewer with TLS, clipboard sharing and file transfer.
CONTROL

output="$dist_dir/lanremote_${version}_${arch}.deb"
dpkg-deb --root-owner-group --build "$package" "$output"
dpkg-deb --info "$output"
dpkg-deb --contents "$output"
printf 'Ubuntu package: %s\n' "$output"
