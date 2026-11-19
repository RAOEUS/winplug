#!/bin/sh
# Build and install winplug for the current user, then bridge every plugin it finds.
# Safe to re-run: that is also how you update.   ./install.sh [--no-services]
set -e
cd "$(dirname "$0")"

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

if [ "$1" != "--no-services" ] && systemctl --user show-environment >/dev/null 2>&1; then
    make services
    auto="New plugins are picked up automatically within half a minute of being installed."
else
    auto="Run 'winplug sync' (or use the web UI) after installing new plugins."
fi

bin="${PREFIX:-$HOME/.local}/bin"
"$bin/winplug" sync || true

echo
echo "Installed. Bridged plugins are in ~/.vst/winplug: rescan plugins in your DAW."
echo "$auto"
echo "Run 'winplug' for the web UI (choose plugins, pick Wine or a Proton build)."
case ":$PATH:" in *":$bin:"*) ;; *) echo "Note: $bin is not on your PATH; add it, or run $bin/winplug." ;; esac
