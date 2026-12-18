#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)
#
# Runs tests/mcp/e2e.py (or, with SUITE=features, tests/mcp/features.py)
# against a fully headless, INSTALLED Kdenlive.
# Usage: [SUITE=e2e|features] run_headless.sh WORKDIR [PREFIX]   (PREFIX defaults to ~/.local/kdenliveAI)
# PHASES=1,3 (features only) runs just those sections of tests/mcp/features.py.
#
# Install first: ninja -C build install. The uninstalled build tree has none
# of Kdenlive's own data/transitions or data/effects XML, so "dissolve",
# "wipe" and the fade effects do not exist there.
#
# Headless means all four of these, not just xvfb:
#  - a private D-Bus (dbus-run-session), or notifications and portal dialogs
#    reach the real desktop;
#  - no WAYLAND_DISPLAY and QT_QPA_PLATFORM=xcb, or Qt follows Wayland and
#    draws its windows on the real screen, Xvfb or not;
#  - private XDG config/data/cache dirs;
#  - QT_QUICK_CONTROLS_STYLE=Fusion, because Kdenlive defaults to the
#    org.kde.desktop style and aborts at the splash screen without it, and
#    showWelcome=false, because the welcome screen waits for a click.
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
W=${1:?usage: run_headless.sh WORKDIR [PREFIX]}
PREFIX=${2:-$HOME/.local/kdenliveAI}
SUITE=${SUITE:-e2e}
case "$SUITE" in e2e|features) ;; *) echo "SUITE must be e2e or features"; exit 2;; esac
[ -x "$PREFIX/bin/kdenlive" ] || { echo "no installed kdenlive in $PREFIX (ninja -C build install)"; exit 2; }
# Another Kdenlive already serving the port would take every call, and the
# suite would test that instance instead of the one it launches.
if curl -sf -m 2 http://127.0.0.1:8395/health >/dev/null; then
    echo "something already serves 127.0.0.1:8395 — stop it first"; exit 2
fi
rm -rf "$W"; mkdir -p "$W"/{cfg,data,cache,media,out,tmp}
sh "$REPO/tests/mcp/make_media.sh" "$W/media" >/dev/null 2>&1 || { echo "make_media.sh failed"; exit 2; }
printf "[startup]\nshowWelcome=false\n" > "$W/cfg/kdenliverc"
# Speech recognition: the private data/cache dirs would hide the installed
# speech environment and Whisper models, so link them in when they exist
# (read only by the tests; nothing is downloaded).
# The venv is a real folder of links (plus its pyvenv.cfg), never one link
# to the real venv: Kdenlive can delete its venv folder recursively, and
# through a directory link that would empty the real one.
REALVENV="$HOME/.local/share/kdenlive/venv"
if [ -f "$REALVENV/pyvenv.cfg" ]; then
    mkdir -p "$W/data/kdenlive/venv"
    cp "$REALVENV/pyvenv.cfg" "$W/data/kdenlive/venv/"
    for d in bin lib lib64 include; do
        [ -e "$REALVENV/$d" ] && ln -s "$REALVENV/$d" "$W/data/kdenlive/venv/$d"
    done
fi
if [ -d "$HOME/.cache/whisper" ]; then
    ln -s "$HOME/.cache/whisper" "$W/cache/whisper"
fi
printf "[speech]\nwhisperModel=base\n" >> "$W/cfg/kdenliverc"
cat > "$W/inner.sh" <<IN
#!/bin/bash
unset WAYLAND_DISPLAY
export QT_QPA_PLATFORM=xcb XDG_SESSION_TYPE=x11
export XDG_CONFIG_HOME=$W/cfg XDG_DATA_HOME=$W/data XDG_CACHE_HOME=$W/cache
# Kdenlive's startup lock (QDir::temp()/kdenlivelock) marks the next start
# as "crashed on last start" when this instance is killed; a private TMPDIR
# keeps that from reaching the desktop Kdenlive.
export TMPDIR=$W/tmp
export XDG_DATA_DIRS=$PREFIX/share:/usr/local/share:/usr/share
export QT_QUICK_CONTROLS_STYLE=Fusion
export PATH=$PREFIX/bin:\$PATH
$PREFIX/bin/kdenlive > $W/kdenlive.log 2>&1 &
KP=\$!
for i in \$(seq 1 120); do curl -sf http://127.0.0.1:8395/health >/dev/null && break; sleep 1; done
python3 $REPO/tests/mcp/$SUITE.py --media-dir $W/media --out-dir $W/out ${PHASES:+--phases $PHASES}
RC=\$?
# What the virtual screen showed at the end: a stuck modal dialog shows up here.
ffmpeg -nostdin -v error -f x11grab -video_size 1920x1080 -i "\$DISPLAY" -frames:v 1 $W/screen.png
kill \$KP; sleep 2; kill -9 \$KP 2>/dev/null
exit \$RC
IN
chmod +x "$W/inner.sh"
env -u WAYLAND_DISPLAY QT_QPA_PLATFORM=xcb dbus-run-session -- \
    xvfb-run -a -s "-screen 0 1920x1080x24" "$W/inner.sh" 2>/dev/null
RC=$?
echo "kdenlive log: $W/kdenlive.log   final screen: $W/screen.png"
exit $RC
