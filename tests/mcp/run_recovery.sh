#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)
#
# Runs tests/mcp/recovery.py (crash recovery and missing media, several
# Kdenlive instances on one profile) fully headless, against the INSTALLED
# build. Same environment as run_headless.sh, plus autosave every 2 seconds.
# Usage: run_recovery.sh WORKDIR [PREFIX]   (PREFIX defaults to ~/.local/kdenliveAI)
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
W=${1:?usage: run_recovery.sh WORKDIR [PREFIX]}
PREFIX=${2:-$HOME/.local/kdenliveAI}
[ -x "$PREFIX/bin/kdenlive" ] || { echo "no installed kdenlive in $PREFIX (ninja -C build install)"; exit 2; }
for port in 8411 8412 8413 8414 8415; do
    if curl -sf -m 2 "http://127.0.0.1:$port/health" >/dev/null; then
        echo "something already serves 127.0.0.1:$port — stop it first"; exit 2
    fi
done
rm -rf "$W"; mkdir -p "$W"/{cfg,data,cache,media}
sh "$REPO/tests/mcp/make_media.sh" "$W/media" >/dev/null 2>&1 || { echo "make_media.sh failed"; exit 2; }
printf "[startup]\nshowWelcome=false\n\n[misc]\nautosave_time=2\n" > "$W/cfg/kdenliverc"
cat > "$W/inner.sh" <<IN
#!/bin/bash
unset WAYLAND_DISPLAY
export QT_QPA_PLATFORM=xcb XDG_SESSION_TYPE=x11
export XDG_CONFIG_HOME=$W/cfg XDG_DATA_HOME=$W/data XDG_CACHE_HOME=$W/cache
export XDG_DATA_DIRS=$PREFIX/share:/usr/local/share:/usr/share
export QT_QUICK_CONTROLS_STYLE=Fusion
export PATH=$PREFIX/bin:\$PATH
python3 $REPO/tests/mcp/recovery.py --prefix $PREFIX --work $W --media-dir $W/media
RC=\$?
ffmpeg -nostdin -v error -f x11grab -video_size 1920x1080 -i "\$DISPLAY" -frames:v 1 $W/screen.png
exit \$RC
IN
chmod +x "$W/inner.sh"
env -u WAYLAND_DISPLAY QT_QPA_PLATFORM=xcb dbus-run-session -- \
    xvfb-run -a -s "-screen 0 1920x1080x24" "$W/inner.sh" 2>/dev/null
RC=$?
echo "kdenlive logs: $W/kdenlive-*.log   final screen: $W/screen.png"
exit $RC
