#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

OS="$(uname -s)"
echo "Building BloodMove for $OS ($(uname -m))..."

if [ "$OS" = "Linux" ]; then
    if ! pkg-config --exists x11 2>/dev/null && [ ! -f /usr/include/X11/Xlib.h ]; then
        echo "Warning: X11 development headers not found. Install libx11-dev (Debian/Ubuntu) or libX11-devel (Fedora)."
    fi
fi

blood check
blood test
blood build bloodmove.main --opt 3 -o ./bloodmove
chmod +x ./bloodmove
echo "Built ./bloodmove successfully!"
