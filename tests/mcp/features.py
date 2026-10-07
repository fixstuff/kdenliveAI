#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 kdenliveAI contributors
"""
Tests for the tools added by docs/MCP_ROADMAP.md, one section per phase,
against a REAL running instance. Run it headless:

    SUITE=features tests/mcp/run_headless.sh WORKDIR [PREFIX]

Each check reads the result back from Kdenlive (the model) AND, where the
tool changes the picture, measures the rendered frame, so a tool that writes
the right numbers to the wrong place still fails.

Exit code 0 iff every check passed.
"""
import argparse
import base64
import json
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True  # no __pycache__ in the source tree
sys.path.insert(0, str(Path(__file__).resolve().parent))
from e2e import Client, Report, ToolError, expect_error  # noqa: E402

FFMPEG = "ffmpeg"


def luma(png, crop=None):
    """Mean luma (0-255) of a PNG, or of crop "w:h:x:y" (ffmpeg expressions) of it."""
    vf = (f"crop={crop}," if crop else "") + "signalstats,metadata=print:file=-"
    out = subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-i", str(png), "-vf", vf, "-f", "null", "-"],
                         capture_output=True, text=True, timeout=30, check=True).stdout
    for line in out.splitlines():
        if "lavfi.signalstats.YAVG=" in line:
            return float(line.split("=", 1)[1])
    raise RuntimeError(f"no YAVG for {png}")


class Shots:
    def __init__(self, c, out):
        self.c = c
        self.out = out
        self.n = 0

    def at(self, position, crop=None):
        shot = self.c.call("frame_screenshot", {"position": position})
        self.n += 1
        path = self.out / f"shot_{self.n:03d}_{position}.png"
        path.write_bytes(base64.b64decode(shot["_image_base64"]))
        return luma(path, crop)


def video_track(c):
    for t in c.call("timeline_list")["tracks"]:
        if not t.get("audio"):
            return t["id"]
    raise RuntimeError("no video track")


def clip_pos(c, clip_id):
    for t in c.call("timeline_list")["tracks"]:
        for cl in t.get("clips", []):
            if cl["id"] == clip_id:
                return cl
    raise RuntimeError(f"clip {clip_id} not on the timeline")


def param(c, clip_id, row, name):
    for p in c.call("effect_params", {"clip_id": clip_id, "row": row})["params"]:
        if p["name"] == name:
            return p
    raise RuntimeError(f"no param {name}")


def white_clip(c, track, position, duration):
    bin_id = c.call("bin_add_color", {"color": "#ffffff", "duration": duration})["bin_id"]
    return c.call("clip_insert", {"bin_id": bin_id, "track_id": track, "position": position})["clip_id"]


# ---------------------------------------------------------------------------
# Phase 1: keyframes, and reading/editing an effect after it is added
# ---------------------------------------------------------------------------

def phase1(c, r, shots, out, media_dir):
    P = "P1."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    track = video_track(c)
    a = white_clip(c, track, 0, 100)
    r.check(P + "white clip is bright with no effect", shots.at(10) > 200)

    c.call("effect_add", {"clip_id": a, "effect_id": "brightness"})
    rows = c.call("clip_effects", {"clip_id": a})["effects"]
    r.check(P + "brightness is row 0", rows and rows[0]["effect_id"] == "brightness", json.dumps(rows))

    # -- effect_params describes the parameter in MLT units -------------------
    info = c.call("effect_params", {"clip_id": a, "row": 0})
    lvl = next(p for p in info["params"] if p["name"] == "level")
    r.check(P + "effect_params names the effect", info["effect_id"] == "brightness" and info["enabled"] is True, json.dumps(info)[:200])
    r.check(P + "level: animated number, min 0 max 4 (UI 0-400 / factor 100)",
            lvl["type"] == "number_animated" and lvl["min"] == 0 and lvl["max"] == 4 and lvl["display_factor"] == 100,
            json.dumps(lvl))
    r.check(P + "level: settable, keyframable, value 1, not animated (one keyframe at 0)",
            lvl["settable"] and lvl["keyframable"] and lvl["value"] == 1 and lvl["animated"] is False
            and lvl["keyframes"] == [{"frame": 0, "value": 1, "type": "linear"}], json.dumps(lvl))

    # -- effect_set ------------------------------------------------------------
    res = c.call("effect_set", {"clip_id": a, "row": 0, "params": {"level": 0.5}})
    r.check(P + "effect_set reports what changed", res.get("changed") == ["level"], json.dumps(res))
    r.check(P + "effect_set: value reads back", param(c, a, 0, "level")["value"] == 0.5)
    mid = shots.at(10)
    r.check(P + "effect_set: picture at half intensity", 90 < mid < 170, f"luma {mid:.1f}")
    c.call("undo")
    r.check(P + "effect_set is one undo step", param(c, a, 0, "level")["value"] == 1)
    c.call("redo")
    r.check(P + "redo puts it back", param(c, a, 0, "level")["value"] == 0.5)

    expect_error(r, P + "effect_set refuses an unknown parameter",
                 lambda: c.call("effect_set", {"clip_id": a, "row": 0, "params": {"nope": 1}}), "no parameter")
    expect_error(r, P + "effect_set refuses a value out of range, naming it",
                 lambda: c.call("effect_set", {"clip_id": a, "row": 0, "params": {"level": 5}}), "from 0 to 4")
    expect_error(r, P + "effect_set refuses a string for a number",
                 lambda: c.call("effect_set", {"clip_id": a, "row": 0, "params": {"level": "x"}}), "number")
    expect_error(r, P + "effect_set refuses a missing row",
                 lambda: c.call("effect_set", {"clip_id": a, "row": 7, "params": {"level": 1}}), "no effect row")
    r.check(P + "refusals changed nothing", param(c, a, 0, "level")["value"] == 0.5)

    # -- effect_keyframes ------------------------------------------------------
    res = c.call("effect_keyframes", {"clip_id": a, "row": 0, "param": "level",
                                      "keyframes": [{"frame": 0, "value": 0}, {"frame": 50, "value": 1}]})
    kf = res.get("keyframes", [])
    r.check(P + "now animated", param(c, a, 0, "level")["animated"] is True)
    r.check(P + "keyframes read back as given",
            [(k["frame"], k["value"], k["type"]) for k in kf] == [(0, 0, "linear"), (50, 1, "linear")], json.dumps(kf))
    r.check(P + "effect_params shows the keyframes", param(c, a, 0, "level")["keyframes"] == kf)
    l0, l25, l75 = shots.at(0), shots.at(25), shots.at(75)
    r.check(P + "rendered: dark at frame 0, half at 25, full after 50",
            l0 < 40 and 80 < l25 < 170 and l75 > 200, f"{l0:.0f} / {l25:.0f} / {l75:.0f}")
    c.call("undo")
    lvl = param(c, a, 0, "level")
    r.check(P + "effect_keyframes is one undo step", not lvl["animated"] and lvl["value"] == 0.5, json.dumps(lvl))
    c.call("redo")
    r.check(P + "redo restores the keyframes", param(c, a, 0, "level")["keyframes"] == kf)

    res = c.call("effect_keyframes", {"clip_id": a, "row": 0, "param": "level",
                                      "keyframes": [{"seconds": 1.0, "value": 1, "type": "cubic_in"},
                                                    {"frame": 0, "value": 0, "type": "discrete"}]})
    got = [(k["frame"], k["type"]) for k in res["keyframes"]]
    r.check(P + "seconds convert, order is sorted, types read back", got == [(0, "discrete"), (25, "cubic_in")], json.dumps(got))
    l10 = shots.at(10)
    r.check(P + "discrete holds the value until the next key", l10 < 40, f"luma {l10:.0f}")

    before = param(c, a, 0, "level")["keyframes"]
    bad = [
        ("a keyframe past the clip's end", [{"frame": 100, "value": 1}], "outside"),
        ("two keyframes on one frame", [{"frame": 3, "value": 1}, {"frame": 3, "value": 0}], "two keyframes"),
        ("an unknown type", [{"frame": 0, "value": 1, "type": "wobble"}], "unknown keyframe type"),
        ("a value out of range", [{"frame": 0, "value": 9}], "from 0 to 4"),
        ("a keyframe without value", [{"frame": 0}], "no value"),
        ("an empty list", [], "keyframes is required"),
    ]
    for label, keys, needle in bad:
        expect_error(r, P + "effect_keyframes refuses " + label,
                     lambda keys=keys: c.call("effect_keyframes", {"clip_id": a, "row": 0, "param": "level", "keyframes": keys}),
                     needle)
    r.check(P + "keyframe refusals changed nothing", param(c, a, 0, "level")["keyframes"] == before)

    # -- the clip's in point: keyframe 0 is the clip's first frame ------------
    # Real media: trimming a colour clip from the left leaves its in point at 0,
    # which would not test the offset at all.
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    b = c.call("clip_insert", {"bin_id": clip1, "track_id": track, "position": 200})["clip_id"]
    c.call("clip_resize", {"clip_id": b, "size": 85, "from_right": False})
    pos_b = clip_pos(c, b)
    r.check(P + "clip B trimmed from the left (in point 40)", pos_b["in"] == 40 and pos_b["duration"] == 85, json.dumps(pos_b))
    c.call("effect_add", {"clip_id": b, "effect_id": "brightness"})
    res = c.call("effect_keyframes", {"clip_id": b, "row": 0, "param": "level",
                                      "keyframes": [{"frame": 0, "value": 0, "type": "discrete"}, {"frame": 30, "value": 1}]})
    r.check(P + "trimmed clip: keyframes read back relative to the clip",
            [k["frame"] for k in res["keyframes"]] == [0, 30], json.dumps(res["keyframes"]))
    first, late = shots.at(pos_b["position"] + 5), shots.at(pos_b["position"] + 45)
    r.check(P + "trimmed clip: dark at its start, lit after its frame 30",
            first < 25 and late > 60, f"{first:.0f} / {late:.0f}")
    expect_error(r, P + "trimmed clip: frame 85 is past its end",
                 lambda: c.call("effect_keyframes", {"clip_id": b, "row": 0, "param": "level",
                                                     "keyframes": [{"frame": 85, "value": 1}]}), "outside")

    # -- rect keyframes: the Transform effect (pan / zoom) --------------------
    c.call("effect_add", {"clip_id": a, "effect_id": "qtblend"})
    rect = param(c, a, 1, "rect")
    r.check(P + "Transform rect is a keyframable rect", rect["type"] == "rect" and rect["keyframable"], json.dumps(rect))
    comp = param(c, a, 1, "compositing")
    r.check(P + "list parameter reports its choices", comp["type"] == "list" and any(ch["value"] == "11" for ch in comp["choices"]),
            json.dumps(comp)[:200])
    expect_error(r, P + "a list parameter refuses a value not in its list",
                 lambda: c.call("effect_set", {"clip_id": a, "row": 1, "params": {"compositing": "99"}}), "one of")
    expect_error(r, P + "a list parameter cannot be keyframed",
                 lambda: c.call("effect_keyframes", {"clip_id": a, "row": 1, "param": "compositing",
                                                     "keyframes": [{"frame": 0, "value": "0"}]}), "cannot be keyframed")
    res = c.call("effect_keyframes", {"clip_id": a, "row": 1, "param": "rect",
                                      "keyframes": [{"frame": 0, "value": "0 0 640 360 1"},
                                                    {"frame": 50, "value": "320 180 320 180 1"}]})
    vals = [k["value"] for k in res["keyframes"]]
    r.check(P + "rect keyframes read back", len(vals) == 2 and vals[1].startswith("320 180 320 180"), json.dumps(vals))
    tl = shots.at(75, "iw/4:ih/4:0:0")
    br = shots.at(75, "iw/4:ih/4:iw*5/8:ih*5/8")
    r.check(P + "rendered: the clip moved to the bottom-right quarter", tl < 40 and br > 200, f"top-left {tl:.0f}, bottom-right {br:.0f}")

    # -- effect_enable ---------------------------------------------------------
    res = c.call("effect_enable", {"clip_id": a, "row": 0, "enabled": False})
    r.check(P + "effect_enable false", res["enabled"] is False and res["changed"] is True, json.dumps(res))
    r.check(P + "effect_params shows it disabled", c.call("effect_params", {"clip_id": a, "row": 0})["enabled"] is False)
    l0 = shots.at(0)
    r.check(P + "rendered: brightness bypassed (white at frame 0)", l0 > 200, f"luma {l0:.0f}")
    res = c.call("effect_enable", {"clip_id": a, "row": 0, "enabled": False})
    r.check(P + "effect_enable to the same state changes nothing", res["changed"] is False)
    c.call("undo")
    r.check(P + "effect_enable is one undo step", c.call("effect_params", {"clip_id": a, "row": 0})["enabled"] is True)
    expect_error(r, P + "effect_enable needs a boolean",
                 lambda: c.call("effect_enable", {"clip_id": a, "row": 0, "enabled": "no"}), "enabled")

    # -- a fixed value drops the animation ------------------------------------
    c.call("effect_set", {"clip_id": a, "row": 0, "params": {"level": 0.25}})
    lvl = param(c, a, 0, "level")
    r.check(P + "effect_set on an animated parameter replaces its keyframes", not lvl["animated"] and lvl["value"] == 0.25,
            json.dumps(lvl))

    # -- keyframes survive save and reopen ------------------------------------
    c.call("effect_keyframes", {"clip_id": b, "row": 0, "param": "level",
                                "keyframes": [{"frame": 0, "value": 0.2, "type": "smooth"}, {"frame": 40, "value": 0.8}]})
    path = str(out / "p1.kdenlive")
    c.call("project_save", {"path": path})
    c.call("project_open", {"path": path, "discard_changes": True})
    clips = [cl for t in c.call("timeline_list")["tracks"] if not t.get("audio") for cl in t.get("clips", [])]
    reopened = next((cl for cl in clips if cl["position"] == pos_b["position"]), None)
    if reopened is None:
        r.bad(P + "keyframes survive save and reopen", "clip B not found after reopen")
    else:
        kf = param(c, reopened["id"], 0, "level")["keyframes"]
        r.check(P + "keyframes survive save and reopen",
                [(k["frame"], round(k["value"], 3), k["type"]) for k in kf] == [(0, 0.2, "smooth"), (40, 0.8, "linear")],
                json.dumps(kf))


PHASES = {"1": phase1}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8395/mcp")
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--media-dir", required=True)
    ap.add_argument("--phases", default=",".join(PHASES), help="comma-separated phase numbers")
    args = ap.parse_args()
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    c = Client(args.url)
    c.initialize()
    r = Report()
    shots = Shots(c, out)
    for key in args.phases.split(","):
        try:
            PHASES[key](c, r, shots, out, Path(args.media_dir))
        except (ToolError, RuntimeError, KeyError, StopIteration, TypeError) as e:
            r.bad(f"P{key}. section aborted", f"{type(e).__name__}: {e}")
    return 0 if r.summary() else 1


if __name__ == "__main__":
    sys.exit(main())
