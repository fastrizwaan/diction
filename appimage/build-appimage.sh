#!/usr/bin/env bash
# Builds the Diction AppImage from the Flatpak build's /app tree and the parts of
# the installed GNOME runtime (and Mesa) that Diction uses.
#
# usage: build-appimage.sh APP_TREE OUTPUT.AppImage
#   APP_TREE  the Flatpak's /app (flatpak-builder's build-dir/files)
#
# Needs: python3; flatpak with org.gnome.Platform and org.freedesktop.Platform.GL.default
# installed for this architecture; curl, sha256sum. Downloads (checked by
# sha256) go to $DL, the AppDir is made in $WORK.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
APP_TREE=$(realpath "${1:?usage: build-appimage.sh APP_TREE OUTPUT.AppImage}")
OUT=$(realpath -m "${2:?usage: build-appimage.sh APP_TREE OUTPUT.AppImage}")
APP_ID=io.github.fastrizwaan.diction
MANIFEST=$REPO/flatpak/$APP_ID.yaml
ARCH=${ARCH:-$(uname -m)}
WORK=${WORK:-$(mktemp -d)}
DL=${DL:-$WORK/downloads}
APPDIR=$WORK/AppDir

case $ARCH in
    x86_64)
        LDSO=ld-linux-x86-64.so.2
        TOOL_SHA=ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0
        RUNTIME_SHA=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d ;;
    aarch64)
        LDSO=ld-linux-aarch64.so.1
        TOOL_SHA=f0837e7448a0c1e4e650a93bb3e85802546e60654ef287576f46c71c126a9158
        RUNTIME_SHA=00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444 ;;
    *) echo "Unsupported architecture: $ARCH" >&2; exit 1 ;;
esac
TRIPLET=$ARCH-linux-gnu

fetch() {  # url sha256 file
    local url=$1 sha=$2 file=$DL/$3
    mkdir -p "$DL"
    if ! echo "$sha  $file" | sha256sum -c --status 2>/dev/null; then
        echo "Downloading $url" >&2
        curl -sSLf --retry 3 -o "$file.part" "$url"
        echo "$sha  $file.part" | sha256sum -c --status || { echo "Checksum mismatch: $url" >&2; exit 1; }
        mv "$file.part" "$file"
    fi
    echo "$file"
}

location() {
    flatpak info --show-location "$1" 2>/dev/null || { echo "$1 is not installed" >&2; exit 1; }
}

GNOME=$(sed -n "s/^runtime-version: *'\([^']*\)'.*/\1/p" "$MANIFEST")
RT=$(location "org.gnome.Platform/$ARCH/$GNOME")/files
# Mesa's branch is the freedesktop version the GNOME runtime is based on.
GL_BRANCH=$(flatpak info -m "org.gnome.Platform/$ARCH/$GNOME" |
    awk '/^\[/ { on = ($0 == "[Extension org.freedesktop.Platform.Timezones]") }
         on && /^version *=/ { sub(/^version *= */, ""); print; exit }')
GL=$(location "org.freedesktop.Platform.GL.default/$ARCH/$GL_BRANCH")/files
RTLIB=$RT/lib/$TRIPLET

echo "Assembling $APPDIR from GNOME $GNOME and Mesa $GL_BRANCH"
rm -rf "$APPDIR"
mkdir -p "$APPDIR/lib" "$APPDIR/share" "$APPDIR/gio-modules"
cp -a "$APP_TREE/share/." "$APPDIR/share/"
# The search provider and D-Bus services need an installed app.
rm -rf "$APPDIR"/share/{app-info,runtime,dbus-1,gnome-shell}
sed -i '/^DBusActivatable=/d; /^X-Flatpak/d' "$APPDIR/share/applications/$APP_ID.desktop"

# The program, and what is loaded by name while it runs
install -Dm755 "$APP_TREE/bin/diction" "$APPDIR/lib/diction.bin"
mkdir -p "$APPDIR/lib/gtk-4.0" "$APPDIR/lib/dri" "$APPDIR/lib/gbm"
cp -aL "$RTLIB/gtk-4.0/." "$APPDIR/lib/gtk-4.0/"
cp -aL "$RTLIB/gconv" "$APPDIR/lib/gconv"
cp -aL "$GL/lib/gbm/." "$APPDIR/lib/gbm/"
cp -aL "$GL/lib/libEGL_mesa.so.0" "$APPDIR/lib/"
install -Dm755 "$(readlink -f "$RTLIB/$LDSO")" "$APPDIR/lib/$LDSO"
for lib in libEGL.so.1 libGL.so.1 libGLESv2.so.2; do cp -L "$RTLIB/$lib" "$APPDIR/lib/"; done

# WebKit's programs, and the ones Diction starts
PROGRAMS=$APPDIR/lib/programs
mkdir -p "$PROGRAMS" "$APPDIR/bin" "$APPDIR/libexec/webkitgtk-6.0" "$APPDIR/lib/$TRIPLET"
cp -L "$RT"/libexec/webkitgtk-6.0/WebKit{Web,Network,GPU}Process "$RT/bin/gst-launch-1.0" \
    "$APP_TREE/bin/wl-paste" "$PROGRAMS/"
cp -L "$(find "$RT/libexec/gstreamer-1.0" "$RTLIB/gstreamer-1.0" -name gst-plugin-scanner 2>/dev/null | head -n1)" "$PROGRAMS/"
for program in "$PROGRAMS"/*; do
    case ${program##*/} in WebKit*) dir=libexec/webkitgtk-6.0 ;; *) dir=bin ;; esac
    sed "s|@LDSO@|$LDSO|g" "$HERE/run-bundled" > "$APPDIR/$dir/${program##*/}"
    chmod 755 "$APPDIR/$dir/${program##*/}"
done
cp -aL "$RTLIB/webkitgtk-6.0" "$APPDIR/lib/$TRIPLET/"
cp -L "$RTLIB/libwebkitgtk-6.0.so.4" "$RTLIB/libp11-kit.so.0" "$APPDIR/lib/"
python3 "$HERE/relative-paths.py" "$APPDIR/lib/libwebkitgtk-6.0.so.4" \
    /usr/libexec/webkitgtk-6.0 "/usr/lib/$TRIPLET/webkitgtk-6.0/injected-bundle/"

# HTTPS: the certificates are the computer's own. Distributions keep them in
# different places, so the links in ca/ point to all of these; those that don't
# exist are skipped. (GnuTLS ignores paths set in p11-kit-trust.module.)
mkdir -p "$APPDIR/ca"
ln -s /etc/ssl/certs/ca-certificates.crt "$APPDIR/ca/1.pem"  # Debian, Ubuntu, Arch, newer Fedora
ln -s /etc/pki/tls/certs/ca-bundle.crt "$APPDIR/ca/2.pem"    # RHEL, older Fedora
ln -s /etc/ssl/ca-bundle.pem "$APPDIR/ca/3.pem"              # openSUSE
ln -s /etc/ssl/cert.pem "$APPDIR/ca/4.pem"                   # Alpine and others
mkdir -p "$APPDIR/lib/$TRIPLET/pkcs11" "$APPDIR/share/p11-kit/modules"
cp -L "$RTLIB/pkcs11/p11-kit-trust.so" "$APPDIR/lib/$TRIPLET/pkcs11/"
cp -L "$RTLIB/gio/modules/libgiognutls.so" "$APPDIR/gio-modules/"
cp "$RT/share/p11-kit/modules/p11-kit-trust.module" "$APPDIR/share/p11-kit/modules/"
python3 "$HERE/relative-paths.py" "$APPDIR/lib/libp11-kit.so.0" \
    /usr/share/p11-kit/modules "/usr/lib/$TRIPLET/pkcs11"
python3 "$HERE/relative-paths.py" "$APPDIR/lib/$TRIPLET/pkcs11/p11-kit-trust.so" \
    /etc/pki/ca-trust/source:/usr/share/pki/ca-trust-source=ca/1.pem:ca/2.pem:ca/3.pem:ca/4.pem

# Sound: what dictionaries use, played through PulseAudio, PipeWire or ALSA
mkdir -p "$APPDIR/lib/gstreamer-1.0"
for plugin in alsa apetag app audioconvert audiofx audioparsers audiorate audioresample autodetect \
    coreelements flac gio icydemux id3demux isomp4 mpg123 ogg opus opusparse playback pulseaudio \
    soup speex typefindfunctions volume vorbis wavparse; do
    cp -L "$RTLIB/gstreamer-1.0/libgst$plugin.so" "$APPDIR/lib/gstreamer-1.0/"
done

python3 "$HERE/drop-rpath.py" "$APPDIR"

# Every library those need, found with the runtime's own loader
mapfile -t objects < <(find "$APPDIR/lib" "$APPDIR/gio-modules" -type f \( -name '*.so*' -o -name diction.bin -o -path '*/programs/*' \) ! -name "$LDSO" ! -path '*/gconv/*')
list_libraries() {  # loader library-path
    for object in "${objects[@]}"; do
        "$1" --inhibit-cache --library-path "$2" --list "$object"
    done > "$WORK/libs.txt"
    if grep 'not found' "$WORK/libs.txt"; then echo "Libraries are missing" >&2; exit 1; fi
}
list_libraries "$RTLIB/$LDSO" "$APP_TREE/lib:$GL/lib:$RTLIB:$RTLIB/pulseaudio:$RT/lib"
sed -n 's/^[[:space:]]*\([^ /]*\) => \(\/[^ ]*\) (.*/\1 \2/p' "$WORK/libs.txt" | sort -u |
while read -r name path; do
    case $path in
        "$APPDIR"/*) continue ;;
        "$APP_TREE"/*|"$GL"/*|"$RT"/*) ;;
        # The built-in search path of a runtime library, which means the
        # runtime's /usr, led to the computer that builds this.
        /usr/*) path=$RT/${path#/usr/} ;;
        *) echo "$path is not from the runtime" >&2; exit 1 ;;
    esac
    [ -e "$APPDIR/lib/$name" ] || cp -L "$path" "$APPDIR/lib/$name"
done
python3 "$HERE/drop-rpath.py" "$APPDIR/lib"

# Now everything has to come from the AppImage itself.
mapfile -t -O "${#objects[@]}" objects < <(find "$APPDIR/lib" -maxdepth 1 -name '*.so*' ! -name "$LDSO")
list_libraries "$APPDIR/lib/$LDSO" "$APPDIR/lib"
if sed -n 's/^.* => \(\/[^ ]*\) (.*/\1/p' "$WORK/libs.txt" | sort -u | grep -vF "$APPDIR/"; then
    echo "These libraries are not from the AppImage" >&2; exit 1
fi

# Data: settings schemas, icons, keyboard layouts and Mesa's configuration
mkdir -p "$APPDIR/share/glib-2.0" "$APPDIR/share/X11" "$APPDIR/share/icons" "$APPDIR/share/glvnd"
cp -aL "$RT/share/glib-2.0/schemas" "$APPDIR/share/glib-2.0/"
cp -aL "$RT/share/X11/xkb" "$RT/share/X11/locale" "$APPDIR/share/X11/"
cp -a "$RT/share/icons/Adwaita" "$APPDIR/share/icons/"
rm -rf "$APPDIR/share/icons/Adwaita/cursors"
cp -n "$RT/share/icons/hicolor/index.theme" "$APPDIR/share/icons/hicolor/"
cp -aL "$GL/share/drirc.d" "$APPDIR/share/"
cp -aL "$GL/share/glvnd/egl_vendor.d" "$APPDIR/share/glvnd/" 2>/dev/null ||
    cp -aL "$GL/glvnd/egl_vendor.d" "$APPDIR/share/glvnd/"

# The AppImage's own files
sed "s|@LDSO@|$LDSO|g" "$HERE/AppRun" > "$APPDIR/AppRun"
install -m755 "$HERE/host-exec" "$APPDIR/"
chmod 755 "$APPDIR/AppRun"
cp "$APPDIR/share/applications/$APP_ID.desktop" "$APPDIR/"
cp "$APPDIR/share/icons/hicolor/scalable/apps/$APP_ID.svg" "$APPDIR/"
ln -s "$APP_ID.svg" "$APPDIR/.DirIcon"
mkdir -p "$APPDIR/usr/share/metainfo"
cp "$APPDIR/share/metainfo/$APP_ID.metainfo.xml" "$APPDIR/usr/share/metainfo/$APP_ID.appdata.xml"

TOOL=$(fetch "https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-$ARCH.AppImage" "$TOOL_SHA" "appimagetool-$ARCH.AppImage")
RUNTIME=$(fetch "https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-$ARCH" "$RUNTIME_SHA" "runtime-$ARCH")
chmod +x "$TOOL"
du -sh "$APPDIR"
ARCH=$ARCH "$TOOL" --appimage-extract-and-run --no-appstream --comp zstd \
    --runtime-file "$RUNTIME" "$APPDIR" "$OUT"
ls -l "$OUT"
