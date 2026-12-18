#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)
#
# Test media for tests/mcp/e2e.py. Usage: make_media.sh DEST_DIR
set -eu
DEST="${1:?usage: make_media.sh DEST_DIR}"
mkdir -p "$DEST"

# Two 5s video clips (different color patterns via testsrc2 vs testsrc) with a tone.
ffmpeg -y -f lavfi -i "testsrc=duration=5:size=640x360:rate=25" \
       -f lavfi -i "sine=frequency=440:duration=5" \
       -c:v libx264 -pix_fmt yuv420p -c:a aac -shortest "$DEST/clip1.mp4"

ffmpeg -y -f lavfi -i "testsrc2=duration=5:size=640x360:rate=25" \
       -f lavfi -i "sine=frequency=660:duration=5" \
       -c:v libx264 -pix_fmt yuv420p -c:a aac -shortest "$DEST/clip2.mp4"

# 10s sine-wave audio file (narration/music stand-in).
ffmpeg -y -f lavfi -i "sine=frequency=220:duration=10" "$DEST/audio.wav"

echo "wrote $DEST/clip1.mp4 $DEST/clip2.mp4 $DEST/audio.wav"
