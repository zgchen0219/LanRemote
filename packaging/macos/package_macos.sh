#!/usr/bin/env bash
set -euo pipefail

fail() { printf 'macOS packaging: %s\n' "$*" >&2; exit 1; }

[[ "$(uname -s)" == Darwin ]] || fail "Run this script on macOS."
for tool in cmake ninja python3 otool install_name_tool lipo ditto plutil codesign hdiutil; do
    command -v "$tool" >/dev/null || fail "Required tool is missing: $tool."
done

root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd -P)"
cd -- "$root"
build_dir="${LANREMOTE_MACOS_BUILD_DIR:-$root/build-macos-package}"
dist_dir="${LANREMOTE_DIST_DIR:-$root/dist}"
deployment_target="${LANREMOTE_MACOS_DEPLOYMENT_TARGET:-12.3}"
mkdir -p -- "$build_dir" "$dist_dir"
build_dir="$(cd -- "$build_dir" && pwd -P)"
dist_dir="$(cd -- "$dist_dir" && pwd -P)"

cmake -S "$root" -B "$build_dir" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_BUILD_TESTS=OFF "-DCMAKE_OSX_DEPLOYMENT_TARGET=$deployment_target"
cmake --build "$build_dir" --target lanremote
program="$build_dir/lanremote"
version="$("$program" --version)"
[[ "$version" =~ ^LanRemote\ ([0-9]+\.[0-9]+\.[0-9]+)$ ]] ||
    fail "Cannot determine the version from lanremote --version."
version="${BASH_REMATCH[1]}"
architectures="$(lipo -archs "$program")"
case "$architectures" in
    arm64|x86_64) arch="$architectures" ;;
    "arm64 x86_64"|"x86_64 arm64") arch=universal2 ;;
    *) fail "Unsupported architecture set: $architectures." ;;
esac

qt_dir="$(sed -n 's/^Qt6_DIR:PATH=//p' "$build_dir/CMakeCache.txt")"
qt_prefix="$(cd -- "$qt_dir/../../.." && pwd -P)"
deploy="${MACDEPLOYQT:-}"
if [[ -z "$deploy" ]]; then
    for candidate in "$qt_prefix/bin/macdeployqt" "$qt_prefix/libexec/macdeployqt"; do
        if [[ -x "$candidate" ]]; then
            deploy="$candidate"
            break
        fi
    done
    if [[ -z "$deploy" ]]; then
        deploy="$(command -v macdeployqt || command -v macdeployqt6 || true)"
    fi
fi
deploy="$(command -v "$deploy" || true)"
[[ -n "$deploy" && -x "$deploy" ]] ||
    fail "Qt macdeployqt is missing. Set MACDEPLOYQT to the tool for the Qt installation used to build."

stage="$(mktemp -d "$dist_dir/.macos-package.XXXXXXXX")"
cleanup() { rm -rf -- "$stage"; }
trap cleanup EXIT
payload="$stage/payload"
app="$payload/LanRemote.app"
mkdir -p -- "$app/Contents/MacOS" "$app/Contents/Resources"
ditto "$program" "$app/Contents/MacOS/lanremote"
sed "s/@VERSION@/$version/g" "$root/packaging/macos/Info.plist.in" > "$app/Contents/Info.plist"

icon_svg="$root/packaging/assets/lanremote.svg"
cp -- "$icon_svg" "$app/Contents/Resources/lanremote.svg"
make_icon() {
    local iconset="$stage/lanremote.iconset" size
    mkdir -p -- "$iconset" || return
    sips -s format png "$icon_svg" --out "$stage/icon.png" >/dev/null 2>&1 || return
    for size in 16 32 128 256 512; do
        sips -z "$size" "$size" "$stage/icon.png" --out "$iconset/icon_${size}x${size}.png" >/dev/null || return
        sips -z "$((size * 2))" "$((size * 2))" "$stage/icon.png" \
            --out "$iconset/icon_${size}x${size}@2x.png" >/dev/null || return
    done
    iconutil -c icns "$iconset" -o "$app/Contents/Resources/lanremote.icns" || return
    plutil -insert CFBundleIconFile -string lanremote.icns "$app/Contents/Info.plist"
}
if ! make_icon; then
    printf 'Using the standard Finder icon; bundled SVG is available in Resources.\n'
fi

# Homebrew can compile Qt with a shared default plugin path even when Cocoa
# is only present in the formula directory. Configure a staging copy of the tool.
qt_plugin_dir=''
if [[ -x "$qt_prefix/bin/qmake" ]]; then
    qt_plugin_dir="$("$qt_prefix/bin/qmake" -query QT_INSTALL_PLUGINS)"
fi
if [[ ! -f "$qt_plugin_dir/platforms/libqcocoa.dylib" ]]; then
    for plugin_dir in "$qt_prefix/share/qt/plugins" "$qt_prefix/plugins"; do
        if [[ -f "$plugin_dir/platforms/libqcocoa.dylib" ]]; then
            mkdir -p -- "$stage/qt-tool/bin"
            ditto "$deploy" "$stage/qt-tool/bin/macdeployqt"
            ln -s "$qt_prefix/lib" "$stage/qt-tool/lib"
            printf '[Paths]\nPrefix = %s\nLibraries = lib\nPlugins = %s\n' "$qt_prefix" "$plugin_dir" \
                > "$stage/qt-tool/bin/qt.conf"
            deploy="$stage/qt-tool/bin/macdeployqt"
            break
        fi
    done
fi
"$deploy" "$app" -always-overwrite -no-codesign "-libpath=$qt_prefix/lib"
printf '[Paths]\nPlugins = PlugIns\n' > "$app/Contents/Resources/qt.conf"
[[ -f "$app/Contents/PlugIns/platforms/libqcocoa.dylib" ]] ||
    fail "macdeployqt did not bundle the Cocoa platform plugin."
library_dirs=("$qt_prefix/lib")
if command -v brew >/dev/null; then
    brew_prefix="$(brew --prefix)"
    library_dirs+=("$brew_prefix/lib")
    for formula_lib in "$brew_prefix"/opt/*/lib; do
        if [[ -d "$formula_lib" ]]; then
            library_dirs+=("$formula_lib")
        fi
    done
fi
python3 "$root/packaging/macos/relocate_bundle.py" "$app" "${library_dirs[@]}"
xattr -cr "$app"
plutil -lint "$app/Contents/Info.plist"
codesign --force --deep --sign - "$app"
codesign --verify --deep --strict "$app"
"$app/Contents/MacOS/lanremote" --version

ln -s /Applications "$payload/Applications"
dmg_name="LanRemote-${version}-macos-${arch}.dmg"
disk_image="$stage/$dmg_name"
hdiutil create -srcfolder "$payload" -volname LanRemote -format UDZO -ov "$disk_image"
hdiutil verify "$disk_image"

app_output="$dist_dir/LanRemote.app"
if [[ -e "$app_output" || -L "$app_output" ]]; then
    mv -- "$app_output" "$stage/Previous.app"
fi
if ! mv -- "$app" "$app_output"; then
    if [[ -e "$stage/Previous.app" || -L "$stage/Previous.app" ]]; then
        mv -- "$stage/Previous.app" "$app_output"
    fi
    fail "Could not place the verified app in $dist_dir."
fi
mv -f -- "$disk_image" "$dist_dir/$dmg_name"
printf 'Verified app: %s\nVerified dmg: %s\n' "$app_output" "$dist_dir/$dmg_name"

printf '%s\n' '如果 macOS 防火墙已开启，请允许 LanRemote.app 接收入站连接。'
