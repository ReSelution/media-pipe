#!/bin/sh
# Installs Amazon Music (Windows version) into a new Bottles bottle together
# with media-pipe, which bridges its media controls to MPRIS.
#
#   ./install.sh [bottle name]        default name: Amazon-Music-mp
#
# Running it again on an existing bottle with the app installed skips the
# download and installation and only updates the media-pipe parts.
#
# Needs: flatpak Bottles (com.usebottles.bottles) with the runner below, curl,
# and both meson build dirs of this repo (build-win32, build-linux).
# Optional: wrestool + icotool (icoutils) for the menu icon.
set -eu

BOTTLE=${1:-Amazon-Music-mp}
RUNNER=${MEDIA_PIPE_RUNNER:-soda-11.0-10}
APP_ID=com.usebottles.bottles
BOTTLES_DATA="$HOME/.var/app/$APP_ID/data/bottles"
PREFIX="$BOTTLES_DATA/bottles/$BOTTLE"
REPO=$(cd "$(dirname "$0")" && pwd)
DLL="$REPO/build-win32/src/smtc/windows.media.mediacontrol.dll"
DAEMON="$REPO/build-linux/src/daemon/media-pipe-daemon"
BIN_DIR="$HOME/.local/bin"
APPS_DIR="$HOME/.local/share/applications"
ICON_DIR="$HOME/.local/share/icons/hicolor/256x256/apps"

# Amazon's download page asks this endpoint for the current installer and
# only gets a Windows build when the user agent says Windows.
VERSION_API=https://qatgqujbd2.execute-api.us-west-2.amazonaws.com/prod/getCurrentVersion
WINDOWS_UA='Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36'

say() { printf '==> %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
bottles_cli() { flatpak run --command=bottles-cli "$APP_ID" "$@"; }

# ---- checks -----------------------------------------------------------------

command -v curl >/dev/null || die "curl is missing"
flatpak info "$APP_ID" >/dev/null 2>&1 || die "Bottles is not installed as flatpak ($APP_ID)"
[ -d "$BOTTLES_DATA/runners/$RUNNER" ] || die "runner $RUNNER missing: install it in Bottles (Preferences > Runners) or set MEDIA_PIPE_RUNNER"
for f in "$DLL" "$DAEMON"; do
    [ -f "$f" ] || die "$f missing: build both meson dirs first (see meson.build)"
done
meson compile -C "$REPO/build-win32" >/dev/null
meson compile -C "$REPO/build-linux" >/dev/null

find_app_dir() {
    find "$PREFIX/drive_c/users" -maxdepth 4 -type d -path '*/AppData/Local/Amazon Music' 2>/dev/null | head -n1
}

app_dir=
if [ -e "$PREFIX" ]; then
    app_dir=$(find_app_dir)
    [ -n "$app_dir" ] && [ -f "$app_dir/Amazon Music.exe" ] ||
        die "bottle $BOTTLE exists but has no Amazon Music; delete $PREFIX or pick another name"
    say "bottle $BOTTLE already has Amazon Music, updating media-pipe only"
else

# ---- installer ----------------------------------------------------------------

say "asking Amazon for the current installer"
answer=$(curl -fsS --max-time 30 -A "$WINDOWS_UA" "$VERSION_API")
url=$(printf '%s' "$answer" | grep -o '"installer_url":"[^"]*"' | head -n1 | cut -d'"' -f4)
version=$(printf '%s' "$answer" | grep -o '"Native":{"version":"[^"]*"' | cut -d'"' -f6)
case "$url" in
    https://d2j9xt6n9dg5d3.cloudfront.net/*/AmazonMusicInstaller.exe) ;;
    *) die "unexpected installer url: '$url'" ;;
esac
say "Amazon Music $version: $url"

say "creating bottle $BOTTLE"
bottles_cli new --bottle-name "$BOTTLE" --environment application --arch win64 --runner "$RUNNER"
[ -d "$PREFIX/drive_c" ] || die "bottle was not created at $PREFIX"

# Inside the bottle, so the flatpak sandbox can read it.
installer="$PREFIX/drive_c/AmazonMusicInstaller.exe"
say "downloading installer"
curl -fL --max-time 600 -A "$WINDOWS_UA" -o "$installer" "$url"

say "running installer (unattended)"
bottles_cli run -b "$BOTTLE" -e "$installer" -- --unattendedmodeui none

# The installer starts the app when it is done; wait for the files, then stop it.
for _ in $(seq 300); do
    app_dir=$(find_app_dir)
    [ -n "$app_dir" ] && [ -f "$app_dir/Amazon Music.exe" ] && break
    sleep 1
done
[ -n "$app_dir" ] && [ -f "$app_dir/Amazon Music.exe" ] || die "Amazon Music.exe did not appear"
sleep 5
bottles_cli stop -b "$BOTTLE"
rm -f "$installer"
fi

# ---- fixes and media-pipe -----------------------------------------------------

# An empty update.ini keeps the auto updater from replacing the app under Wine.
: > "$app_dir/update.ini"

say "installing SMTC DLL"
# Amazon Music is a 32-bit process.
cp "$DLL" "$PREFIX/drive_c/windows/syswow64/windows.media.mediacontrol.dll"
bottles_cli reg add -b "$BOTTLE" -k 'HKEY_CURRENT_USER\Software\Wine\DllOverrides' \
    -v windows.media.mediacontrol -d native -t REG_SZ

say "installing launcher"
mkdir -p "$BIN_DIR" "$APPS_DIR"
install -m 755 "$DAEMON" "$BIN_DIR/media-pipe"

icon=multimedia-audio-player
if command -v wrestool >/dev/null && command -v icotool >/dev/null; then
    tmp=$(mktemp -d)
    if wrestool -x -t 14 "$app_dir/Amazon Music.exe" -o "$tmp/app.ico" 2>/dev/null &&
        icotool -x -o "$tmp" "$tmp/app.ico" 2>/dev/null; then
        best=$(ls -S "$tmp"/*.png 2>/dev/null | head -n1)
        if [ -n "$best" ]; then
            mkdir -p "$ICON_DIR"
            cp "$best" "$ICON_DIR/media-pipe-amazon-music.png"
            icon=media-pipe-amazon-music
        fi
    fi
    rm -rf "$tmp"
fi

# media-pipe starts the command after "--" with --remote-debugging-port=N appended
# (bottles-cli passes arguments after its own "--" on to the program) and exits
# together with the app.
cat > "$APPS_DIR/media-pipe-amazon-music.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Amazon Music
Comment=Amazon Music in Bottles, with media keys and MPRIS via media-pipe
Exec="$BIN_DIR/media-pipe" -- flatpak run --command=bottles-cli $APP_ID run -b "$BOTTLE" -e "$app_dir/Amazon Music.exe" --
Icon=$icon
Categories=AudioVideo;Audio;Player;
EOF
# TODO: StartupWMClass for grouping the window with this entry; Wine's WM_CLASS is unmeasured.

# KDE's menu reads a cache (ksycoca) that can lag behind a rewritten entry.
command -v kbuildsycoca6 >/dev/null && kbuildsycoca6 >/dev/null 2>&1 || true
command -v update-desktop-database >/dev/null && update-desktop-database "$APPS_DIR" 2>/dev/null || true

say "done: start \"Amazon Music\" from the application menu"
