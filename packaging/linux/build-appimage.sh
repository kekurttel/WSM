#!/usr/bin/env bash
# Makes WSM-<version>-x86_64.AppImage from a finished build. It never downloads anything.
#   packaging/linux/build-appimage.sh BUILD_DIR
# appimagetool is taken from PATH or $TOOLS, and needs APPIMAGE_RUNTIME (the runtime file from
# AppImage/type2-runtime): without it appimagetool would fetch one itself.
# GTK and WebKitGTK stay the host's: WebKit starts helper programs from the paths it was built with,
# so a copy inside the image would not work.
set -euo pipefail
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

[ $# -eq 1 ] || die "usage: $0 BUILD_DIR"
build=$(cd "$1" && pwd)
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tool=$(PATH="${TOOLS:+$TOOLS:}$PATH" command -v appimagetool) || die "appimagetool isn't in PATH or \$TOOLS"
[ -f "${APPIMAGE_RUNTIME:-}" ] || die "set APPIMAGE_RUNTIME to the AppImage runtime file"

version=$(sed -n 's/.*kWsmVersion = "\([^"]*\)".*/\1/p' "$here/../../src/wsm-runtime/include/wsm/version.hpp")
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
app="$dir/WSM.AppDir"
DESTDIR="$app" cmake --install "$build" --prefix /usr
cp "$app/usr/share/applications/io.github.mxhm11cr.WSM.desktop" "$app/"
cp "$app/usr/share/icons/hicolor/256x256/apps/io.github.mxhm11cr.WSM.png" "$app/"
cat > "$app/AppRun" <<'RUN'
#!/bin/sh
exec "$(dirname "$(readlink -f "$0")")/usr/bin/WsmManager" "$@"
RUN
chmod 755 "$app/AppRun"
ARCH=x86_64 "$tool" --runtime-file "$APPIMAGE_RUNTIME" "$app" "WSM-$version-x86_64.AppImage"
