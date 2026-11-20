#!/bin/sh
# Build and install winplug for the current user, then bridge every plugin it finds.
# Safe to re-run: that is also how you update.   ./install.sh [--no-services] [--no-vcrun]
set -e
cd "$(dirname "$0")"
services=yes vcrun=yes
for arg in "$@"; do
    case "$arg" in --no-services) services=no ;; --no-vcrun) vcrun=no ;; *) echo "unknown option: $arg"; exit 2 ;; esac
done

missing=""
for tool in wine wineg++ g++ make python3 pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
[ -n "$missing" ] || pkg-config --exists xcb x11 || missing=" xcb/x11-headers"
if [ -n "$missing" ]; then
    echo "Missing:$missing"
    echo "  Arch:    sudo pacman -S --needed wine gcc make pkgconf python libxcb libx11"
    echo "  Debian:  sudo apt install wine wine64-tools libwine-dev g++ make pkg-config python3 libxcb1-dev libx11-dev"
    echo "  Fedora:  sudo dnf install wine wine-devel gcc-c++ make pkgconf python3 libxcb-devel libX11-devel"
    exit 1
fi

[ -f third_party/clap/include/clap/clap.h ] && [ -f third_party/pluginterfaces/base/funknown.h ] || git submodule update --init
make install

if [ "$services" = yes ] && systemctl --user show-environment >/dev/null 2>&1; then
    make services
    auto="New plugins are picked up automatically within half a minute of being installed."
else
    auto="Run 'winplug sync' (or use the web UI) after installing new plugins."
fi

bin="${PREFIX:-$HOME/.local}/bin"
"$bin/winplug" sync || true

# Wine's own C++ runtime is incomplete and some plugins crash on it (Kontakt 8). Swap in Microsoft's,
# downloaded from Microsoft; replaced files are kept in <prefix>/winplug-vcrun-backup.
[ "$vcrun" = no ] || "$bin/winplug" vcrun || echo "(skipped the C++ runtime: see above; 'winplug vcrun' retries)"

# Native Access needs a launcher and a login-link handler; set them up where it is installed.
if ls "$HOME"/.wine*/drive_c/"Program Files/Native Instruments/Native Access/Native Access.exe" >/dev/null 2>&1; then
    make native-access
    echo "Native Access: start it with 'native-access' so it runs under the same Wine as your plugins."
fi

echo
echo "Installed. Bridged plugins are in ~/.vst/winplug: rescan plugins in your DAW."
echo "$auto"
echo "Run 'winplug' for the web UI (choose plugins, pick Wine or a Proton build)."
case ":$PATH:" in *":$bin:"*) ;; *) echo "Note: $bin is not on your PATH; add it, or run $bin/winplug." ;; esac
