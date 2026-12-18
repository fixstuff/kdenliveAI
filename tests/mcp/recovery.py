#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
# SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)
"""
Crash-recovery and missing-media test of the Kdenlive MCP server: no Kdenlive
prompt may stall the command channel, and looking for an autosave must never
remove one.

Several INSTANCES share one private profile, as after a real crash: one is
killed with -9 while its autosave is live, and the next ones must report that
autosave instead of opening Kdenlive's "recover?" box, and leave it on disk
byte for byte until asked to recover it.

Run through run_recovery.sh, which supplies the headless environment (private
D-Bus, Xvfb, private XDG dirs, autosave every 2 s). Python stdlib only.

Exit code 0 iff every check passed.
"""
import argparse
import hashlib
import os
import shutil
import signal
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from e2e import Client, Report, ToolError, expect_error  # noqa: E402


class Instance:
    """One Kdenlive process on its own MCP port and its own TMPDIR (Kdenlive's
    startup lock lives in QDir::temp(); a shared one would make every second
    instance think the first had crashed)."""

    def __init__(self, prefix, work, name, port, args=(), crashed_last_start=False):
        self.name = name
        self.port = port
        tmp = work / f"tmp-{name}"
        tmp.mkdir(parents=True, exist_ok=True)
        if crashed_last_start:
            # The marker Kdenlive leaves while it runs; finding it at startup
            # means the last start crashed (Core::build).
            (tmp / "kdenlivelock").write_bytes(b"")
        env = dict(os.environ, TMPDIR=str(tmp))
        self.log = work / f"kdenlive-{name}.log"
        self.proc = subprocess.Popen([str(prefix / "bin" / "kdenlive"), f"--mcp-port={port}", *args], env=env,
                                     stdout=open(self.log, "wb"), stderr=subprocess.STDOUT)
        self.client = Client(f"http://127.0.0.1:{port}/mcp")

    def wait_ready(self, timeout=120):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.proc.poll() is not None:
                return False
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{self.port}/health", timeout=2):
                    self.client.initialize()
                    return True
            except Exception:  # noqa: BLE001
                time.sleep(0.5)
        return False

    def kill(self):
        """kill -9: what a crash looks like. Its autosave stays behind, orphaned."""
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGKILL)
            self.proc.wait()


def stale_dir():
    return Path(os.environ["XDG_DATA_HOME"]) / "stalefiles" / "kdenlive"


def stale_snapshot():
    """Every autosave file (not its .lock): name -> (size, mtime_ns, sha256)."""
    snap = {}
    d = stale_dir()
    if d.is_dir():
        for f in d.iterdir():
            if f.is_file() and not f.name.endswith(".lock"):
                st = f.stat()
                snap[f.name] = (st.st_size, st.st_mtime_ns, hashlib.sha256(f.read_bytes()).hexdigest())
    return snap


def wait_new_stale(before, timeout=30, newer_than=0.0):
    """Wait for an autosave file that is new or changed since `before` and newer
    than `newer_than`; returns its name or None."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        now = stale_snapshot()
        for name, sig in now.items():
            if before.get(name) != sig and sig[1] / 1e9 > newer_than and sig[0] > 0:
                # let the write settle: same signature twice
                time.sleep(0.5)
                if stale_snapshot().get(name) == sig:
                    return name
        time.sleep(0.5)
    return None


def video_track(c):
    return next(t["id"] for t in c.call("timeline_list")["tracks"] if not t["audio"])


def bin_names(c):
    return [cl.get("name") for cl in c.call("bin_list")["clips"] if cl.get("type") != "sequence"]


MARKER = "after-save-marker"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--prefix", default=str(Path.home() / ".local/kdenliveAI"))
    ap.add_argument("--work", required=True)
    ap.add_argument("--media-dir", required=True)
    args = ap.parse_args()
    prefix = Path(args.prefix)
    work = Path(args.work)
    media = Path(args.media_dir)
    out = work / "out"
    out.mkdir(parents=True, exist_ok=True)
    project = out / "recover_me.kdenlive"
    missing_project = out / "missing_media.kdenlive"
    doomed = media / "doomed.mp4"
    shutil.copy(media / "clip1.mp4", doomed)
    late = media / "late.mp4"  # added after the save, so only the autosave has it
    shutil.copy(media / "clip2.mp4", late)
    too_new = out / "too_new.kdenlive"

    r = Report()
    instances = []

    def start(name, port):
        inst = Instance(prefix, work, name, port)
        instances.append(inst)
        ok = inst.wait_ready()
        r.check(f"{name}: instance up", ok, f"log {inst.log}")
        if not ok:
            raise SystemExit(finish())
        return inst

    def finish():
        for inst in instances:
            inst.kill()
        return 0 if r.summary() else 1

    # ---- A: a saved project with an unsaved edit, then a crash ----------------
    a = start("A", 8411)
    c = a.client
    try:
        c.call("project_new")
        # save first, so no autosave of the untitled project is ever left behind
        c.call("project_save", {"path": str(project)})
        clip = c.call("bin_add", {"paths": [str(media / "clip1.mp4")], "timeout_ms": 20000})["bin_ids"][0]
        c.call("clip_insert", {"bin_id": clip, "track_id": video_track(c), "position": 0})
        c.call("project_save", {})
        saved_at = project.stat().st_mtime
        before = stale_snapshot()
        c.call("bin_add_color", {"color": "#ff0000", "duration": 25, "name": MARKER})
        c.call("bin_add", {"paths": [str(late)], "timeout_ms": 20000})
        p_stale = wait_new_stale(before, newer_than=saved_at)
        r.check("A: an edit after the save leaves an autosave newer than the file", p_stale is not None,
                str(p_stale))
    except (ToolError, Exception) as e:  # noqa: BLE001
        r.bad("A: build the project", str(e))
        return finish()
    a.kill()
    late.unlink()
    after_crash = stale_snapshot()
    r.check("A: the crash leaves exactly that one autosave", list(after_crash) == [p_stale], str(list(after_crash)))

    # ---- B and Y start after the crash; neither has anything to prompt about --
    b = start("B", 8412)
    y = start("Y", 8413)
    c = b.client
    try:
        st = c.call("status")
        r.ok("B: no startup prompt (status answers)", str(st)[:80])
    except ToolError as e:
        r.bad("B: no startup prompt (status answers)", e.text)
    url_before = c.call("project_info").get("url")

    # 1. no decision: refused, named, nothing touched
    err = expect_error(r, "B: project_open with a newer autosave is refused", lambda: c.call(
        "project_open", {"path": str(project), "discard_changes": True}), "autosave")
    r.check("B: the refusal names the autosave file", err is not None and p_stale in err, (err or "")[:200])
    r.check("B: the refusal opened nothing", c.call("project_info").get("url") == url_before)
    r.check("B: the refusal left the autosave byte for byte", stale_snapshot() == after_crash)
    expect_error(r, "B: autosave must be recover or ignore", lambda: c.call(
        "project_open", {"path": str(project), "discard_changes": True, "autosave": "yes"}), "recover")
    r.check("B: a bad choice left the autosave", stale_snapshot() == after_crash)

    # 2. ignore: the saved file opens, the autosave stays for a person
    try:
        res = c.call("project_open", {"path": str(project), "discard_changes": True, "autosave": "ignore"})
        r.check("B: ignore opens the saved file", res.get("url") == str(project), str(res)[:200])
        r.check("B: ignore reports the autosave it left", any(p_stale in f for f in res.get("autosave_files", [])),
                str(res.get("autosave_files")))
        r.check("B: ignore shows the saved state (no marker)", MARKER not in bin_names(c), str(bin_names(c)))
        r.check("B: ignore left the autosave byte for byte", stale_snapshot() == after_crash)
    except ToolError as e:
        r.bad("B: ignore opens the saved file", e.text)

    # opening the project already open reloads it: discard_changes really discards
    try:
        c.call("bin_add_color", {"color": "#ffff00", "duration": 25, "name": "dirty-edit"})
        c.call("project_open", {"path": str(project), "discard_changes": True, "autosave": "ignore"})
        r.check("B: project_open of the open project drops its unsaved edit", "dirty-edit" not in bin_names(c),
                str(bin_names(c)))
        r.check("B: ... and is not left marked modified", c.call("project_info").get("modified") is False)
        r.check("B: ... and the crash's autosave is still there", stale_snapshot() == after_crash)
    except ToolError as e:
        r.bad("B: project_open of the open project drops its unsaved edit", e.text)

    # 3. recover: the autosave's state comes back (P is the open project here).
    # The autosave, not the saved file, references late.mp4, which is gone:
    # the missing-media check must look at the file recover really opens.
    info_before = c.call("project_info")
    err = expect_error(r, "B: recover checks the autosave's media, not the saved file's", lambda: c.call(
        "project_open", {"path": str(project), "discard_changes": True, "autosave": "recover"}), "missing")
    r.check("B: ... and names the media only the autosave has", err is not None and "late.mp4" in err, (err or "")[:200])
    r.check("B: ... and changed nothing", c.call("project_info") == info_before)
    r.check("B: ... and left the autosave byte for byte", stale_snapshot() == after_crash)
    try:
        res = c.call("project_open", {"path": str(project), "discard_changes": True, "autosave": "recover",
                                      "missing_media": "placeholder"})
        r.check("B: recover opens the project", res.get("url") == str(project), str(res)[:200])
        r.check("B: recover brings back the unsaved edit", MARKER in bin_names(c), str(bin_names(c)))
    except ToolError as e:
        r.bad("B: recover opens the project", e.text)
    # B now holds that autosave itself: there is nothing left to recover, and
    # saying "recover" must not quietly open the saved file instead.
    info_before = c.call("project_info")
    expect_error(r, "B: recover with no autosave to recover is refused", lambda: c.call(
        "project_open", {"path": str(project), "discard_changes": True, "autosave": "recover",
                         "missing_media": "placeholder"}), "no autosave")
    r.check("B: ... and changed nothing", c.call("project_info") == info_before)

    # ---- a prompt nobody anticipated is answered Cancel, never left waiting --
    text = project.read_text()
    marker = '<property name="kdenlive:docproperties.version">'
    if marker in text:
        start = text.index(marker) + len(marker)
        too_new.write_text(text[:start] + "99" + text[text.index("<", start):])
        t0 = time.time()
        err = expect_error(r, "B: a document too new for this Kdenlive is refused, not left on its error box", lambda: c.call(
            "project_open", {"path": str(too_new), "discard_changes": True, "autosave": "ignore"}), "answered cancel")
        r.check("B: ... quoting the box Kdenlive showed", err is not None and "unsupported" in err.lower(), (err or "")[:200])
        r.check("B: ... promptly", time.time() - t0 < 30, f"{time.time() - t0:.1f}s")
        try:
            c.call("project_info")
            r.ok("B: ... and no dialog is left up")
        except ToolError as e:
            r.bad("B: ... and no dialog is left up", e.text)
    else:
        r.bad("B: a document too new", "no docproperties.version in the saved project")

    # ---- missing media ------------------------------------------------------
    try:
        c.call("project_new", {"discard_changes": True, "autosave": "ignore"})
        clip = c.call("bin_add", {"paths": [str(doomed)], "timeout_ms": 20000})["bin_ids"][0]
        c.call("clip_insert", {"bin_id": clip, "track_id": video_track(c), "position": 0})
        c.call("project_save", {"path": str(missing_project)})
        c.call("project_open", {"path": str(project), "discard_changes": True, "autosave": "ignore"})
        doomed.unlink()
        info_before = c.call("project_info")
        err = expect_error(r, "B: missing media is refused", lambda: c.call(
            "project_open", {"path": str(missing_project), "discard_changes": True, "autosave": "ignore"}), "missing")
        r.check("B: the refusal names the missing file", err is not None and "doomed.mp4" in err, (err or "")[:200])
        r.check("B: the refusal changed nothing", c.call("project_info") == info_before)
        expect_error(r, "B: missing_media must be placeholder", lambda: c.call(
            "project_open", {"path": str(missing_project), "discard_changes": True, "autosave": "ignore",
                             "missing_media": "skip"}), "placeholder")
        res = c.call("project_open", {"path": str(missing_project), "discard_changes": True, "autosave": "ignore",
                                      "missing_media": "placeholder"})
        r.check("B: placeholder opens it", res.get("url") == str(missing_project), str(res)[:200])
        clips = [cl for t in c.call("timeline_list")["tracks"] for cl in t["clips"]]
        r.check("B: the clip is still on the timeline, as a placeholder", len(clips) >= 1, str(clips)[:200])
    except ToolError as e:
        r.bad("B: missing media", e.text)

    # ---- an instance's OWN live autosave is not an orphan ---------------------
    try:
        c.call("project_new", {"discard_changes": True, "autosave": "ignore"})
        before = stale_snapshot()
        c.call("bin_add_color", {"color": "#00ff00", "duration": 25, "name": "untitled-edit"})
        own = wait_new_stale(before)
        r.check("B: an edit to the unsaved project makes B's own autosave", own is not None, str(own))
        res = c.call("project_new", {"discard_changes": True})
        r.check("B: project_new is not refused over B's own live autosave", "autosave_files" not in res, str(res)[:200])
        before = stale_snapshot()
        c.call("bin_add_color", {"color": "#0000ff", "duration": 25, "name": "untitled-edit-2"})
        untitled_stale = wait_new_stale(before)
        r.check("B: and again, for the crash", untitled_stale is not None, str(untitled_stale))
    except ToolError as e:
        r.bad("B: own autosave", e.text)
        untitled_stale = None
    b.kill()
    after_b = stale_snapshot()

    # ---- Y was already running when B crashed: project_new must ask ----------
    c = y.client
    err = expect_error(r, "Y: project_new over an orphaned untitled autosave is refused",
                       lambda: c.call("project_new"), "autosave")
    r.check("Y: the refusal left the autosave byte for byte", stale_snapshot() == after_b)
    expect_error(r, "Y: project_new does not offer recover", lambda: c.call("project_new", {"autosave": "recover"}),
                 "ignore")
    try:
        res = c.call("project_new", {"autosave": "ignore"})
        r.check("Y: ignore makes the new project", "fps" in res, str(res)[:200])
        r.check("Y: ignore reports the autosave it left", bool(res.get("autosave_files")), str(res.get("autosave_files")))
        r.check("Y: the new project is empty", bin_names(c) == [], str(bin_names(c)))
        r.check("Y: ignore left the autosave byte for byte", stale_snapshot() == after_b)
    except ToolError as e:
        r.bad("Y: ignore makes the new project", e.text)
    y.kill()

    # ---- E starts with that orphan: Kdenlive's own startup prompt is up ------
    if untitled_stale:
        e = Instance(prefix, work, "E", 8414)
        instances.append(e)
        r.check("E: the server answers while the startup prompt waits", e.wait_ready(), f"log {e.log}")
        expect_error(r, "E: a tool call is refused and names the dialog",
                     lambda: e.client.call("project_info"), "dialog")
        r.check("E: the prompt still holds the autosave", untitled_stale in stale_snapshot())
        e.kill()

        # ---- U: the same start, launched --unattended, after a crash -----------
        # No startup question at all: not the autosave recovery prompt E
        # showed, not the crashed-on-last-start one. The autosave stays put
        # for the project tools to report.
        before_u = stale_snapshot()
        u = Instance(prefix, work, "U", 8415, args=("--unattended",), crashed_last_start=True)
        instances.append(u)
        r.check("U: --unattended starts and serves", u.wait_ready(), f"log {u.log}")
        try:
            info = u.client.call("project_info")
            r.check("U: tools answer at once (no startup dialog)", "fps" in info, str(info)[:160])
        except ToolError as ex:
            r.bad("U: tools answer at once (no startup dialog)", ex.text)
        r.check("U: the crash was noticed and not asked about", "crashed on last startup; --unattended" in u.log.read_text(errors="replace"))
        r.check("U: the autosave is left byte for byte", stale_snapshot() == before_u)
        expect_error(r, "U: project_new still reports the orphaned autosave", lambda: u.client.call("project_new"), "autosave")
        u.kill()

    return finish()


if __name__ == "__main__":
    sys.exit(main())
