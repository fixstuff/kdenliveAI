#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)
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
import time
from pathlib import Path

sys.dont_write_bytecode = True  # no __pycache__ in the source tree
sys.path.insert(0, str(Path(__file__).resolve().parent))
from e2e import Client, Report, ToolError, band_level, expect_error  # noqa: E402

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


# ---------------------------------------------------------------------------
# Phase 2: changing what is already placed
# ---------------------------------------------------------------------------

def color_clip(c, track, position, duration, color):
    bin_id = c.call("bin_add_color", {"color": color, "duration": duration})["bin_id"]
    return c.call("clip_insert", {"bin_id": bin_id, "track_id": track, "position": position})["clip_id"]


def compositions(c):
    return {cp["id"]: cp for cp in c.call("timeline_list")["compositions"]}


def phase2(c, r, shots, out, media_dir):
    P = "P2."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    lower = c.call("track_add", {"kind": "video", "name": "Lower"})["track_id"]
    upper = c.call("track_add", {"kind": "video", "name": "Upper"})["track_id"]
    audio = next(t["id"] for t in c.call("timeline_list")["tracks"] if t.get("audio"))
    white = color_clip(c, lower, 0, 100, "#ffffff")
    color_clip(c, upper, 0, 100, "#000000")

    # -- composition parameters and keyframes ---------------------------------
    comp = c.call("composition_add", {"type": "qtblend", "b_track": upper, "a_track": lower, "position": 0, "duration": 100})["composition_id"]
    info = c.call("composition_params", {"composition_id": comp})
    names = {p["name"]: p for p in info["params"]}
    r.check(P + "composition_params: Transform composition, its rect keyframable",
            info["composition"] == "qtblend" and names.get("rect", {}).get("keyframable") and info["duration"] == 100, json.dumps(info)[:300])
    r.check(P + "black upper track covers the white one", shots.at(10) < 40)
    res = c.call("composition_keyframes", {"composition_id": comp, "param": "rect",
                                           "keyframes": [{"frame": 0, "value": "0 0 640 360 1"},
                                                         {"frame": 50, "value": "320 180 320 180 1"}]})
    r.check(P + "composition keyframes read back", [k["frame"] for k in res["keyframes"]] == [0, 50], json.dumps(res["keyframes"]))
    tl, br = shots.at(75, "iw/4:ih/4:0:0"), shots.at(75, "iw/4:ih/4:iw*5/8:ih*5/8")
    r.check(P + "rendered: upper shrank to the bottom-right quarter", tl > 200 and br < 40, f"top-left {tl:.0f}, bottom-right {br:.0f}")
    c.call("undo")
    r.check(P + "composition_keyframes is one undo step", shots.at(75, "iw/4:ih/4:0:0") < 40)
    c.call("redo")
    expect_error(r, P + "composition_set checks list values",
                 lambda: c.call("composition_set", {"composition_id": comp, "params": {"compositing": "99"}}), "one of")
    c.call("composition_set", {"composition_id": comp, "params": {"compositing": "13"}})
    now = next(p for p in c.call("composition_params", {"composition_id": comp})["params"] if p["name"] == "compositing")
    r.check(P + "composition_set changes a value", now["value"] in ("13", 13), json.dumps(now)[:200])
    expect_error(r, P + "a clip id is not a composition_id",
                 lambda: c.call("composition_params", {"composition_id": white}), "unknown composition_id")

    # -- move, resize, delete --------------------------------------------------
    res = c.call("composition_move", {"composition_id": comp, "position": 10})
    r.check(P + "composition_move", res["position"] == 10 and compositions(c)[comp]["position"] == 10, json.dumps(res))
    c.call("undo")
    r.check(P + "composition_move is one undo step", compositions(c)[comp]["position"] == 0)
    expect_error(r, P + "composition_move refuses an audio track",
                 lambda: c.call("composition_move", {"composition_id": comp, "position": 0, "track_id": audio}), "video track")
    res = c.call("composition_resize", {"composition_id": comp, "size": 50})
    r.check(P + "composition_resize", res["duration"] == 50 and compositions(c)[comp]["duration"] == 50, json.dumps(res))
    c.call("undo")
    r.check(P + "composition_resize is one undo step", compositions(c)[comp]["duration"] == 100)
    expect_error(r, P + "composition_delete refuses a clip",
                 lambda: c.call("composition_delete", {"composition_ids": [white]}), "not a composition")
    r.check(P + "that refusal deleted nothing", comp in compositions(c) and clip_pos(c, white))
    c.call("composition_delete", {"composition_ids": [comp]})
    r.check(P + "composition_delete", comp not in compositions(c))
    c.call("undo")
    r.check(P + "composition_delete undoes", len(compositions(c)) == 1)

    # -- effect_move -----------------------------------------------------------
    c.call("effect_add", {"clip_id": white, "effect_id": "brightness"})
    c.call("effect_add", {"clip_id": white, "effect_id": "qtblend"})
    res = c.call("effect_move", {"clip_id": white, "row": 0, "to_row": 1})
    order = [e["effect_id"] for e in c.call("clip_effects", {"clip_id": white})["effects"]]
    r.check(P + "effect_move reorders the stack", res["order"] == ["qtblend", "brightness"] and order == res["order"], json.dumps(order))
    c.call("undo")
    order = [e["effect_id"] for e in c.call("clip_effects", {"clip_id": white})["effects"]]
    r.check(P + "effect_move is one undo step", order == ["brightness", "qtblend"], json.dumps(order))
    c.call("effect_move", {"clip_id": white, "row": 1, "to_row": 0})
    up = [e["effect_id"] for e in c.call("clip_effects", {"clip_id": white})["effects"]]
    c.call("undo")
    back = [e["effect_id"] for e in c.call("clip_effects", {"clip_id": white})["effects"]]
    r.check(P + "an upward effect_move undoes too (a Kdenlive undo bug, fixed)", up == ["qtblend", "brightness"] and back == ["brightness", "qtblend"],
            json.dumps([up, back]))
    expect_error(r, P + "effect_move refuses a row past the end",
                 lambda: c.call("effect_move", {"clip_id": white, "row": 0, "to_row": 2}), "to_row")

    # -- guides ----------------------------------------------------------------
    c.call("guide_add", {"position": 10, "comment": "a"})
    c.call("guide_add", {"position": 20, "comment": "b"})
    listed = c.call("guide_list")
    r.check(P + "guide_list", [(g["position"], g["comment"]) for g in listed["guides"]] == [(10, "a"), (20, "b")]
            and listed["categories"], json.dumps(listed)[:300])
    cat = listed["categories"][-1]["id"]
    res = c.call("guide_edit", {"position": 10, "new_position": 30, "comment": "c", "category": cat})
    r.check(P + "guide_edit moves, renames, recategorises", (res["position"], res["comment"], res["category"]) == (30, "c", cat), json.dumps(res))
    r.check(P + "guide_list after the edit", [g["position"] for g in c.call("guide_list")["guides"]] == [20, 30])
    c.call("undo")
    r.check(P + "guide_edit is one undo step", [(g["position"], g["comment"]) for g in c.call("guide_list")["guides"]] == [(10, "a"), (20, "b")])
    expect_error(r, P + "guide_edit refuses an occupied position",
                 lambda: c.call("guide_edit", {"position": 10, "new_position": 20}), "already exists")
    expect_error(r, P + "guide_edit refuses a missing guide", lambda: c.call("guide_edit", {"position": 11, "comment": "x"}), "no guide")
    expect_error(r, P + "guide_edit refuses an empty comment", lambda: c.call("guide_edit", {"position": 10, "comment": ""}), "empty")
    expect_error(r, P + "guide_edit refuses an unknown category",
                 lambda: c.call("guide_edit", {"position": 10, "category": 999}), "category must be one of")
    expect_error(r, P + "guide_delete is all or nothing",
                 lambda: c.call("guide_delete", {"positions": [10, 99]}), "nothing was deleted")
    r.check(P + "that refusal deleted nothing", len(c.call("guide_list")["guides"]) == 2)
    c.call("guide_delete", {"positions": [10, 20]})
    r.check(P + "guide_delete", c.call("guide_list")["guides"] == [])
    c.call("undo")
    r.check(P + "guide_delete is one undo step", len(c.call("guide_list")["guides"]) == 2)

    # -- subtitles -------------------------------------------------------------
    def subs():
        return [(s["layer"], s["start"], s["end"], s["text"]) for s in c.call("subtitle_list")["subtitles"]]

    c.call("subtitle_add", {"start": 0, "end": 25, "text": "one"})
    c.call("subtitle_add", {"start": 50, "end": 75, "text": "two"})
    c.call("subtitle_edit", {"start": 0, "text": "uno"})
    r.check(P + "subtitle_edit changes the text", subs()[0] == (0, 0, 25, "uno"), json.dumps(subs()))
    c.call("undo")
    r.check(P + "subtitle_edit text undoes", subs()[0] == (0, 0, 25, "one"))
    res = c.call("subtitle_edit", {"start": 0, "new_start": 100})
    r.check(P + "subtitle_edit moves, keeping the length", (0, 100, 125, "one") in subs(), json.dumps(subs()))
    expect_error(r, P + "subtitle_edit refuses an overlap",
                 lambda: c.call("subtitle_edit", {"start": 100, "new_start": 60}), "already covers")
    expect_error(r, P + "subtitle_edit refuses an end before the start",
                 lambda: c.call("subtitle_edit", {"start": 100, "new_end": 90}), "before it starts")
    expect_error(r, P + "subtitle_edit refuses a missing subtitle",
                 lambda: c.call("subtitle_edit", {"start": 101, "text": "x"}), "no subtitle starts")
    r.check(P + "refusals changed nothing", (0, 100, 125, "one") in subs() and (0, 50, 75, "two") in subs(), json.dumps(subs()))
    c.call("subtitle_edit", {"start": 100, "text": "three", "new_start": 200, "new_end": 260})
    r.check(P + "subtitle_edit: text, start and end together", (0, 200, 260, "three") in subs(), json.dumps(subs()))
    c.call("undo")
    r.check(P + "that edit is one undo step", (0, 100, 125, "one") in subs(), json.dumps(subs()))
    expect_error(r, P + "subtitle_delete is all or nothing",
                 lambda: c.call("subtitle_delete", {"subtitles": [{"start": 50}, {"start": 51}]}), "nothing was deleted")
    c.call("subtitle_delete", {"subtitles": [{"start": 50}]})
    r.check(P + "subtitle_delete", (0, 50, 75, "two") not in subs() and len(subs()) == 1, json.dumps(subs()))
    c.call("undo")
    r.check(P + "subtitle_delete undoes, text intact", (0, 50, 75, "two") in subs(), json.dumps(subs()))

# ---------------------------------------------------------------------------
# Phase 3: clip speed and reverse
# ---------------------------------------------------------------------------

def make_ramp(path):
    """5 s, 25 fps: luma rises 20 + 40/s (frame 0 dark, frame 124 bright), with a tone so it has audio."""
    if path.exists():
        return
    subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-y",
                    "-f", "lavfi", "-i", "color=c=black:s=320x180:r=25:d=5",
                    "-f", "lavfi", "-i", "sine=frequency=330:duration=5",
                    "-vf", "format=yuv420p,geq=lum='20+40*T':cb=128:cr=128",
                    "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", str(path)],
                   check=True, timeout=60)


def phase3(c, r, shots, out, media_dir):
    P = "P3."
    ramp = out / "ramp.mp4"
    make_ramp(ramp)
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    track = video_track(c)
    c.call("bin_add", {"paths": [str(ramp)]})
    bin_id = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("ramp.mp4"))
    ins = c.call("clip_insert", {"bin_id": bin_id, "track_id": track, "position": 0})
    clip = ins["clip_id"]
    audio = ins.get("audio_clip_id")
    pos = clip_pos(c, clip)
    r.check(P + "timeline_list reports speed 100", pos.get("speed") == 100 and pos["duration"] == 125, json.dumps(pos))
    d0, d100 = shots.at(0), shots.at(100)
    r.check(P + "the ramp: dark at 0, bright at 100", d0 < 45 and d100 > 160, f"{d0:.0f} / {d100:.0f}")

    res = c.call("clip_speed", {"clip_id": clip, "speed": 200})
    r.check(P + "200%: half the length", res["speed"] == 200 and res["duration"] in (62, 63), json.dumps(res))
    if audio is not None:
        r.check(P + "200%: the audio half follows", clip_pos(c, audio)["duration"] == res["duration"], json.dumps(clip_pos(c, audio)))
    l30 = shots.at(30)
    r.check(P + "200%: frame 30 shows source frame 60", 95 < l30 < 140, f"luma {l30:.0f}")
    c.call("undo")
    pos = clip_pos(c, clip)
    r.check(P + "clip_speed is one undo step", pos["speed"] == 100 and pos["duration"] == 125, json.dumps(pos))

    res = c.call("clip_speed", {"clip_id": clip, "speed": -100})
    r.check(P + "-100%: reversed, same length", res["speed"] == -100 and res["duration"] == 125, json.dumps(res))
    f0, f120 = shots.at(0), shots.at(120)
    r.check(P + "-100%: bright first, dark last", f0 > 160 and f120 < 50, f"{f0:.0f} / {f120:.0f}")

    other = white_clip(c, track, 130, 50)
    before = clip_pos(c, clip)
    expect_error(r, P + "50% refused when the longer clip would not fit",
                 lambda: c.call("clip_speed", {"clip_id": clip, "speed": 50}), "has room for 130")
    r.check(P + "that refusal changed nothing", clip_pos(c, clip) == before)
    expect_error(r, P + "a colour clip has no speed", lambda: c.call("clip_speed", {"clip_id": other, "speed": 200}), "no fixed length")
    expect_error(r, P + "speed 0 is refused", lambda: c.call("clip_speed", {"clip_id": clip, "speed": 0}), "non-zero")
    expect_error(r, P + "speed is required", lambda: c.call("clip_speed", {"clip_id": clip}), "speed is required")
    expect_error(r, P + "too fast for one frame", lambda: c.call("clip_speed", {"clip_id": clip, "speed": 1000000}), "one frame")

    path = str(out / "p3.kdenlive")
    c.call("project_save", {"path": path})
    c.call("project_open", {"path": path, "discard_changes": True})
    clips = [cl for t in c.call("timeline_list")["tracks"] if not t.get("audio") for cl in t.get("clips", [])]
    rev = next((cl for cl in clips if cl["position"] == 0), {})
    r.check(P + "reversed speed survives save and reopen", rev.get("speed") == -100 and rev.get("duration") == 125, json.dumps(rev))

# ---------------------------------------------------------------------------
# Phase 4: tracks
# ---------------------------------------------------------------------------

def track(c, track_id):
    return next((t for t in c.call("timeline_list")["tracks"] if t["id"] == track_id), None)


def render_level(c, out, name, freq):
    """Render the project and return the level (dB) of freq over its first second."""
    path = out / name
    job = c.call("render_start", {"output_path": str(path), "preset": "MP4-H264/AAC"})["job"]
    deadline = time.time() + 180
    status = {}
    while time.time() < deadline:
        status = c.call("render_status", {"job": job})
        if status.get("done"):
            break
        time.sleep(1)
    if not (status.get("done") and status.get("success")):
        raise RuntimeError(f"render failed: {status}")
    return band_level(FFMPEG, str(path), 0.2, freq, 0.6)


def phase4(c, r, shots, out, media_dir):
    P = "P4."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    tracks = c.call("timeline_list")["tracks"]
    v = next(t for t in tracks if not t["audio"])
    a = next(t for t in tracks if t["audio"])
    r.check(P + "timeline_list reports hidden (video) and muted (audio)",
            v.get("hidden") is False and a.get("muted") is False and "muted" not in v and "hidden" not in a, json.dumps([v, a])[:300])

    # Picture and tone: clip1.mp4 lands on V with its sound on A.
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    ins = c.call("clip_insert", {"bin_id": clip1, "track_id": v["id"], "position": 0})
    # A new project has two audio tracks; mute the one the sound landed on.
    a = track(c, ins["audio_track_id"])
    lit = shots.at(10)
    r.check(P + "the clip shows", lit > 60, f"luma {lit:.0f}")

    res = c.call("track_set", {"track_id": v["id"], "hidden": True})
    r.check(P + "track_set hidden", res.get("hidden") is True and track(c, v["id"])["hidden"] is True, json.dumps(res))
    dark = shots.at(10)
    r.check(P + "rendered: a hidden track shows nothing", dark < 25, f"luma {dark:.0f}")
    c.call("undo")
    r.check(P + "hiding is one undo step", track(c, v["id"])["hidden"] is False and shots.at(10) > 60)

    loud = render_level(c, out, "p4_loud.mp4", 440)
    c.call("track_set", {"track_id": a["id"], "muted": True})
    r.check(P + "track_set muted", track(c, a["id"])["muted"] is True)
    quiet = render_level(c, out, "p4_muted.mp4", 440)
    r.check(P + "rendered: the muted track is silent", loud > -40 and quiet < loud - 40, f"{loud:.1f} dB -> {quiet:.1f} dB")
    c.call("track_set", {"track_id": a["id"], "muted": False})
    r.check(P + "unmute", track(c, a["id"])["muted"] is False)

    res = c.call("track_set", {"track_id": v["id"], "name": "Pictures", "locked": True})
    t = track(c, v["id"])
    r.check(P + "name and lock together", t["label"] == "Pictures" and t["locked"] is True, json.dumps(t))
    c.call("undo")
    t = track(c, v["id"])
    r.check(P + "name and lock are one undo step", t["label"] != "Pictures" and t["locked"] is False, json.dumps(t))

    expect_error(r, P + "muted on a video track is refused", lambda: c.call("track_set", {"track_id": v["id"], "muted": True}), "use hidden")
    expect_error(r, P + "hidden on an audio track is refused", lambda: c.call("track_set", {"track_id": a["id"], "hidden": True}), "use muted")
    expect_error(r, P + "track_set with nothing to change", lambda: c.call("track_set", {"track_id": v["id"]}), "give name")
    expect_error(r, P + "track_set needs booleans", lambda: c.call("track_set", {"track_id": v["id"], "locked": "yes"}), "true or false")
    expect_error(r, P + "unknown track", lambda: c.call("track_set", {"track_id": 9999, "locked": True}), "unknown track_id")

    extra = c.call("track_add", {"kind": "video", "name": "Extra"})["track_id"]
    white_clip(c, extra, 0, 50)
    before = len(c.call("timeline_list")["tracks"])
    c.call("track_set", {"track_id": extra, "locked": True})
    expect_error(r, P + "a locked track is not deleted", lambda: c.call("track_delete", {"track_id": extra}), "locked")
    c.call("track_set", {"track_id": extra, "locked": False})
    res = c.call("track_delete", {"track_id": extra})
    r.check(P + "track_delete removes the track and its clip",
            track(c, extra) is None and len(c.call("timeline_list")["tracks"]) == before - 1 and res["clips_removed"] == 1, json.dumps(res))
    c.call("undo")
    t = track(c, extra)
    r.check(P + "track_delete undoes, clip and all", t is not None and len(t["clips"]) == 1, json.dumps(t)[:200])

# ---------------------------------------------------------------------------
# Phase 5: groups and clip markers
# ---------------------------------------------------------------------------

def phase5(c, r, shots, out, media_dir):
    P = "P5."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    a = white_clip(c, v, 0, 50)
    b = white_clip(c, v, 100, 50)

    # -- groups ----------------------------------------------------------------
    res = c.call("clip_group", {"clip_ids": [a, b]})
    r.check(P + "clip_group", sorted(res["members"]) == sorted([a, b]), json.dumps(res))
    r.check(P + "timeline_list shows the group", clip_pos(c, a).get("grouped_with") == [b] and clip_pos(c, b).get("grouped_with") == [a],
            json.dumps([clip_pos(c, a), clip_pos(c, b)]))
    c.call("clip_move", {"clip_id": a, "track_id": v, "position": 10})
    r.check(P + "a grouped clip moves its group", clip_pos(c, a)["position"] == 10 and clip_pos(c, b)["position"] == 110)
    c.call("undo")
    r.check(P + "the group move undoes", clip_pos(c, a)["position"] == 0 and clip_pos(c, b)["position"] == 100)
    res = c.call("clip_ungroup", {"clip_id": a})
    r.check(P + "clip_ungroup", "grouped_with" not in clip_pos(c, a), json.dumps(res))
    c.call("clip_move", {"clip_id": a, "track_id": v, "position": 10})
    r.check(P + "ungrouped clips move alone", clip_pos(c, a)["position"] == 10 and clip_pos(c, b)["position"] == 100)
    c.call("undo")
    c.call("undo")
    r.check(P + "clip_ungroup is one undo step", clip_pos(c, a).get("grouped_with") == [b])
    expect_error(r, P + "one clip is not a group", lambda: c.call("clip_group", {"clip_ids": [a]}), "at least two")
    expect_error(r, P + "an unknown id groups nothing", lambda: c.call("clip_group", {"clip_ids": [a, 9999]}), "nothing was grouped")
    c.call("clip_ungroup", {"clip_id": b})
    expect_error(r, P + "ungrouping a lone clip", lambda: c.call("clip_ungroup", {"clip_id": a}), "not in a group")

    # -- clip markers ----------------------------------------------------------
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    cats = c.call("guide_list")["categories"]
    res = c.call("clip_marker_add", {"bin_id": clip1, "position": 10, "comment": "m1"})
    r.check(P + "clip_marker_add", (res["position"], res["comment"]) == (10, "m1"), json.dumps(res))
    c.call("clip_marker_add", {"bin_id": clip1, "position_seconds": 1.2, "comment": "m2", "category": cats[1]["id"]})
    listed = c.call("clip_marker_list", {"bin_id": clip1})
    r.check(P + "clip_marker_list", [(m["position"], m["comment"], m["category"]) for m in listed["markers"]]
            == [(10, "m1", 0), (30, "m2", cats[1]["id"])] and listed["categories"], json.dumps(listed)[:300])
    expect_error(r, P + "a second marker on one frame", lambda: c.call("clip_marker_add", {"bin_id": clip1, "position": 10}), "already exists")
    expect_error(r, P + "a marker past the clip's end", lambda: c.call("clip_marker_add", {"bin_id": clip1, "position": 125}), "past the end")
    expect_error(r, P + "unknown bin_id", lambda: c.call("clip_marker_list", {"bin_id": "nope"}), "unknown bin_id")
    c.call("undo")
    r.check(P + "clip_marker_add is one undo step", len(c.call("clip_marker_list", {"bin_id": clip1})["markers"]) == 1)
    c.call("redo")
    res = c.call("clip_marker_edit", {"bin_id": clip1, "position": 10, "new_position": 20, "comment": "moved"})
    r.check(P + "clip_marker_edit", (res["position"], res["comment"]) == (20, "moved"), json.dumps(res))
    expect_error(r, P + "clip_marker_edit onto another marker",
                 lambda: c.call("clip_marker_edit", {"bin_id": clip1, "position": 20, "new_position": 30}), "already exists")
    expect_error(r, P + "clip_marker_delete is all or nothing",
                 lambda: c.call("clip_marker_delete", {"bin_id": clip1, "positions": [20, 21]}), "nothing was deleted")
    c.call("clip_marker_delete", {"bin_id": clip1, "positions": [20, 30]})
    r.check(P + "clip_marker_delete", c.call("clip_marker_list", {"bin_id": clip1})["markers"] == [])
    c.call("undo")
    r.check(P + "clip_marker_delete undoes", len(c.call("clip_marker_list", {"bin_id": clip1})["markers"]) == 2)

    # guide_add takes a category too, and both survive save and reopen.
    c.call("guide_add", {"position": 40, "comment": "g", "category": cats[2]["id"]})
    c.call("clip_group", {"clip_ids": [a, b]})
    path = str(out / "p5.kdenlive")
    c.call("project_save", {"path": path})
    c.call("project_open", {"path": path, "discard_changes": True})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    marks = [(m["position"], m["comment"]) for m in c.call("clip_marker_list", {"bin_id": clip1})["markers"]]
    guides = [(g["position"], g["category"]) for g in c.call("guide_list")["guides"]]
    r.check(P + "markers and a guide's category survive save and reopen",
            marks == [(20, "moved"), (30, "m2")] and guides == [(40, cats[2]["id"])], json.dumps([marks, guides]))
    clips = {cl["position"]: cl for t in c.call("timeline_list")["tracks"] if not t["audio"] for cl in t.get("clips", [])}
    r.check(P + "a group survives save and reopen",
            0 in clips and 100 in clips and clips[0].get("grouped_with") == [clips[100]["id"]], json.dumps(clips)[:300])

# ---------------------------------------------------------------------------
# Phase 6: titles
# ---------------------------------------------------------------------------

LEFT = "iw/3:ih:0:0"
MID = "iw/3:ih:iw/3:0"
RIGHT = "iw/3:ih:iw*2/3:0"
TOP = "iw:ih/2:0:0"
BOTTOM = "iw:ih/2:0:ih/2"


def phase6(c, r, shots, out, media_dir):
    P = "P6."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    slot = [0]

    def show(items, **extra):
        """Put a title on the timeline in its own slot; return (bin_id, frame to grab)."""
        args = {"duration": 25, "items": items}
        args.update(extra)
        bin_id = c.call("bin_add_title", args)["bin_id"]
        pos = slot[0] * 30
        slot[0] += 1
        c.call("clip_insert", {"bin_id": bin_id, "track_id": v, "position": pos})
        return bin_id, pos + 5

    word = {"type": "text", "text": "MMMM", "size": 60}
    _, f = show([dict(word, h="left")])
    l, m, rt = shots.at(f, LEFT), shots.at(f, MID), shots.at(f, RIGHT)
    r.check(P + "h left: the text is in the left third", l > m + 5 and l > rt + 5 and rt < 20, f"{l:.0f} / {m:.0f} / {rt:.0f}")
    _, f = show([dict(word, h="right")])
    l, m, rt = shots.at(f, LEFT), shots.at(f, MID), shots.at(f, RIGHT)
    r.check(P + "h right: the text is in the right third", rt > m + 5 and rt > l + 5 and l < 20, f"{l:.0f} / {m:.0f} / {rt:.0f}")
    _, f = show([dict(word)])
    l, m, rt = shots.at(f, LEFT), shots.at(f, MID), shots.at(f, RIGHT)
    r.check(P + "default: centred, and evenly (left ~ right)", m > l + 5 and m > rt + 5 and abs(l - rt) < 4, f"{l:.0f} / {m:.0f} / {rt:.0f}")
    _, f = show([dict(word, v="top")])
    t, b = shots.at(f, TOP), shots.at(f, BOTTOM)
    r.check(P + "v top", t > b + 5 and b < 20, f"{t:.0f} / {b:.0f}")
    _, f = show([dict(word, v="bottom")])
    t, b = shots.at(f, TOP), shots.at(f, BOTTOM)
    r.check(P + "v bottom", b > t + 5 and t < 20, f"{t:.0f} / {b:.0f}")

    # Alignment inside a multi-line box: a long line and a short one. With
    # align right, the short line sits under the long line's right end.
    two = {"type": "text", "text": "MMMMMMMM\nMM", "size": 50, "x": 40, "y": 100}
    _, f = show([dict(two, align="left")])
    bl, br = shots.at(f, "iw/2:ih/4:0:ih*2/4"), shots.at(f, "iw/2:ih/4:iw/2:ih*2/4")
    _, f = show([dict(two, align="right")])
    rl, rr = shots.at(f, "iw/2:ih/4:0:ih*2/4"), shots.at(f, "iw/2:ih/4:iw/2:ih*2/4")
    r.check(P + "align right moves the short second line right", rr > br + 3 and rl < bl - 3, f"left-aligned {bl:.0f}/{br:.0f}, right-aligned {rl:.0f}/{rr:.0f}")

    _, f = show([dict(word, weight="normal")])
    normal = shots.at(f, MID)
    _, f = show([dict(word, weight="bold")])
    bold = shots.at(f, MID)
    r.check(P + "bold is heavier than normal", bold > normal * 1.15, f"normal {normal:.1f}, bold {bold:.1f}")
    # The weight scale is Qt 6's (400 normal). Proving a light weight needs a
    # family with light faces; the default Noto Sans has none, so Ubuntu.
    try:
        _, f = show([dict(word, font="Ubuntu", weight=400)])
        u_normal = shots.at(f, MID)
        _, f = show([dict(word, font="Ubuntu", weight=100)])
        u_thin = shots.at(f, MID)
        r.check(P + "weight 100 is lighter than 400 (Qt 6 scale)", u_thin < u_normal * 0.92, f"thin {u_thin:.1f}, normal {u_normal:.1f}")
    except ToolError as e:
        r.ok(P + "weight 100 vs 400: skipped, the Ubuntu font is not installed", e.text[:80])

    _, f = show([{"type": "rect", "x": 0, "y": 0, "width": 320, "height": 180, "color": "#ffffff"}])
    q1, q4 = shots.at(f, "iw/2:ih/2:0:0"), shots.at(f, "iw/2:ih/2:iw/2:ih/2")
    r.check(P + "a rect item fills its rectangle", q1 > 200 and q4 < 20, f"{q1:.0f} / {q4:.0f}")
    _, f = show([dict(word, color="#000000")], background="#808080")
    bg = shots.at(f, "iw:ih/6:0:0")
    r.check(P + "background colour", 110 < bg < 140, f"luma {bg:.0f}")
    _, f = show([dict(word, color="#202020", outline={"width": 6, "color": "#ffffff"})])
    outlined = shots.at(f, MID)
    _, f = show([dict(word, color="#202020")])
    plain = shots.at(f, MID)
    r.check(P + "an outline draws around the text", outlined > plain + 10, f"plain {plain:.0f}, outlined {outlined:.0f}")

    img = out / "sq.png"
    subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "color=c=white:s=100x100:d=1", "-frames:v", "1", str(img)], check=True)
    _, f = show([{"type": "image", "path": str(img), "x": 0, "y": 0, "width": 320, "height": 180}])
    q1, q4 = shots.at(f, "iw/2:ih/2:0:0"), shots.at(f, "iw/2:ih/2:iw/2:ih/2")
    r.check(P + "an image item, scaled to 320x180", q1 > 200 and q4 < 20, f"{q1:.0f} / {q4:.0f}")

    bad = [
        ("a bad colour", {"items": [dict(word, color="red")]}, "color must be"),
        ("a bad align", {"items": [dict(word, align="middle")]}, "align must be"),
        ("an unknown item type", {"items": [{"type": "circle"}]}, "item type must be"),
        ("a rect without size", {"items": [{"type": "rect", "x": 0, "y": 0}]}, "needs x, y, width and height"),
        ("a missing image", {"items": [{"type": "image", "path": "/nonexistent.png"}]}, "readable image"),
        ("a font that is not installed", {"items": [dict(word, font="No Such Font 123")]}, "font not installed"),
        ("a weight out of range", {"items": [dict(word, weight=1000)]}, "weight must be"),
        ("nothing to show", {"items": []}, "give items"),
    ]
    count = len(c.call("bin_list")["clips"])
    for label, args, needle in bad:
        expect_error(r, P + "bin_add_title refuses " + label, lambda args=args: c.call("bin_add_title", dict(args, duration=25)), needle)
    r.check(P + "refusals added nothing to the bin", len(c.call("bin_list")["clips"]) == count)

    pct = c.call("bin_add_title", {"duration": 25, "items": [dict(word, text="Step %1 of %2")], "background": "#102030"})["bin_id"]
    xml = c.call("title_get", {"bin_id": pct})["xml"]
    r.check(P + "a title's text may contain %1", "Step %1 of %2" in xml and 'color="16,32,48,255"' in xml, xml[-300:])

    # -- title_get / title_update ---------------------------------------------
    bin_id, f = show([dict(word, h="left")])
    got = c.call("title_get", {"bin_id": bin_id})
    r.check(P + "title_get returns the title document", "<kdenlivetitle" in got["xml"] and 'alignment="4"' in got["xml"] and got["duration"] == 25,
            got["xml"][:200])
    res = c.call("title_update", {"bin_id": bin_id, "items": [dict(word, h="right")], "duration": 40})
    l, rt = shots.at(f, LEFT), shots.at(f, RIGHT)
    r.check(P + "title_update: the timeline shows the new content", rt > l + 5, f"{l:.0f} / {rt:.0f}")
    r.check(P + "title_update: the new length", res["duration"] == 40 and c.call("title_get", {"bin_id": bin_id})["duration"] == 40, json.dumps(res))
    c.call("undo")
    l, rt = shots.at(f, LEFT), shots.at(f, RIGHT)
    r.check(P + "title_update is one undo step", l > rt + 5 and c.call("title_get", {"bin_id": bin_id})["duration"] == 25, f"{l:.0f} / {rt:.0f}")
    color_bin = c.call("bin_add_color", {"color": "#ff0000", "duration": 10})["bin_id"]
    expect_error(r, P + "title_update refuses a clip that is not a title", lambda: c.call("title_update", {"bin_id": color_bin, "items": [word]}), "not a title")
    expect_error(r, P + "title_update refuses bad content, changing nothing",
                 lambda: c.call("title_update", {"bin_id": bin_id, "items": [dict(word, color="nope")]}), "color must be")
    r.check(P + "that refusal changed nothing", 'alignment="4"' in c.call("title_get", {"bin_id": bin_id})["xml"])

# ---------------------------------------------------------------------------
# Phase 7: bin housekeeping
# ---------------------------------------------------------------------------

def bin_entry(c, bin_id):
    return next((cl for cl in c.call("bin_list")["clips"] if cl["id"] == bin_id), None)


def phase7(c, r, shots, out, media_dir):
    P = "P7."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4"), str(media_dir / "clip2.mp4")]})
    clips = {cl["path"].rsplit("/", 1)[-1]: cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path")}
    c1, c2 = clips["clip1.mp4"], clips["clip2.mp4"]
    listed = c.call("bin_list")
    root = listed.get("root_folder_id")
    r.check(P + "bin_list gives folders and each clip's folder", root is not None and bin_entry(c, c1).get("folder_id") == root,
            json.dumps({k: listed.get(k) for k in ("root_folder_id", "folders")}))

    # -- folders, move, rename -------------------------------------------------
    f1 = c.call("bin_folder_add", {"name": "Footage"})["folder_id"]
    f2 = c.call("bin_folder_add", {"name": "Inner", "parent_id": f1})["folder_id"]
    folders = {f["id"]: f for f in c.call("bin_list")["folders"]}
    r.check(P + "bin_folder_add, nested", folders.get(f1, {}).get("name") == "Footage" and folders.get(f2, {}).get("parent_id") == f1, json.dumps(folders))
    c.call("bin_move", {"bin_ids": [c1, c2], "folder_id": f2})
    r.check(P + "bin_move clips into a folder", bin_entry(c, c1)["folder_id"] == f2 and bin_entry(c, c2)["folder_id"] == f2)
    c.call("undo")
    r.check(P + "bin_move is one undo step", bin_entry(c, c1)["folder_id"] == root and bin_entry(c, c2)["folder_id"] == root)
    c.call("redo")
    expect_error(r, P + "a folder cannot move into itself", lambda: c.call("bin_move", {"bin_ids": [f1], "folder_id": f2}), "into itself")
    expect_error(r, P + "bin_move to a clip is refused", lambda: c.call("bin_move", {"bin_ids": [c2], "folder_id": c1}), "not a folder")
    c.call("bin_rename", {"bin_id": c1, "name": "Opening shot"})
    c.call("bin_rename", {"bin_id": f1, "name": "Rushes"})
    folders = {f["id"]: f for f in c.call("bin_list")["folders"]}
    r.check(P + "bin_rename a clip and a folder", bin_entry(c, c1)["name"] == "Opening shot" and folders[f1]["name"] == "Rushes")
    c.call("undo")
    c.call("undo")
    folders = {f["id"]: f for f in c.call("bin_list")["folders"]}
    r.check(P + "each rename is one undo step", bin_entry(c, c1)["name"] == "clip1.mp4" and folders[f1]["name"] == "Footage",
            json.dumps([bin_entry(c, c1), folders[f1]]))

    # -- clip info and properties ---------------------------------------------
    info = c.call("bin_clip_info", {"bin_id": c1})
    r.check(P + "bin_clip_info", info["type"] == "av" and info["width"] == 640 and info["height"] == 360 and info["duration"] == 125
            and info["has_audio"] and info["supports_proxy"], json.dumps(info)[:300])
    c.call("bin_clip_set", {"bin_id": c1, "description": "first"})
    r.check(P + "bin_clip_set: description", c.call("bin_clip_info", {"bin_id": c1})["description"] == "first")
    c.call("bin_clip_set", {"bin_id": c1, "video": False})
    info = c.call("bin_clip_info", {"bin_id": c1})
    r.check(P + "bin_clip_set: video off", info["video_enabled"] is False and info["audio_enabled"] is True, json.dumps(info)[:200])
    r.check(P + "the description survives the reload that video off causes", info["description"] == "first", json.dumps(info)[:200])
    c.call("undo")
    # Undo reloads the clip in the background, as the change itself did.
    deadline = time.time() + 15
    while time.time() < deadline and c.call("bin_clip_info", {"bin_id": c1})["video_enabled"] is not True:
        time.sleep(0.5)
    r.check(P + "bin_clip_set is one undo step", c.call("bin_clip_info", {"bin_id": c1})["video_enabled"] is True)
    c.call("bin_clip_set", {"bin_id": c1, "audio": False})
    info = c.call("bin_clip_info", {"bin_id": c1})
    r.check(P + "bin_clip_set: audio off", info["audio_enabled"] is False and info["video_enabled"] is True, json.dumps(info)[:200])
    c.call("bin_clip_set", {"bin_id": c1, "audio": True})
    r.check(P + "bin_clip_set: audio back on", c.call("bin_clip_info", {"bin_id": c1})["audio_enabled"] is True)
    c.call("bin_clip_set", {"bin_id": c1, "properties": {"force_aspect_ratio": 2.0}})
    r.check(P + "bin_clip_set: a property", c.call("bin_clip_info", {"bin_id": c1})["properties"].get("force_aspect_ratio") == "2")
    c.call("bin_clip_set", {"bin_id": c1, "properties": {"force_aspect_ratio": None}})
    r.check(P + "null puts it back", not c.call("bin_clip_info", {"bin_id": c1})["properties"].get("force_aspect_ratio"))
    c.call("clip_insert", {"bin_id": c1, "track_id": v, "position": 0})
    expect_error(r, P + "bin_clip_set refuses an unknown property", lambda: c.call("bin_clip_set", {"bin_id": c1, "properties": {"resource": "/x"}}),
                 "not one bin_clip_set changes")
    expect_error(r, P + "bin_clip_set checks value kinds", lambda: c.call("bin_clip_set", {"bin_id": c1, "properties": {"force_fps": "fast"}}),
                 "positive number")
    expect_error(r, P + "a video clip has no settable length", lambda: c.call("bin_clip_set", {"bin_id": c1, "duration": 10}), "only a colour")
    color = c.call("bin_add_color", {"color": "#ffffff", "duration": 50})["bin_id"]
    c.call("bin_clip_set", {"bin_id": color, "duration": 80})
    r.check(P + "bin_clip_set: a colour clip's length", c.call("bin_clip_info", {"bin_id": color})["duration"] == 80)

    # -- proxies ----------------------------------------------------------------
    res = c.call("bin_proxy", {"bin_ids": [c2], "enabled": True, "timeout_ms": 120000})
    info = c.call("bin_clip_info", {"bin_id": c2})
    proxy = info.get("proxy")
    r.check(P + "bin_proxy makes a proxy file", bool(proxy) and Path(proxy).exists() and info["proxy_ready"], json.dumps(res))
    c.call("bin_proxy", {"bin_ids": [c2], "enabled": False})
    r.check(P + "bin_proxy enabled false drops it", c.call("bin_clip_info", {"bin_id": c2}).get("proxy") is None)
    expect_error(r, P + "a colour clip has no proxy", lambda: c.call("bin_proxy", {"bin_ids": [color], "enabled": True}), "cannot have a proxy")

    # -- delete -------------------------------------------------------------------
    expect_error(r, P + "a clip on the timeline needs remove_from_timeline", lambda: c.call("bin_delete", {"bin_ids": [c1]}), "remove_from_timeline")
    expect_error(r, P + "a folder with contents needs with_contents", lambda: c.call("bin_delete", {"bin_ids": [f1]}), "with_contents")
    expect_error(r, P + "bin_delete is all or nothing", lambda: c.call("bin_delete", {"bin_ids": [color, "nope"]}), "nothing was deleted")
    r.check(P + "those refusals deleted nothing", bin_entry(c, color) is not None and bin_entry(c, c1) is not None)
    c.call("bin_delete", {"bin_ids": [c1], "remove_from_timeline": True})
    on_tl = [cl for t in c.call("timeline_list")["tracks"] for cl in t.get("clips", [])]
    r.check(P + "bin_delete removes the clip and its timeline uses", bin_entry(c, c1) is None and not on_tl, json.dumps(on_tl)[:200])
    c.call("undo")
    on_tl = [cl for t in c.call("timeline_list")["tracks"] for cl in t.get("clips", [])]
    r.check(P + "bin_delete undoes, timeline uses too", bin_entry(c, c1) is not None and len(on_tl) == 2, json.dumps(on_tl)[:200])
    expect_error(r, P + "a folder holding a clip in use needs remove_from_timeline", lambda: c.call("bin_delete", {"bin_ids": [f1], "with_contents": True}),
                 "remove_from_timeline")
    r.check(P + "that refusal kept the timeline use", len([cl for t in c.call("timeline_list")["tracks"] for cl in t.get("clips", [])]) == 2)
    # f1 holds f2, which holds both clips; clip1 is on the timeline, so both flags.
    c.call("bin_delete", {"bin_ids": [f1], "with_contents": True, "remove_from_timeline": True})
    r.check(P + "a folder deleted with its contents", bin_entry(c, c1) is None and bin_entry(c, c2) is None
            and f1 not in {f["id"] for f in c.call("bin_list")["folders"]})
    seq = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl["type"] == "sequence")
    expect_error(r, P + "the sequence is not deleted", lambda: c.call("bin_delete", {"bin_ids": [seq]}), "sequence")

# ---------------------------------------------------------------------------
# Phase 8: project settings and render options
# ---------------------------------------------------------------------------

def wait_render(c, job, timeout=180):
    deadline = time.time() + timeout
    status = {}
    while time.time() < deadline:
        status = c.call("render_status", {"job": job})
        if status.get("done"):
            return status
        time.sleep(1)
    return status


def probe(path, entries):
    out = subprocess.run(["ffprobe", "-v", "error", "-show_entries", entries, "-of", "json", str(path)],
                         capture_output=True, text=True, timeout=30, check=True).stdout
    return json.loads(out)


def phase8(c, r, shots, out, media_dir):
    P = "P8."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    c.call("clip_insert", {"bin_id": clip1, "track_id": v, "position": 0})

    got = c.call("project_settings_get")
    r.check(P + "project_settings_get", got["profile"]["width"] == 640 and got["profile"]["fps"] == 25 and "proxy" in got,
            json.dumps(got)[:300])

    # -- metadata reaches the rendered file ------------------------------------
    res = c.call("project_settings_set", {"metadata": {"title": "Scan on the Line", "author": "kdenliveAI"}})
    r.check(P + "metadata set", res["metadata"].get("title") == "Scan on the Line" and res["metadata"].get("author") == "kdenliveAI",
            json.dumps(res["metadata"]))
    path = out / "p8_meta.mp4"
    job = c.call("render_start", {"output_path": str(path), "preset": "MP4-H264/AAC", "in": 0, "out": 24})["job"]
    st = wait_render(c, job)
    tags = probe(path, "format_tags").get("format", {}).get("tags", {}) if st.get("success") else {}
    r.check(P + "the title is written into the render", tags.get("title") == "Scan on the Line", json.dumps(tags))
    c.call("project_settings_set", {"metadata": {"author": None}})
    r.check(P + "null removes a metadata entry", "author" not in c.call("project_settings_get")["metadata"])
    expect_error(r, P + "a bad metadata name", lambda: c.call("project_settings_set", {"metadata": {"Bad Name": "x"}}), "lower-case")

    # -- proxy settings ----------------------------------------------------------
    c.call("project_settings_set", {"proxy": {"enabled": True, "auto": False, "min_size": 720}})
    px = c.call("project_settings_get")["proxy"]
    r.check(P + "proxy settings", px["enabled"] is True and px["auto"] is False and px["min_size"] == 720, json.dumps(px))
    expect_error(r, P + "an unknown proxy setting", lambda: c.call("project_settings_set", {"proxy": {"size": 3}}), "not a setting")

    # -- profile: same fps changes the frame; another fps is refused -------------
    profiles = c.call("profile_list", {"fps": 25})["profiles"]
    hd = next((p for p in profiles if p["width"] == 1280 and p["height"] == 720), None)
    if hd is None:
        r.bad(P + "profile_list has a 1280x720 25 fps profile", json.dumps(profiles)[:300])
    else:
        c.call("project_settings_set", {"profile": hd["id"]})
        pf = c.call("project_settings_get")["profile"]
        r.check(P + "profile changed (same fps)", (pf["width"], pf["height"]) == (1280, 720), json.dumps(pf))
        shot = c.call("frame_screenshot", {"position": 10})
        png = out / "p8_hd.png"
        png.write_bytes(base64.b64decode(shot["_image_base64"]))
        dims = probe(png, "stream=width,height")["streams"][0]
        r.check(P + "frames now render at 1280x720", (dims["width"], dims["height"]) == (1280, 720), json.dumps(dims))
        corner = luma(png, "iw/4:ih/4:iw*3/4:ih*3/4")
        render_hd = out / "p8_hd.mp4"
        job = c.call("render_start", {"output_path": str(render_hd), "in": 0, "out": 12})["job"]
        st = wait_render(c, job)
        rdims = probe(render_hd, "stream=width,height")["streams"][0] if st.get("success") else {}
        r.check(P + "the 640x360 clip still fills the 1280x720 frame", corner > 30, f"bottom-right luma {corner:.0f}")
        r.check(P + "and renders at 1280x720", (rdims.get("width"), rdims.get("height")) == (1280, 720), json.dumps(rdims))
    # A frame-rate change: Kdenlive writes a converted copy and opens it.
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    p50x = next((p for p in c.call("profile_list", {"fps": 50})["profiles"]), None)
    if p50x:
        expect_error(r, P + "a never-saved project's frame rate needs a save first", lambda: c.call("project_settings_set", {"profile": p50x["id"]}),
                     "never been saved")
    v25 = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    c.call("clip_insert", {"bin_id": clip1, "track_id": v25, "position": 0})
    c.call("guide_add", {"position": 50, "comment": "two seconds"})
    p50 = next((p for p in c.call("profile_list", {"fps": 50})["profiles"] if p["width"] == 1280 and p["height"] == 720), None)
    if p50 is None:
        r.bad(P + "profile_list has a 1280x720 50 fps profile", "none")
    else:
        expect_error(r, P + "a frame-rate change needs the project saved", lambda: c.call("project_settings_set", {"profile": p50["id"]}), "unsaved")
        expect_error(r, P + "render in past the end is refused", lambda: c.call("render_start", {"output_path": str(out / "x.mp4"), "in": 100000}), "past the end")
        src = out / "p8fps.kdenlive"
        c.call("project_save", {"path": str(src)})
        res = c.call("project_settings_set", {"profile": p50["id"]})
        info = c.call("project_info")
        clips = [cl for t in c.call("timeline_list")["tracks"] if not t["audio"] for cl in t.get("clips", [])]
        guides = [g["position"] for g in c.call("guide_list")["guides"]]
        r.check(P + "frame-rate change: a converted copy is opened", res.get("converted_project", "").endswith("p8fps-5000.kdenlive")
                and abs(info["fps"] - 50) < 0.01, json.dumps(res)[:200])
        # Kdenlive's conversion maps out point 124 to 248: 249 frames.
        r.check(P + "the 5 s clip is still 5 s (250 frames, give or take Kdenlive's rounding) and the guide moved to frame 100",
                clips and abs(clips[0]["duration"] - 250) <= 1 and guides == [100], json.dumps([clips[:1], guides]))
        c.call("project_open", {"path": str(src), "discard_changes": True})
        expect_error(r, P + "an existing converted copy needs overwrite", lambda: c.call("project_settings_set", {"profile": p50["id"]}), "pass overwrite: true")
        res = c.call("project_settings_set", {"profile": p50["id"], "overwrite": True})
        r.check(P + "overwrite replaces it", abs(c.call("project_info")["fps"] - 50) < 0.01, json.dumps(res)[:200])
    expect_error(r, P + "an unknown profile", lambda: c.call("project_settings_set", {"profile": "no_such_profile"}), "unknown profile")

    # -- render options -------------------------------------------------------------
    small = out / "p8_small.mp4"
    job = c.call("render_start", {"output_path": str(small), "in": 0, "out": 24, "params": {"s": "320x180"}})["job"]
    st = wait_render(c, job)
    dims = probe(small, "stream=width,height")["streams"][0] if st.get("success") else {}
    r.check(P + "params override the preset (s=320x180)", (dims.get("width"), dims.get("height")) == (320, 180), json.dumps(dims))
    expect_error(r, P + "a param with spaces is refused",
                 lambda: c.call("render_start", {"output_path": str(out / "x.mp4"), "params": {"s": "320 x 180"}}), "params")
    c.call("guide_add", {"position": 25, "comment": "one"})
    c.call("guide_add", {"position": 75, "comment": "two"})
    res = c.call("render_start", {"output_path": str(out / "p8_split.mp4"), "split_at_guides": True})
    outputs = res.get("outputs", [])
    for j in res.get("job_ids", []):
        wait_render(c, j)
    r.check(P + "split_at_guides renders one file per guide section", len(outputs) >= 2 and all(Path(o).exists() for o in outputs),
            json.dumps(outputs))

# ---------------------------------------------------------------------------
# Phase 9: OpenTimelineIO
# ---------------------------------------------------------------------------

def timeline_summary(c):
    """(position, duration, bin clip name) of every video clip, sorted."""
    bins = {cl["id"]: cl["name"] for cl in c.call("bin_list")["clips"]}
    clips = [cl for t in c.call("timeline_list")["tracks"] if not t["audio"] for cl in t.get("clips", [])]
    return sorted((cl["position"], cl["duration"], bins.get(cl["bin_id"], "?")) for cl in clips)


def phase9(c, r, shots, out, media_dir):
    P = "P9."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4"), str(media_dir / "clip2.mp4")]})
    ids = {cl["path"].rsplit("/", 1)[-1]: cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path")}
    c.call("clip_insert", {"bin_id": ids["clip1.mp4"], "track_id": v, "position": 0})
    a = c.call("clip_insert", {"bin_id": ids["clip2.mp4"], "track_id": v, "position": 125})["clip_id"]
    c.call("clip_resize", {"clip_id": a, "size": 60})
    c.call("guide_add", {"position": 50, "comment": "mark"})
    before = timeline_summary(c)

    otio = out / "p9.otio"
    res = c.call("otio_export", {"path": str(otio)})
    doc = json.loads(otio.read_text()) if otio.exists() else {}
    r.check(P + "otio_export writes an OTIO timeline", doc.get("OTIO_SCHEMA", "").startswith("Timeline") and res["bytes"] > 0,
            json.dumps(res))
    expect_error(r, P + "otio_export needs an absolute path", lambda: c.call("otio_export", {"path": "rel.otio"}), "absolute")

    c.call("project_save", {"path": str(out / "p9.kdenlive")})
    res = c.call("otio_import", {"path": str(otio)})
    after = timeline_summary(c)
    r.check(P + "otio_import into a new project gives back the same cuts", after == before, json.dumps([before, after]))
    lit = shots.at(150)
    r.check(P + "the imported timeline plays", lit > 60, f"luma {lit:.0f}")
    guides = [(g["position"], g["comment"]) for g in c.call("guide_list")["guides"]]
    r.check(P + "the guide comes back too", (50, "mark") in guides, json.dumps(guides))

    expect_error(r, P + "otio_import refuses a file that is not OTIO", lambda: c.call("otio_import", {"path": str(out / "p9.kdenlive"), "discard_changes": True}),
                 "not an OpenTimelineIO")
    broken = out / "p9_missing.otio"
    broken.write_text(otio.read_text().replace("clip2.mp4", "nowhere.mp4"))
    expect_error(r, P + "otio_import refuses missing media, naming it", lambda: c.call("otio_import", {"path": str(broken), "discard_changes": True}),
                 "nowhere.mp4")
    r.check(P + "those refusals left the project alone", timeline_summary(c) == after)

# ---------------------------------------------------------------------------
# Phase 12: a person's input never runs inside an MCP command
# ---------------------------------------------------------------------------

def phase12(c, r, shots, out, media_dir):
    P = "P12."
    import shutil
    import threading
    if not shutil.which("xdotool"):
        r.ok(P + "skipped: xdotool is not installed (it types into the virtual display)")
        return
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    path = str(out / "p12.kdenlive")
    c.call("project_save", {"path": path})
    wins = subprocess.run(["xdotool", "search", "--onlyvisible", "--class", "kdenlive"], capture_output=True, text=True).stdout.split()
    if not wins:
        r.bad(P + "found the Kdenlive window", "xdotool found none")
        return
    def key(k, main_window=True):
        # Focus the main window first (closing a dialog can leave the virtual
        # display with no focused window: there is no WM), except for a key
        # meant for a dialog that is up.
        if main_window:
            subprocess.run(["xdotool", "windowfocus", "--sync", wins[-1]], check=False)
        subprocess.run(["xdotool", "key", k], check=False)

    # Control: with no command running, Ctrl+O opens the Open dialog, and
    # the next tool call is refused because of it.
    key("ctrl+o")
    time.sleep(1.5)
    expect_error(r, P + "control: Ctrl+O opens the Open dialog when no command runs", lambda: c.call("project_info"), "Open")
    key("Escape", main_window=False)
    time.sleep(1.0)
    try:
        c.call("project_info")
        r.ok(P + "control: Escape closed it")
    except ToolError as e:
        r.bad(P + "control: Escape closed it", e.text)
        return

    # Control 2: Ctrl+Z (undo) acts on the model, and nothing in Kdenlive
    # holds it back while no background task runs.
    def guides():
        return [g["position"] for g in c.call("guide_list")["guides"]]

    c.call("guide_add", {"position": 10, "comment": "control"})
    key("ctrl+z")
    time.sleep(1.0)
    r.check(P + "control: Ctrl+Z undoes an edit when no command runs", guides() == [], json.dumps(guides()))

    # During a command that pumps the event loop (bin_clip_set waits for the
    # clip to be idle, a quarter second at least, with no task running),
    # Ctrl+Z is pressed once. Without the input blocker the undo runs in the
    # middle of the command and takes the guide away.
    c.call("bin_add_color", {"color": "#ffffff", "duration": 25})
    color = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl["type"] == "color")
    c.call("guide_add", {"position": 20, "comment": "keep"})
    sent = []

    def typist():
        time.sleep(0.08)
        key("ctrl+z")
        sent.append(time.time())

    th = threading.Thread(target=typist)
    th.start()
    started = time.time()
    try:
        res = c.call("bin_clip_set", {"bin_id": color, "description": "pumping"})
    except Exception as e:  # noqa: BLE001
        res = {"error": f"{type(e).__name__}: {e}"}
    done = time.time()
    th.join()
    r.check(P + "the key was pressed while the command ran", bool(sent) and sent[0] < done,
            f"pressed {sent[0] - started if sent else -1:.2f} s in, call took {done - started:.2f} s")
    r.check(P + "the command ran", "error" not in res, json.dumps(res)[:200])
    time.sleep(1.0)
    # A leaked Ctrl+Z would undo the newest edit: by 0.1 s into the call that
    # is the command's own description change (it is pushed first, then the
    # command waits), else the guide.
    desc = c.call("bin_clip_info", {"bin_id": color})["description"]
    r.check(P + "the key press did not act during the command (edit and guide both intact)", desc == "pumping" and guides() == [20],
            f"description {desc!r}, guides {guides()}")

# ---------------------------------------------------------------------------
# Phase 3b: time remap (keyframed speed)
# ---------------------------------------------------------------------------

def phase3b(c, r, shots, out, media_dir):
    P = "P3b."
    ramp = out / "ramp.mp4"
    make_ramp(ramp)  # luma = 20 + 40 x source seconds; 25 fps, 125 frames
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    track = video_track(c)
    c.call("bin_add", {"paths": [str(ramp)]})
    bin_id = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("ramp.mp4"))
    ins = c.call("clip_insert", {"bin_id": bin_id, "track_id": track, "position": 0})
    clip = ins["clip_id"]
    audio = ins.get("audio_clip_id")

    def luma_at_source(frame):
        return 20 + 40 * frame / 25

    # Twice as fast over the first 50 output frames.
    res = c.call("clip_time_remap", {"clip_id": clip, "keyframes": [{"frame": 0, "source_frame": 0}, {"frame": 49, "source_frame": 98}]})
    r.check(P + "remapped: the clip is 50 frames", res["duration"] == 50 and res["remapped"] is True, json.dumps(res))
    r.check(P + "the map reads back", [(k["frame"], k["source_frame"]) for k in res["keyframes"]] == [(0, 0), (49, 98)], json.dumps(res["keyframes"]))
    if audio is not None:
        r.check(P + "the audio half follows", clip_pos(c, audio)["duration"] == 50, json.dumps(clip_pos(c, audio)))
    l25 = shots.at(25)
    r.check(P + "output frame 25 shows source frame 50", abs(l25 - luma_at_source(50)) < 12, f"luma {l25:.0f}, expected {luma_at_source(50):.0f}")
    r.check(P + "timeline_list says it is remapped", clip_pos(c, clip).get("time_remap") is True, json.dumps(clip_pos(c, clip)))

    # A freeze: every output frame shows source frame 75.
    c.call("clip_time_remap", {"clip_id": clip, "keyframes": [{"frame": 0, "source_frame": 75}, {"frame": 49, "source_frame": 75}]})
    f5, f45 = shots.at(5), shots.at(45)
    r.check(P + "a freeze frame holds source frame 75", abs(f5 - luma_at_source(75)) < 12 and abs(f45 - luma_at_source(75)) < 12,
            f"{f5:.0f} / {f45:.0f}, expected {luma_at_source(75):.0f}")
    c.call("undo")
    l25 = shots.at(25)
    r.check(P + "a remap edit is one undo step", abs(l25 - luma_at_source(50)) < 12, f"luma {l25:.0f}")

    # Backwards, full length.
    res = c.call("clip_time_remap", {"clip_id": clip, "keyframes": [{"frame": 0, "source_frame": 124}, {"frame": 124, "source_frame": 0}]})
    b0, b120 = shots.at(0), shots.at(120)
    r.check(P + "remapped backwards: bright first, dark last", res["duration"] == 125 and b0 > 160 and b120 < 50, f"{b0:.0f} / {b120:.0f}")

    for label, keys, needle in [
        ("a map not starting at frame 0", [{"frame": 5, "source_frame": 0}, {"frame": 10, "source_frame": 5}], "frame 0"),
        ("a source frame past the source", [{"frame": 0, "source_frame": 0}, {"frame": 10, "source_frame": 500}], "the source has frames"),
        ("a single keyframe", [{"frame": 0, "source_frame": 0}], "at least two"),
    ]:
        expect_error(r, P + "refuses " + label, lambda keys=keys: c.call("clip_time_remap", {"clip_id": clip, "keyframes": keys}), needle)
    color = white_clip(c, track, 400, 50)
    expect_error(r, P + "refuses a colour clip", lambda: c.call("clip_time_remap", {"clip_id": color, "keyframes": [{"frame": 0, "source_frame": 0}, {"frame": 9, "source_frame": 9}]}), "needs video or audio")

    path = str(out / "p3b.kdenlive")
    c.call("project_save", {"path": path})
    c.call("project_open", {"path": path, "discard_changes": True})
    clips = [cl for t in c.call("timeline_list")["tracks"] if not t["audio"] for cl in t.get("clips", [])]
    clip = next((cl["id"] for cl in clips if cl["position"] == 0), clip)
    b0 = shots.at(0)
    r.check(P + "a remap survives save and reopen", clip_pos(c, clip).get("time_remap") is True and b0 > 160, f"luma {b0:.0f}")

    res = c.call("clip_time_remap", {"clip_id": clip, "enabled": False})
    r.check(P + "enabled false turns remapping off", res["remapped"] is False and clip_pos(c, clip).get("time_remap") is not True, json.dumps(res))
    l10 = shots.at(10)
    r.check(P + "and the clip plays normally again", abs(l10 - luma_at_source(10)) < 12, f"luma {l10:.0f}, expected {luma_at_source(10):.0f}")

# ---------------------------------------------------------------------------
# Phase 10: audio mixer, ranges and multicam
# ---------------------------------------------------------------------------

def channel_level(path, channel, freq=440, start=0.2, length=0.6):
    """Level (dB) of freq in one channel (0 left, 1 right) of a rendered file."""
    outp = subprocess.run(
        [FFMPEG, "-nostdin", "-ss", str(start), "-t", str(length), "-i", str(path),
         "-af", f"pan=mono|c0=c{channel},bandpass=f={freq}:width_type=q:w=30,volumedetect", "-f", "null", "-"],
        capture_output=True, text=True, timeout=30, check=True).stderr
    for line in outp.splitlines():
        if "mean_volume:" in line:
            return float(line.split("mean_volume:")[1].split()[0])
    raise RuntimeError("no level")


def phase10(c, r, shots, out, media_dir):
    P = "P10."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    ins = c.call("clip_insert", {"bin_id": clip1, "track_id": v, "position": 0})
    a = ins["audio_track_id"]

    def render(name):
        path = out / name
        job = c.call("render_start", {"output_path": str(path), "in": 0, "out": 30})["job"]
        st = wait_render(c, job)
        if not st.get("success"):
            raise RuntimeError(f"render failed: {st}")
        return path

    base = render("p10_base.mp4")
    l0, r0 = channel_level(base, 0), channel_level(base, 1)
    res = c.call("track_volume", {"track_id": a, "db": -12})
    r.check(P + "track_volume reports the level", abs(res["volume_db"] + 12) < 0.01, json.dumps(res))
    r.check(P + "timeline_list shows it", abs(track(c, a).get("volume_db", 0) + 12) < 0.01, json.dumps(track(c, a)))
    quiet = render("p10_quiet.mp4")
    lq = channel_level(quiet, 0)
    r.check(P + "rendered: 12 dB quieter", abs((l0 - lq) - 12) < 2.5, f"{l0:.1f} -> {lq:.1f} dB")
    c.call("undo")
    r.check(P + "track_volume is one undo step", abs(track(c, a).get("volume_db", 99)) < 0.01, json.dumps(track(c, a)))

    c.call("track_pan", {"track_id": a, "pan": -1})
    left = render("p10_left.mp4")
    ll, lr = channel_level(left, 0), channel_level(left, 1)
    r.check(P + "pan -1: the sound is on the left only", ll > lr + 20 and abs(ll - l0) < 6, f"before L {l0:.1f} R {r0:.1f}; after L {ll:.1f} R {lr:.1f}")
    c.call("track_pan", {"track_id": a, "pan": 0})
    r.check(P + "pan 0 is centre again", abs(track(c, a).get("pan", 9)) < 0.01, json.dumps(track(c, a)))

    c.call("track_volume", {"master": True, "db": -6})
    master = render("p10_master.mp4")
    lm = channel_level(master, 0)
    r.check(P + "master volume -6 dB", abs((l0 - lm) - 6) < 2.5, f"{l0:.1f} -> {lm:.1f} dB")
    c.call("track_volume", {"master": True, "db": 0})

    expect_error(r, P + "a video track has no mixer", lambda: c.call("track_volume", {"track_id": v, "db": -3}), "video track")
    expect_error(r, P + "db out of range", lambda: c.call("track_volume", {"track_id": a, "db": 40}), "-100 to 24")
    expect_error(r, P + "pan out of range", lambda: c.call("track_pan", {"track_id": a, "pan": 2}), "-1 (left) to 1")

    # -- ranges -----------------------------------------------------------------
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    lower = c.call("track_add", {"kind": "video", "name": "Lower"})["track_id"]
    upper = c.call("track_add", {"kind": "video", "name": "Upper"})["track_id"]
    white = white_clip(c, lower, 0, 100)
    color_clip(c, upper, 0, 100, "#000000")
    r.check(P + "the black upper track covers the white lower one", shots.at(30) < 25)

    res = c.call("multicam_select", {"track_id": lower, "in": 20, "out": 40})
    r.check(P + "multicam_select lifts the other camera", upper in res["lifted_tracks"], json.dumps(res))
    s10, s30, s50 = shots.at(10), shots.at(30), shots.at(50)
    r.check(P + "rendered: the kept camera shows only in the range", s10 < 25 and s30 > 200 and s50 < 25, f"{s10:.0f} / {s30:.0f} / {s50:.0f}")
    c.call("undo")
    r.check(P + "multicam_select is one undo step", shots.at(30) < 25)
    expect_error(r, P + "multicam needs a video track", lambda: c.call("multicam_select", {"track_id": 1, "in": 0, "out": 10}), "video track")

    before = c.call("project_info")["duration"]
    c.call("range_remove", {"in": 20, "out": 40, "ripple": False})
    r.check(P + "lift leaves a gap (black at 30) and the same length",
            shots.at(30) < 25 and c.call("project_info")["duration"] == before, f"duration {c.call('project_info')['duration']}")
    c.call("undo")
    c.call("range_remove", {"in": 20, "out": 40})
    r.check(P + "extract closes the gap: 20 frames shorter", c.call("project_info")["duration"] == before - 20,
            f"{before} -> {c.call('project_info')['duration']}")
    c.call("undo")
    r.check(P + "range_remove is one undo step", c.call("project_info")["duration"] == before)
    expect_error(r, P + "out before in", lambda: c.call("range_remove", {"in": 40, "out": 20}), "after in")
    c.call("track_set", {"track_id": upper, "locked": True})
    expect_error(r, P + "a locked track in track_ids is refused", lambda: c.call("range_remove", {"in": 0, "out": 5, "track_ids": [upper]}), "locked")

# ---------------------------------------------------------------------------
# Phase 10 (effects): effects on a track's and the master's effect stack
# ---------------------------------------------------------------------------

def phase10fx(c, r, shots, out, media_dir):
    P = "P10fx."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    white_clip(c, v, 0, 100)
    res = c.call("effect_add", {"track_id": v, "effect_id": "brightness", "params": {"level": 0}})
    r.check(P + "effect_add on a video track", res.get("track_id") == v and res.get("row") == 0, json.dumps(res))
    listed = c.call("clip_effects", {"track_id": v})["effects"]
    r.check(P + "clip_effects lists the track's stack", [e["effect_id"] for e in listed] == ["brightness"], json.dumps(listed))
    d = shots.at(50)
    r.check(P + "rendered: the track effect darkens the whole track", d < 30, f"luma {d:.0f}")
    kf = c.call("effect_keyframes", {"track_id": v, "row": 0, "param": "level",
                                     "keyframes": [{"frame": 0, "value": 0}, {"frame": 50, "value": 1}]})
    r.check(P + "track effect keyframes read back", [k["frame"] for k in kf["keyframes"]] == [0, 50], json.dumps(kf["keyframes"]))
    f0, f75 = shots.at(0), shots.at(75)
    r.check(P + "rendered: the keyframes count from the timeline's start", f0 < 30 and f75 > 200, f"{f0:.0f} / {f75:.0f}")
    c.call("effect_enable", {"track_id": v, "row": 0, "enabled": False})
    r.check(P + "a disabled track effect lets the picture through", shots.at(0) > 200)
    c.call("effect_enable", {"track_id": v, "row": 0, "enabled": True})
    p = c.call("effect_params", {"track_id": v, "row": 0})
    r.check(P + "effect_params on a track effect", p["effect_id"] == "brightness" and p.get("track_id") == v, json.dumps(p)[:200])
    c.call("effect_remove", {"track_id": v, "row": 0})
    r.check(P + "effect_remove on a track", c.call("clip_effects", {"track_id": v})["effects"] == [] and shots.at(0) > 200)
    c.call("undo")
    r.check(P + "undo brings it back", len(c.call("clip_effects", {"track_id": v})["effects"]) == 1)

    a = next(t["id"] for t in c.call("timeline_list")["tracks"] if t["audio"])
    expect_error(r, P + "an audio effect on a video track", lambda: c.call("effect_add", {"track_id": v, "effect_id": "volume"}), "audio effect")
    expect_error(r, P + "a video effect on an audio track", lambda: c.call("effect_add", {"track_id": a, "effect_id": "brightness"}), "video effect")
    expect_error(r, P + "no target", lambda: c.call("clip_effects", {}), "give clip_id")

    # The master stack: an audio effect on the whole mix, proven on a render.
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    clip1 = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("clip1.mp4"))
    c.call("clip_insert", {"bin_id": clip1, "track_id": v, "position": 0})

    def render(name):
        path = out / name
        job = c.call("render_start", {"output_path": str(path), "in": 0, "out": 30})["job"]
        st = wait_render(c, job)
        if not st.get("success"):
            raise RuntimeError(f"render failed: {st}")
        return path

    l0 = channel_level(render("p10fx_base.mp4"), 0)
    res = c.call("effect_add", {"master": True, "effect_id": "volume", "params": {"level": -12}})
    r.check(P + "effect_add on the master", res.get("master") is True, json.dumps(res))
    l1 = channel_level(render("p10fx_master.mp4"), 0)
    r.check(P + "rendered: the master volume effect takes 12 dB off", abs((l0 - l1) - 12) < 2.5, f"{l0:.1f} -> {l1:.1f} dB")

# ---------------------------------------------------------------------------
# Phase 10 (tracking): effect_analyse with the Motion Tracker
# ---------------------------------------------------------------------------

def phase10track(c, r, shots, out, media_dir):
    P = "P10track."
    moving = out / "moving.mp4"
    if not moving.exists():
        # A white square moving right at 100 px/s on black, from x=20.
        subprocess.run([FFMPEG, "-nostdin", "-v", "error", "-y", "-f", "lavfi", "-i", "color=c=black:s=640x360:r=25:d=4",
                        "-f", "lavfi", "-i", "color=c=white:s=60x60:r=25:d=4", "-filter_complex", "[0][1]overlay=x='20+t*100':y=150",
                        "-c:v", "libx264", "-pix_fmt", "yuv420p", str(moving)],
                       check=True, timeout=60)
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(moving)]})
    bin_id = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("moving.mp4"))
    clip = c.call("clip_insert", {"bin_id": bin_id, "track_id": v, "position": 0})["clip_id"]
    c.call("effect_add", {"clip_id": clip, "effect_id": "opencv.tracker"})
    res = c.call("effect_analyse", {"clip_id": clip, "row": 0, "rect": "15 145 70 70", "timeout_ms": 120000})
    keys = res.get("keyframes", [])
    xs = [(k["frame"], int(str(k["value"]).split()[0])) for k in keys]
    r.check(P + "the tracker returns its path as keyframes", len(keys) >= 5, json.dumps(keys)[:300])
    at50 = next((x for f, x in xs if f >= 50), None)
    r.check(P + "the path follows the square (about 100 px/s)", at50 is not None and 180 <= at50 <= 260 and xs[0][1] < 40,
            json.dumps(xs[:12]))
    p = next(q for q in c.call("effect_params", {"clip_id": clip, "row": 0})["params"] if q["name"] == "results")
    r.check(P + "effect_params shows the tracked keyframes", len(p["keyframes"]) == len(keys))
    started = time.time()
    again = c.call("effect_analyse", {"clip_id": clip, "row": 0, "rect": "15 145 70 70", "timeout_ms": 120000})
    r.check(P + "analysing again with the same result succeeds at once", len(again.get("keyframes", [])) == len(keys) and time.time() - started < 30,
            f"{time.time() - started:.1f} s")
    c.call("undo")
    c.call("undo")
    p = next(q for q in c.call("effect_params", {"clip_id": clip, "row": 0})["params"] if q["name"] == "results")
    r.check(P + "the analysis result is one undo step", len(p["keyframes"]) < len(keys), json.dumps(p["keyframes"])[:200])
    c.call("effect_add", {"clip_id": clip, "effect_id": "brightness"})
    expect_error(r, P + "an effect with nothing to analyse", lambda: c.call("effect_analyse", {"clip_id": clip, "row": 1}), "nothing to analyse")
    expect_error(r, P + "a bad rect", lambda: c.call("effect_analyse", {"clip_id": clip, "row": 0, "rect": "1 2 3"}), "x y width height")

# ---------------------------------------------------------------------------
# Phase 7b: a timeline clip's deletion leaves another bin clip's jobs alone
# ---------------------------------------------------------------------------

def phase7b(c, r, shots, out, media_dir):
    P = "P7b."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    c.call("bin_add", {"paths": [str(media_dir / "clip1.mp4")]})
    c.call("bin_add", {"paths": [str(media_dir / "clip2.mp4")]})
    ids = {cl["path"].rsplit("/", 1)[-1]: cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path")}
    timeline_clip = c.call("clip_insert", {"bin_id": ids["clip1.mp4"], "track_id": v, "position": 0})["clip_id"]
    # Tasks are filed by bare id: this needs the timeline clip and clip2's
    # bin entry to share a number (they do in a fresh project: both 5).
    if str(timeline_clip) != str(ids["clip2.mp4"]):
        r.ok(P + "skipped: ids do not collide here", f"timeline clip {timeline_clip}, clip2 bin id {ids['clip2.mp4']}")
        return
    c.call("bin_clip_set", {"bin_id": ids["clip2.mp4"], "video": False})
    # undo starts clip2's reload in the background; the delete follows at once.
    started = time.time()
    try:
        res = c.call("batch", {"commands": [{"action": "undo"}, {"action": "clip_delete", "clip_ids": [timeline_clip]}]})
        ok = True
    except Exception as e:  # noqa: BLE001 - a deadlock shows up as a timeout
        res = {"error": f"{type(e).__name__}: {e}"}
        ok = False
    r.check(P + "deleting timeline clip N while bin clip N reloads does not hang", ok and time.time() - started < 30,
            json.dumps(res)[:300])
    deadline = time.time() + 15
    info = {}
    while time.time() < deadline:
        info = c.call("bin_clip_info", {"bin_id": ids["clip2.mp4"]})
        if info.get("video_enabled"):
            break
        time.sleep(0.5)
    r.check(P + "and bin clip N's reload finished (video back on, not marked missing)", info.get("video_enabled") is True,
            json.dumps(info)[:300])

# ---------------------------------------------------------------------------
# Phase 1b: masks — the rotoscoping spline
# ---------------------------------------------------------------------------

def phase1b(c, r, shots, out, media_dir):
    P = "P1b."
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    v = video_track(c)
    clip = white_clip(c, v, 0, 100)
    c.call("effect_add", {"clip_id": clip, "effect_id": "rotoscoping"})
    spline = next(p for p in c.call("effect_params", {"clip_id": clip, "row": 0})["params"] if p["name"] == "spline")
    r.check(P + "the spline is settable and keyframable", spline["settable"] and spline["keyframable"], json.dumps(spline)[:200])
    tl_square = [[0, 0], [320, 0], [320, 180], [0, 180]]
    br_square = [[320, 180], [640, 180], [640, 360], [320, 360]]
    c.call("effect_set", {"clip_id": clip, "row": 0, "params": {"spline": tl_square}})
    tl, br = shots.at(10, "iw/4:ih/4:iw/8:ih/8"), shots.at(10, "iw/4:ih/4:iw*5/8:ih*5/8")
    r.check(P + "rendered: only the masked top-left quarter shows", tl > 200 and br < 30, f"inside {tl:.0f}, outside {br:.0f}")
    res = c.call("effect_keyframes", {"clip_id": clip, "row": 0, "param": "spline",
                                      "keyframes": [{"frame": 0, "value": tl_square}, {"frame": 50, "value": br_square}]})
    got = [(k["frame"], k["value"]) for k in res["keyframes"]]
    r.check(P + "mask keyframes read back in pixels", got == [(0, tl_square), (50, br_square)], json.dumps(got))
    a_tl, a_br = shots.at(50, "iw/4:ih/4:iw/8:ih/8"), shots.at(50, "iw/4:ih/4:iw*5/8:ih*5/8")
    r.check(P + "rendered: by frame 50 the mask has moved to the bottom-right", a_br > 200 and a_tl < 30, f"top-left {a_tl:.0f}, bottom-right {a_br:.0f}")
    c.call("undo")
    r.check(P + "mask keyframes are one undo step", len(c.call("effect_params", {"clip_id": clip, "row": 0})["params"][0]["keyframes"]) == 1)
    expect_error(r, P + "a mask needs three points", lambda: c.call("effect_set", {"clip_id": clip, "row": 0, "params": {"spline": [[0, 0], [5, 5]]}}),
                 "at least three")
    # Vignette's centre is a "fake point": one widget over the MLT x and y
    # properties, as fractions of the frame.
    c.call("effect_add", {"clip_id": clip, "effect_id": "vignette"})
    row = len(c.call("clip_effects", {"clip_id": clip})["effects"]) - 1
    c.call("effect_enable", {"clip_id": clip, "row": 0, "enabled": False})
    res = c.call("effect_keyframes", {"clip_id": clip, "row": row, "param": "kdenlive:point",
                                      "keyframes": [{"frame": 0, "value": "0.25 0.5"}, {"frame": 50, "value": "0.75 0.5"}]})
    r.check(P + "a fake point's keyframes read back", [k["value"] for k in res["keyframes"]] == ["0.25 0.5", "0.75 0.5"], json.dumps(res["keyframes"]))
    l0, r0 = shots.at(0, "iw/4:ih:0:0"), shots.at(0, "iw/4:ih:iw*3/4:0")
    l50, r50 = shots.at(50, "iw/4:ih:0:0"), shots.at(50, "iw/4:ih:iw*3/4:0")
    r.check(P + "rendered: the vignette's bright centre moves from left to right", l0 > r0 + 50 and r50 > l50 + 50,
            f"frame 0 L{l0:.0f} R{r0:.0f}, frame 50 L{l50:.0f} R{r50:.0f}")
    expect_error(r, P + "mask points are [x, y]", lambda: c.call("effect_set", {"clip_id": clip, "row": 0, "params": {"spline": [[0], [5, 5], [9, 9]]}}),
                 "[x, y]")

# ---------------------------------------------------------------------------
# Phase 13: subtitles from speech (Whisper)
# ---------------------------------------------------------------------------

def phase13(c, r, shots, out, media_dir):
    P = "P13."
    import shutil
    speech = out / "speech.wav"
    if not speech.exists():
        if not shutil.which("espeak-ng"):
            r.ok(P + "skipped: espeak-ng is not installed (it makes the test speech)")
            return
        subprocess.run(["espeak-ng", "-w", str(speech), "The fish tank is full. Open the valve slowly."], check=True, timeout=30)
    c.call("project_new", {"width": 640, "height": 360, "fps": 25, "discard_changes": True})
    a = next(t["id"] for t in c.call("timeline_list")["tracks"] if t["audio"])
    c.call("bin_add", {"paths": [str(speech)]})
    bin_id = next(cl["id"] for cl in c.call("bin_list")["clips"] if cl.get("path", "").endswith("speech.wav"))
    c.call("clip_insert", {"bin_id": bin_id, "track_id": a, "position": 250})
    try:
        # A range starting at 8 s: the subtitles must land at the range's
        # offset (Whisper's own timing inside it is coarse, ~0.5 s).
        res = c.call("subtitles_from_speech", {"model": "base", "language": "en", "in": 200, "timeout_ms": 600000})
    except ToolError as e:
        if "not set up" in e.text or "not installed" in e.text:
            r.ok(P + "skipped: Whisper or its base model is not installed", e.text[:120])
            return
        raise
    text = " ".join(sub["text"] for sub in res["subtitles"]).lower()
    r.check(P + "the speech becomes subtitles", res["added"] >= 1 and "fish tank" in text and "slowly" in text, json.dumps(res)[:300])
    starts = [sub["start"] for sub in c.call("subtitle_list")["subtitles"]]
    r.check(P + "placed at the range's offset, near the speech (frame 250)", starts and 200 <= min(starts) <= 260, json.dumps(starts))
    c.call("undo")
    r.check(P + "the import is one undo step", c.call("subtitle_list")["subtitles"] == [])
    expect_error(r, P + "an uninstalled model is refused, not downloaded", lambda: c.call("subtitles_from_speech", {"model": "large-v3"}), "not installed")
    expect_error(r, P + "an unknown model", lambda: c.call("subtitles_from_speech", {"model": "huge"}), "unknown Whisper model")


PHASES = {"1": phase1, "1b": phase1b, "2": phase2, "3": phase3, "3b": phase3b, "4": phase4, "5": phase5, "6": phase6, "7": phase7, "7b": phase7b, "8": phase8, "9": phase9, "10": phase10, "10fx": phase10fx, "10track": phase10track, "12": phase12, "13": phase13}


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
        except Exception as e:  # noqa: BLE001 - a hung or dead instance must still give a summary
            r.bad(f"P{key}. section aborted", f"{type(e).__name__}: {e}")
    return 0 if r.summary() else 1


if __name__ == "__main__":
    sys.exit(main())
