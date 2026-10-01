#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 kdenliveAI contributors
"""
End-to-end test of the Kdenlive MCP server, against a REAL running instance.

Python stdlib only (urllib, json, subprocess) — no third-party packages.
Speaks plain JSON-RPC 2.0 over HTTP, the same way any MCP client does; does
not use the Python MCP SDK, so this is also a protocol-conformance check.

Usage:
    e2e.py --url http://127.0.0.1:8395/mcp --media-dir DIR --out-dir DIR

media-dir must already contain (see tests/mcp/make_media.sh):
    clip1.mp4   5s testsrc + tone
    clip2.mp4   5s testsrc + tone (different color)
    audio.wav   10s sine

out-dir is where PNG screenshots and the rendered file are written; it is
also used for the project file and its re-saved copy.

Exit code 0 iff every check passed.
"""
import argparse
import base64
import json
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

PASS = "PASS"
FAIL = "FAIL"


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message


class ToolError(Exception):
    """A tool ran but reported isError: true."""

    def __init__(self, text):
        super().__init__(text)
        self.text = text


class Client:
    def __init__(self, url):
        self.url = url
        self._id = 0

    def _post(self, payload, headers=None):
        data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(self.url, data=data, method="POST")
        req.add_header("Content-Type", "application/json")
        for k, v in (headers or {}).items():
            req.add_header(k, v)
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:
                body = resp.read()
                return resp.status, dict(resp.getheaders()), body
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers.items()), e.read()

    def rpc(self, method, params=None):
        self._id += 1
        payload = {"jsonrpc": "2.0", "id": self._id, "method": method}
        if params is not None:
            payload["params"] = params
        status, _headers, body = self._post(payload)
        if status != 200:
            raise RpcError(status, body.decode("utf-8", "replace"))
        obj = json.loads(body)
        if "error" in obj:
            raise RpcError(obj["error"]["code"], obj["error"]["message"])
        return obj["result"]

    def notify(self, method, params=None):
        payload = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            payload["params"] = params
        status, _headers, _body = self._post(payload)
        return status

    def initialize(self):
        result = self.rpc(
            "initialize",
            {
                "protocolVersion": "2025-06-18",
                "capabilities": {},
                "clientInfo": {"name": "kdenliveai-e2e", "version": "0"},
            },
        )
        self.notify("notifications/initialized")
        return result

    def call(self, name, arguments=None):
        result = self.rpc("tools/call", {"name": name, "arguments": arguments or {}})
        content = result.get("content", [])
        if result.get("isError"):
            text = "; ".join(c.get("text", "") for c in content if c.get("type") == "text")
            raise ToolError(text or "tool failed with no message")
        parsed = {}
        image_b64 = None
        for c in content:
            if c.get("type") == "text":
                try:
                    parsed = json.loads(c["text"])
                except (json.JSONDecodeError, KeyError):
                    pass
            elif c.get("type") == "image":
                image_b64 = c.get("data")
        if image_b64 is not None:
            parsed = dict(parsed)
            parsed["_image_base64"] = image_b64
        return parsed

    def raw_post(self, body_bytes, headers=None):
        req = urllib.request.Request(self.url, data=body_bytes, method="POST")
        req.add_header("Content-Type", "application/json")
        for k, v in (headers or {}).items():
            req.add_header(k, v)
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                return resp.status, dict(resp.getheaders()), resp.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers.items()), e.read()

    def raw_get(self, path="/mcp"):
        base = self.url.rsplit("/mcp", 1)[0]
        req = urllib.request.Request(base + path, method="GET")
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                return resp.status, dict(resp.getheaders()), resp.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers.items()), e.read()


class Report:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def ok(self, name, detail=""):
        self.passed += 1
        print(f"{PASS}: {name}" + (f" ({detail})" if detail else ""))

    def bad(self, name, reason):
        self.failed += 1
        self.failures.append(name)
        print(f"{FAIL}: {name}: {reason}")

    def check(self, name, condition, detail=""):
        if condition:
            self.ok(name, detail)
        else:
            self.bad(name, detail or "condition was false")

    def summary(self):
        total = self.passed + self.failed
        print(f"\n{self.passed}/{total} passed")
        if self.failures:
            print("Failed steps: " + ", ".join(self.failures))
        return self.failed == 0


def band_level(ffmpeg, path, start, freq, length=0.4):
    """Mean level in dB of a narrow band around freq, over [start, start+length)."""
    out = subprocess.run(
        [ffmpeg, "-nostdin", "-ss", str(start), "-t", str(length), "-i", path,
         "-af", f"bandpass=f={freq}:width_type=q:w=30,volumedetect", "-f", "null", "-"],
        capture_output=True, text=True, timeout=30, check=True,
    ).stderr
    for line in out.splitlines():
        if "mean_volume:" in line:
            return float(line.split("mean_volume:")[1].split()[0])
    raise RuntimeError(f"no level measured at {start}s")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8395/mcp")
    ap.add_argument("--media-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--ffprobe", default="ffprobe")
    ap.add_argument("--ffmpeg", default="ffmpeg")
    args = ap.parse_args()

    media = Path(args.media_dir)
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)

    clip1 = str(media / "clip1.mp4")
    clip2 = str(media / "clip2.mp4")
    audio = str(media / "audio.wav")
    project_path = str(out / "e2e_project.kdenlive")
    render_path = str(out / "e2e_render.mp4")

    r = Report()
    c = Client(args.url)

    # ---- protocol basics -------------------------------------------------
    try:
        info = c.initialize()
        r.check("initialize handshake", "protocolVersion" in info and "serverInfo" in info, json.dumps(info.get("serverInfo")))
    except Exception as e:  # noqa: BLE001
        r.bad("initialize handshake", str(e))
        print(r.summary() and "" or "")
        sys.exit(1)

    try:
        tools = c.rpc("tools/list")["tools"]
        names = {t["name"] for t in tools}
        expected = {
            "status", "project_new", "project_open", "project_save", "project_info",
            "bin_add", "bin_list", "bin_add_color", "bin_add_title",
            "timeline_list", "track_add",
            "clip_insert", "clip_move", "clip_cut", "clip_resize", "clip_delete",
            "effect_list", "effect_add", "clip_effects", "effect_remove",
            "audio_fade", "clip_volume",
            "composition_add", "composition_list",
            "guide_add", "subtitle_add", "subtitle_list",
            "monitor_seek", "frame_screenshot",
            "render_presets", "render_start", "render_status",
            "undo", "redo", "undo_history", "batch", "capabilities",
        }
        missing = expected - names
        r.check("tools/list carries every documented tool", not missing, f"missing: {missing}" if missing else f"{len(names)} tools")
    except Exception as e:  # noqa: BLE001
        r.bad("tools/list", str(e))

    try:
        status, _headers, body = c._post({"jsonrpc": "2.0", "id": 999999, "method": "status"})
        # a request with no valid method that IS jsonrpc still gets 200 + an error object, not this;
        # this call is just exercising ping instead, which is safe:
        pong = c.rpc("ping")
        r.ok("ping", "ok")
    except Exception as e:  # noqa: BLE001
        r.bad("ping", str(e))

    # ---- 1. create a project ---------------------------------------------
    try:
        info = c.call("project_new")
        r.check("1. project_new", "fps" in info and "width" in info, json.dumps(info))
    except Exception as e:  # noqa: BLE001
        r.bad("1. project_new", str(e))

    try:
        pinfo = c.call("project_info")
        fps = pinfo.get("fps", 25)
        r.check("1. project_info after new", pinfo.get("width", 0) > 0 and fps > 0, json.dumps(pinfo))
    except Exception as e:  # noqa: BLE001
        r.bad("1. project_info after new", str(e))
        fps = 25

    # ---- 2. add the media --------------------------------------------------
    bin_ids = {}
    try:
        added = c.call("bin_add", {"paths": [clip1, clip2, audio], "timeout_ms": 20000})
        ok = added.get("ready") and len(added.get("bin_ids", [])) == 3
        r.check("2. bin_add (3 files, ready)", ok, json.dumps(added))
        if len(added.get("bin_ids", [])) == 3:
            bin_ids["clip1"], bin_ids["clip2"], bin_ids["audio"] = added["bin_ids"]
    except Exception as e:  # noqa: BLE001
        r.bad("2. bin_add", str(e))

    try:
        listing = c.call("bin_list")
        # The timeline itself is a bin clip ("sequence") since Kdenlive 24.
        clips = [cl for cl in listing.get("clips", []) if cl.get("type") != "sequence"]
        r.check("2. bin_list reflects the 3 clips", len(clips) == 3, f"{len(clips)} media clips")
    except Exception as e:  # noqa: BLE001
        r.bad("2. bin_list", str(e))

    # ---- 3. insert both video clips back to back ---------------------------
    video_track = None
    clip1_id = clip2_id = None
    try:
        tl = c.call("timeline_list")
        video_tracks = [t for t in tl["tracks"] if not t["audio"]]
        r.check("3. a video track exists by default", len(video_tracks) >= 1, f"{len(tl['tracks'])} tracks total")
        video_track = video_tracks[0]["id"] if video_tracks else None
    except Exception as e:  # noqa: BLE001
        r.bad("3. timeline_list (tracks)", str(e))

    try:
        first = c.call("clip_insert", {"bin_id": bin_ids["clip1"], "track_id": video_track, "position": 0})
        clip1_id = first["clip_id"]
        r.ok("3. clip_insert clip1 at 0", f"clip_id={clip1_id}")
    except Exception as e:  # noqa: BLE001
        r.bad("3. clip_insert clip1", str(e))

    try:
        tl = c.call("timeline_list")
        row = next(cl for tr in tl["tracks"] if tr["id"] == video_track for cl in tr["clips"] if cl["id"] == clip1_id)
        clip1_duration = row["duration"]
    except Exception as e:  # noqa: BLE001
        r.bad("3. read back clip1 duration", str(e))
        clip1_duration = int(5 * fps)

    try:
        second = c.call("clip_insert", {"bin_id": bin_ids["clip2"], "track_id": video_track, "position": clip1_duration})
        clip2_id = second["clip_id"]
        r.ok("3. clip_insert clip2 right after clip1", f"clip_id={clip2_id}")
    except Exception as e:  # noqa: BLE001
        r.bad("3. clip_insert clip2", str(e))

    # ---- 4. cut one, move a piece, delete a piece ---------------------------
    right_half_id = None
    try:
        cut_pos = clip1_duration // 2
        cut = c.call("clip_cut", {"clip_id": clip1_id, "position": cut_pos})
        right_half_id = cut["right_clip_id"]
        r.check("4. clip_cut splits clip1", cut["left_clip_id"] == clip1_id and right_half_id != clip1_id, json.dumps(cut))
    except Exception as e:  # noqa: BLE001
        r.bad("4. clip_cut", str(e))

    try:
        # move the right half further down the (now empty) track tail, past clip2
        moved = c.call("clip_move", {"clip_id": right_half_id, "track_id": video_track, "position": clip1_duration * 3})
        r.check("4. clip_move relocates the right half", moved["position"] == clip1_duration * 3, json.dumps(moved))
    except Exception as e:  # noqa: BLE001
        r.bad("4. clip_move", str(e))

    try:
        deleted = c.call("clip_delete", {"clip_ids": [right_half_id]})
        r.check("4. clip_delete removes the moved piece", deleted.get("deleted") == 1, json.dumps(deleted))
    except Exception as e:  # noqa: BLE001
        r.bad("4. clip_delete", str(e))

    # ---- 5. add a dissolve composition --------------------------------------
    try:
        comps = c.call("composition_list")
        ids = {x["id"] for x in comps.get("compositions", [])}
        r.check("5. composition_list includes dissolve", "dissolve" in ids, f"{len(ids)} composition types")
    except Exception as e:  # noqa: BLE001
        r.bad("5. composition_list", str(e))

    try:
        comp = c.call(
            "composition_add",
            {"type": "dissolve", "b_track": video_track, "position": max(0, cut_pos - 10), "duration": 20},
        )
        r.check("5. composition_add (dissolve)", "composition_id" in comp, json.dumps(comp))
    except Exception as e:  # noqa: BLE001
        r.bad("5. composition_add", str(e))

    # ---- 6. audio on its own track, with a fade and -6dB --------------------
    audio_track = audio_clip_id = None
    try:
        added_track = c.call("track_add", {"kind": "audio", "name": "Narration"})
        audio_track = added_track["track_id"]
        r.ok("6. track_add (audio)", f"track_id={audio_track}")
    except Exception as e:  # noqa: BLE001
        r.bad("6. track_add", str(e))

    try:
        ins = c.call("clip_insert", {"bin_id": bin_ids["audio"], "track_id": audio_track, "position": 0})
        audio_clip_id = ins["clip_id"]
        r.ok("6. clip_insert audio clip", f"clip_id={audio_clip_id}")
    except Exception as e:  # noqa: BLE001
        r.bad("6. clip_insert (audio)", str(e))

    try:
        fade = c.call("audio_fade", {"clip_id": audio_clip_id, "in_frames": int(fps), "out_frames": int(fps)})
        r.check("6. audio_fade", fade.get("fade_in", 0) > 0 and fade.get("fade_out", 0) > 0, json.dumps(fade))
    except Exception as e:  # noqa: BLE001
        r.bad("6. audio_fade", str(e))

    try:
        vol = c.call("clip_volume", {"clip_id": audio_clip_id, "db": -6})
        r.check("6. clip_volume -6dB", vol.get("db") == -6, json.dumps(vol))
    except Exception as e:  # noqa: BLE001
        r.bad("6. clip_volume", str(e))

    try:
        effects = c.call("clip_effects", {"clip_id": audio_clip_id})
        ids = {e.get("effect_id") for e in effects.get("effects", [])}
        r.check("6. clip_effects shows fadein/fadeout/volume", {"fadein", "fadeout", "volume"} <= ids, json.dumps(effects))
    except Exception as e:  # noqa: BLE001
        r.bad("6. clip_effects", str(e))

    # ---- 7. a title card and a subtitle --------------------------------------
    title_bin_id = None
    try:
        title = c.call("bin_add_title", {"text": "kdenliveAI", "duration": int(2 * fps)})
        title_bin_id = title["bin_id"]
        r.ok("7. bin_add_title", f"bin_id={title_bin_id}")
    except Exception as e:  # noqa: BLE001
        r.bad("7. bin_add_title", str(e))

    try:
        c.call("clip_insert", {"bin_id": title_bin_id, "track_id": video_track, "position": clip1_duration * 4})
        r.ok("7. clip_insert title clip", "")
    except Exception as e:  # noqa: BLE001
        r.bad("7. clip_insert (title)", str(e))

    try:
        sub = c.call("subtitle_add", {"start": 0, "end": int(fps), "text": "Hello from the MCP server"})
        r.check("7. subtitle_add", sub.get("start") == 0, json.dumps(sub))
    except Exception as e:  # noqa: BLE001
        r.bad("7. subtitle_add", str(e))

    try:
        subs = c.call("subtitle_list")
        r.check("7. subtitle_list shows it", len(subs.get("subtitles", [])) >= 1, json.dumps(subs))
    except Exception as e:  # noqa: BLE001
        r.bad("7. subtitle_list", str(e))

    # ---- 8. frame_screenshot at 3 points --------------------------------------
    png_paths = []
    try:
        tl = c.call("timeline_list")
        total_duration = max((cl["position"] + cl["duration"] for tr in tl["tracks"] for cl in tr["clips"]), default=int(fps))
    except Exception:  # noqa: BLE001
        total_duration = int(5 * fps)

    for i, frac in enumerate((0.1, 0.5, 0.9)):
        pos = int(total_duration * frac)
        name = f"e2e_frame_{i}_{pos}.png"
        path = out / name
        try:
            shot = c.call("frame_screenshot", {"position": pos})
            b64 = shot.get("_image_base64")
            ok = bool(b64)
            if ok:
                path.write_bytes(base64.b64decode(b64))
                ok = path.exists() and path.stat().st_size > 0
            r.check(f"8. frame_screenshot at frame {pos}", ok, str(path))
            if ok:
                png_paths.append(str(path))
        except Exception as e:  # noqa: BLE001
            r.bad(f"8. frame_screenshot at frame {pos}", str(e))

    # ---- 9. render to mp4, wait for completion --------------------------------
    render_ok = False
    try:
        presets = c.call("render_presets")
        r.check("9. render_presets non-empty", len(presets.get("presets", [])) > 0, f"{len(presets.get('presets', []))} presets")
    except Exception as e:  # noqa: BLE001
        r.bad("9. render_presets", str(e))

    job_id = None
    try:
        started = c.call("render_start", {"output_path": render_path, "preset": "MP4-H264/AAC"})
        job_id = started.get("job")
        r.check("9. render_start", bool(job_id), json.dumps(started))
    except Exception as e:  # noqa: BLE001
        r.bad("9. render_start", str(e))

    if job_id:
        deadline = time.time() + 180
        status = {}
        while time.time() < deadline:
            try:
                status = c.call("render_status", {"job": job_id})
            except Exception as e:  # noqa: BLE001
                r.bad("9. render_status", str(e))
                break
            if status.get("done"):
                break
            time.sleep(2)
        render_ok = status.get("done") and status.get("success")
        r.check("9. render completes successfully", render_ok, json.dumps(status))

    # ---- 10. ffprobe the output -------------------------------------------
    if render_ok:
        try:
            out_json = subprocess.run(
                [args.ffprobe, "-v", "error", "-print_format", "json", "-show_format", "-show_streams", render_path],
                capture_output=True, text=True, timeout=30, check=True,
            ).stdout
            probe = json.loads(out_json)
            duration = float(probe.get("format", {}).get("duration", 0))
            kinds = {s["codec_type"] for s in probe.get("streams", [])}
            print("ffprobe:", json.dumps({"duration": duration, "streams": sorted(kinds)}))
            r.check("10. rendered file has video+audio streams", {"video", "audio"} <= kinds, sorted(kinds))
            r.check("10. rendered file has a plausible duration", duration > 1.0, f"{duration}s")
        except Exception as e:  # noqa: BLE001
            r.bad("10. ffprobe", str(e))

        # A stream existing is not sound being right. The narration (220 Hz,
        # 0-10 s, 1 s fades) must hold one level mid-clip and drop only in
        # its last second. A fade-out pinned to the clip's start instead
        # fades it the whole way down (the 2026-10-01 bug: 3.5 s and 7 s
        # differed by ~6 dB).
        try:
            l_early = band_level(args.ffmpeg, render_path, 3.5, 220)
            l_late = band_level(args.ffmpeg, render_path, 7.0, 220)
            l_tail = band_level(args.ffmpeg, render_path, 9.6, 220)
            print("narration 220 Hz dB:", json.dumps({"3.5s": l_early, "7s": l_late, "9.6s": l_tail}))
            r.check("10. narration level steady mid-clip", abs(l_early - l_late) < 2.0, f"{l_early} vs {l_late} dB")
            r.check("10. narration fades out at its end", l_tail < l_late - 6.0, f"{l_tail} vs {l_late} dB")
        except Exception as e:  # noqa: BLE001
            r.bad("10. narration level", str(e))
    else:
        r.bad("10. ffprobe", "skipped: render did not complete")

    # ---- 11. undo twice, check timeline_list changed back ----------------
    try:
        before = c.call("timeline_list")
        before_clip_count = sum(len(t["clips"]) for t in before["tracks"])
        c.call("undo")
        c.call("undo")
        after = c.call("timeline_list")
        after_clip_count = sum(len(t["clips"]) for t in after["tracks"])
        r.check("11. undo x2 changes the timeline", after_clip_count != before_clip_count,
                f"{before_clip_count} -> {after_clip_count} clips")
        # put it back so save/reopen below sees the full assembly
        c.call("redo")
        c.call("redo")
    except Exception as e:  # noqa: BLE001
        r.bad("11. undo/redo", str(e))

    try:
        hist = c.call("undo_history")
        r.check("11. undo_history reports the stack", hist.get("count", 0) > 0, json.dumps({"count": hist.get("count")}))
    except Exception as e:  # noqa: BLE001
        r.bad("11. undo_history", str(e))

    # ---- 12. save, reopen, check the timeline survived --------------------
    try:
        before_save = c.call("timeline_list")
        before_ids = sorted(cl["bin_id"] for tr in before_save["tracks"] for cl in tr["clips"])
        saved = c.call("project_save", {"path": project_path})
        r.check("12. project_save", saved.get("url", "").endswith("e2e_project.kdenlive"), json.dumps(saved))
    except Exception as e:  # noqa: BLE001
        r.bad("12. project_save", str(e))
        before_ids = None

    try:
        c.call("project_new")  # throw away the in-memory state first
        reopened = c.call("project_open", {"path": project_path})
        r.check("12. project_open", reopened.get("url", "").endswith("e2e_project.kdenlive"), json.dumps(reopened))
    except Exception as e:  # noqa: BLE001
        r.bad("12. project_open", str(e))

    try:
        after_reopen = c.call("timeline_list")
        after_ids = sorted(cl["bin_id"] for tr in after_reopen["tracks"] for cl in tr["clips"])
        r.check("12. timeline survived save/reopen", before_ids is not None and after_ids == before_ids,
                f"before={before_ids} after={after_ids}")
    except Exception as e:  # noqa: BLE001
        r.bad("12. timeline_list after reopen", str(e))

    # ---- error cases --------------------------------------------------------
    try:
        c.call("clip_move", {"clip_id": 999999999, "track_id": video_track or 0, "position": 0})
        r.bad("error: bad clip id", "expected a tool error, got success")
    except ToolError:
        r.ok("error: bad clip id reports isError", "")
    except Exception as e:  # noqa: BLE001
        r.bad("error: bad clip id", f"unexpected exception: {e}")

    try:
        tl = c.call("timeline_list")
        row = next((cl for tr in tl["tracks"] if tr["id"] == video_track for cl in tr["clips"]), None)
        if row:
            c.call("clip_insert", {"bin_id": bin_ids.get("clip1", ""), "track_id": video_track, "position": row["position"]})
            r.bad("error: overlapping position", "expected a tool error, got success")
        else:
            r.bad("error: overlapping position", "no clip left on the video track to overlap")
    except ToolError:
        r.ok("error: overlapping position reports isError", "")
    except Exception as e:  # noqa: BLE001
        r.bad("error: overlapping position", f"unexpected exception: {e}")

    try:
        status, _headers, body = c.raw_post(
            json.dumps({"jsonrpc": "2.0", "id": 1, "method": "ping"}).encode(),
            headers={"Origin": "http://evil.example.com"},
        )
        r.check("error: non-loopback Origin -> 403", status == 403, f"status={status} body={body[:80]!r}")
    except Exception as e:  # noqa: BLE001
        r.bad("error: non-loopback Origin", str(e))

    try:
        status, headers, _body = c.raw_get("/mcp")
        r.check("error: GET /mcp -> 405", status == 405, f"status={status} allow={headers.get('Allow')}")
    except Exception as e:  # noqa: BLE001
        r.bad("error: GET /mcp", str(e))

    ok = r.summary()
    if png_paths:
        print("Screenshots: " + ", ".join(png_paths))
    if render_ok:
        print("Render: " + render_path)
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
