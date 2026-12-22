#!/bin/zsh
# Runs inside the macOS runtime (as the runtime user, passwordless sudo). Installs whatever Mac
# software is in <file>: .dmg (any layout, license prompts accepted), .pkg/.mpkg, .zip, .tar(.gz),
# or an .app bundle. Installing inside macOS keeps code signatures, symlinks and xattrs intact.
#
#   wsm-install.sh <file> <icon-dir>
#
# Output (stdout), one line per installed app:
#   APP <bundle id>\t<name>\t<version>\t<app path>\t<icon png>
# Progress/errors go to stderr as "STAGE <text>" / "ERROR <text>".
setopt NULL_GLOB
f="$1"; icons="${2:-$HOME/Library/Caches/WSM/icons}"
mkdir -p "$icons"
work=$(mktemp -d /tmp/wsm-install.XXXXXX)
marker="$work/.marker"; touch "$marker"; sleep 1
mounts=()
cleanup() { for m in $mounts; do hdiutil detach "$m" -force -quiet 2>/dev/null; done; rm -rf "$work"; }
trap cleanup EXIT
stage() { echo "STAGE $*" >&2; }
fail() { echo "ERROR $*" >&2; exit 1; }

typeset -a installed

# Make an installed app launchable in the runtime. Apps "appeared but never opened" when:
#  - quarantine flags survived (Gatekeeper then blocks the first open with a hidden prompt),
#  - the bundle came from Windows as a folder and lost its executable bits,
#  - its code signature no longer matched (patched or partially copied apps are killed at launch),
#  - it contains only Apple-silicon code, which this Intel runtime can't run.
# Only Apple-silicon code, which macOS before 27 can't run on an Intel processor.
arm_only() {
    local plist="$1/Contents/Info.plist" exe archs
    (( ${$(sw_vers -productVersion)%%.*} < 27 )) || return 1
    exe=$(/usr/libexec/PlistBuddy -c "Print :CFBundleExecutable" "$plist" 2>/dev/null)
    [[ -n "$exe" && -f "$1/Contents/MacOS/$exe" ]] || return 1
    archs=$(file -b "$1/Contents/MacOS/$exe" 2>/dev/null | grep -oE 'x86_64|arm64e?' | sort -u | tr '\n' ' ')
    [[ -n "$archs" && "$archs" != *x86_64* ]] || return 1
    echo "ERROR ${1:t:r} is built only for Apple silicon Macs ($archs) and can't run in WSM; download its Intel or Universal version" >&2
}

fixup_app() {
    local a="$1" plist="$1/Contents/Info.plist" exe bin archs
    [[ -f "$plist" ]] || return 0
    sudo xattr -dr com.apple.quarantine "$a" 2>/dev/null
    sudo xattr -dr com.apple.provenance "$a" 2>/dev/null
    exe=$(/usr/libexec/PlistBuddy -c "Print :CFBundleExecutable" "$plist" 2>/dev/null)
    bin="$a/Contents/MacOS/$exe"
    [[ -n "$exe" && -f "$bin" ]] || return 0
    [[ -x "$bin" ]] || sudo chmod -R a+rX,u+w "$a" 2>/dev/null
    [[ -x "$bin" ]] || sudo chmod a+x "$a"/Contents/MacOS/* 2>/dev/null
    # file, not lipo (an Xcode stub on macOS 27, which opens a dialog). 27 translates arm64 apps.
    archs=$(file -b "$bin" 2>/dev/null | grep -oE 'x86_64|arm64e?' | sort -u | tr '\n' ' ')
    if (( ${$(sw_vers -productVersion)%%.*} < 27 )) && [[ -n "$archs" && "$archs" != *x86_64* ]]; then
        echo "ERROR ${a:t:r} is built only for Apple silicon Macs ($archs) and can't run in WSM; download its Intel or Universal version" >&2
        return 2
    fi
    # Apple's own apps (Xcode: a 10 GB bundle whose deep check takes many minutes) are trusted
    # as shipped; others are checked and re-signed ad hoc only when their signature is broken.
    local bid=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$plist" 2>/dev/null)
    if [[ "$bid" != com.apple.* ]] && ! codesign --verify --deep --strict "$a" >/dev/null 2>&1; then
        stage "Repairing the signature of ${a:t:r}"
        sudo codesign --force --deep --sign - "$a" >/dev/null 2>&1 || true
    fi
    # Xcode: accept its license and install its first-launch components now. Otherwise the first
    # open shows a license sheet and an "Install additional components" prompt, which sat behind
    # other windows or ended with Xcode quitting.
    if [[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$plist" 2>/dev/null)" == com.apple.dt.Xcode ]]; then
        stage "Preparing Xcode for its first launch"
        local dev="$a/Contents/Developer"
        sudo xcode-select -s "$dev" >/dev/null 2>&1
        sudo "$dev/usr/bin/xcodebuild" -license accept >/dev/null 2>&1
        sudo "$dev/usr/bin/xcodebuild" -runFirstLaunch >&2 2>&1 || true
        sudo /usr/sbin/DevToolsSecurity -enable >/dev/null 2>&1
        sudo dseditgroup -o edit -a wsm -t user _developer >/dev/null 2>&1
    fi
    # Register with Launch Services so `open -b <id>` finds it at once.
    /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$a" >/dev/null 2>&1 &!
    return 0
}

install_app() {             # copy an .app bundle into /Applications
    local src="$1" dst="/Applications/${1:t}"
    [[ "${src:A}" == "${dst:A}" ]] && return 0
    stage "Installing ${1:t:r}"
    sudo rm -rf "$dst"
    sudo ditto "$src" "$dst" || fail "couldn't copy ${1:t}"
    sudo xattr -dr com.apple.quarantine "$dst" 2>/dev/null
    installed+=("$dst")
}

install_pkg() {             # run Apple's installer on a package
    stage "Running installer for ${1:t:r}"
    sudo installer -pkg "$1" -target / >&2 || fail "the package installer failed for ${1:t}"
    # Apps the package created or replaced.
    for a in /Applications/*.app /Applications/*/*.app; do
        [[ -n $(find "$a" -maxdepth 0 -cnewer "$marker" 2>/dev/null) ]] && installed+=("$a")
    done
}

handle_dir() {              # install the apps (or else packages) found in a folder
    local d="$1" found=0
    for a in "$d"/*.app "$d"/*/*.app; do
        # Disk images carry a link to /Applications: never look through links, and never
        # treat something already in /Applications as the thing to install.
        [[ -L "$a" || -L "${a:h}" ]] && continue
        [[ "${a:A}" == /Applications/* ]] && continue
        install_app "$a"; found=1
    done
    (( found )) && return 0
    for p in "$d"/*.pkg "$d"/*.mpkg "$d"/*/*.pkg "$d"/*/*.mpkg; do
        [[ -L "$p" || -L "${p:h}" ]] && continue
        install_pkg "$p"; found=1
    done
    (( found )) && return 0
    for i in "$d"/*.dmg "$d"/*.zip; do handle_file "$i"; found=1; done
    (( found )) || fail "no Mac app was found inside"
}

handle_file() {
    local x="$1"
    case "${x:l}" in
        *.app|*.app/)  install_app "${x%/}" ;;
        *.pkg|*.mpkg)  install_pkg "$x" ;;
        *.dmg)
            stage "Opening disk image"
            local mp="$work/mnt${#mounts}"
            mkdir -p "$mp"
            yes | hdiutil attach -nobrowse -readonly -noautoopen -noverify -mountpoint "$mp" "$x" >/dev/null 2>&1 \
                || fail "the disk image couldn't be opened"
            mounts+=("$mp")
            handle_dir "$mp" ;;
        *.zip)
            stage "Unpacking"
            local out="$work/zip${RANDOM}"; mkdir -p "$out"
            ditto -x -k "$x" "$out" || fail "the archive couldn't be unpacked"
            rm -rf "$out/__MACOSX"
            handle_dir "$out" ;;
        *.xip)
            # Apple's signed archives (Xcode from developer.apple.com). Expanding Xcode takes a
            # while and needs ~3x the archive's size free.
            stage "Unpacking ${x:t:r} (this can take a while)"
            local out="$work/xip${RANDOM}"; mkdir -p "$out"
            ( cd "$out" && xip --expand "$x" >&2 ) || fail "the archive couldn't be unpacked"
            rm -f "$x"
            handle_dir "$out" ;;
        *.tar|*.tar.gz|*.tgz|*.tar.bz2|*.tar.xz)
            stage "Unpacking"
            local out="$work/tar${RANDOM}"; mkdir -p "$out"
            tar -xf "$x" -C "$out" || fail "the archive couldn't be unpacked"
            handle_dir "$out" ;;
        *) if [[ -d "$x" ]]; then handle_dir "$x"; else fail "this isn't a Mac app, disk image or package"; fi ;;
    esac
}

if [[ "$f" == --builtin ]]; then
    # An app that ships with macOS (Safari, TextEdit, …): nothing to copy, just report it.
    a="$2"; icons="${3:-$HOME/Library/Caches/WSM/icons}"; mkdir -p "$icons"
    [[ "$a" == /Applications/*.app || "$a" == /System/Applications/*.app || "$a" == /System/Applications/Utilities/*.app || "$a" == /System/Library/CoreServices/Finder.app ]] \
        || fail "that isn't a built-in Mac app"
    [[ -d "$a" ]] || fail "${a:t:r} isn't part of this macOS"
    installed+=("$a")
else
    [[ -e "$f" ]] || fail "file not found"
    handle_file "$f"
fi
(( ${#installed} )) || fail "nothing was installed"

stage "Finishing"
typeset -a runnable
for a in ${(u)installed}; do
    if [[ "$f" != --builtin ]]; then
        # A copy that can't open isn't left behind: it was later listed as an app of this Mac.
        if arm_only "$a"; then [[ "$a" == /Applications/*.app ]] && sudo rm -rf "$a"; continue; fi
        fixup_app "$a" || continue
    elif arm_only "$a"; then continue
    fi
    runnable+=("$a")
done
(( ${#runnable} )) || fail "the installed app can't run on this Intel-based macOS runtime"
for a in ${runnable}; do
    plist="$a/Contents/Info.plist"
    [[ -f "$plist" ]] || continue
    id=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$plist" 2>/dev/null)
    name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleDisplayName" "$plist" 2>/dev/null)
    [[ -z "$name" ]] && name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$plist" 2>/dev/null)
    [[ -z "$name" ]] && name="${a:t:r}"
    ver=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" "$plist" 2>/dev/null)
    [[ -z "$id" ]] && continue
    png="$icons/$id.png"
    # Prefer an app's own .icns: sips does not need a fully started graphical session.
    iconfile=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIconFile' "$plist" 2>/dev/null)
    [[ -n "$iconfile" && "$iconfile" != *.icns ]] && iconfile="$iconfile.icns"
    [[ -n "$iconfile" && -f "$a/Contents/Resources/$iconfile" ]] && \
        /usr/bin/sips -s format png "$a/Contents/Resources/$iconfile" --out "$png" >/dev/null 2>&1 || true
    # Some of Apple's apps ship an empty placeholder .icns (Books: all transparent, 1.8 KB as a
    # 256 px PNG, #252); their real icon is in the asset catalog, which Finder's icon below draws.
    [[ -s "$png" ]] && (( $(stat -f %z "$png") < 4096 )) && rm -f "$png"
    # Fall back to Finder's icon for apps using asset catalogs.
    if [[ ! -s "$png" ]]; then
    osascript -l JavaScript - "$a" "$png" >/dev/null 2>&1 <<'JXA' &
ObjC.import('AppKit');
function run(argv) {
  var img = $.NSWorkspace.sharedWorkspace.iconForFile(argv[0]);
  img.setSize($.NSMakeSize(256, 256));
  var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
    null, 256, 256, 8, 4, true, false, "NSCalibratedRGBColorSpace", 0, 0);
  $.NSGraphicsContext.saveGraphicsState;
  $.NSGraphicsContext.setCurrentContext($.NSGraphicsContext.graphicsContextWithBitmapImageRep(rep));
  img.drawInRectFromRectOperationFraction($.NSMakeRect(0, 0, 256, 256), $.NSZeroRect, 2, 1.0);
  $.NSGraphicsContext.restoreGraphicsState;
  rep.representationUsingTypeProperties(4, $()).writeToFileAtomically(argv[1], true);
}
JXA
    # AppKit may hang during a fresh macOS login. A missing icon must not block app registration.
    icon_pid=$!
    # Its own output goes nowhere: a sleep left holding stdout kept SSH open for the full 30 s.
    ( sleep 30; kill "$icon_pid" 2>/dev/null ) </dev/null >/dev/null 2>&1 &
    icon_watchdog=$!
    wait "$icon_pid" 2>/dev/null || true
    kill "$icon_watchdog" 2>/dev/null || true
    wait "$icon_watchdog" 2>/dev/null || true
    fi
    printf 'APP %s\t%s\t%s\t%s\t%s\n' "$id" "$name" "$ver" "$a" "$png"
done
