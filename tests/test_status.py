#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Łukasz Huńczak
# SPDX-License-Identifier: LGPL-2.1-or-later
"""pipeline-monitor status: against a running program (the serve example
with the tracer) and against a recording.

Usage: test_status.py SERVE TOOL
"""

import base64
import hashlib
import http.server
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time

# A Windows console cannot print every character the output has.
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.stderr.reconfigure(encoding="utf-8", errors="replace")


# The last status command, its exit code and stderr: shown with a failure.
last = None


def status(tool, *args):
    global last
    r = subprocess.run([tool, "status", *args], capture_output=True,
                       timeout=60)
    # Windows ends lines with \r\n.
    out, err = (r.stdout.decode("utf-8").replace("\r\n", "\n"),
                r.stderr.decode("utf-8").replace("\r\n", "\n"))
    last = (args, r.returncode, err)
    return r.returncode, out, err


def start(serve, pipeline, options=""):
    env = dict(os.environ, GST_TRACERS=f"pipeline-monitor(port=0{options})")
    proc = subprocess.Popen([serve, pipeline], env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                            text=True)
    found = {}

    def read():
        for line in proc.stderr:
            m = re.match(r"pipeline-monitor: (http://\S+)", line)
            if m and "url" not in found:
                found["url"] = m.group(1)

    threading.Thread(target=read, daemon=True).start()
    end = time.time() + 60
    while "url" not in found and time.time() < end:
        time.sleep(0.05)
    assert "url" in found, "the program did not report its address"
    return proc, found["url"]


def check(condition, what, output):
    if not condition:
        print(f"FAILED: {what}\n--- output ---\n{output}")
        if last is not None:
            args, code, err = last
            print(f"--- last: status {' '.join(args)} ---\n"
                  f"exit {code}\n--- its stderr ---\n{err}")
        sys.exit(1)


def live(serve, tool):
    proc, url = start(serve, "videotestsrc is-live=true ! "
                      "queue name=q max-size-buffers=2 ! fakesink sync=true")
    try:
        # The first performance sample comes a second in.
        end = time.time() + 20
        while True:
            code, out, err = status(tool, "--url", url)
            if "PLAYING" in out and "Process: CPU" in out or \
                    time.time() > end:
                break
            time.sleep(0.25)
        check(code == 0, f"exit 0, not {code} ({err})", out)
        for text in ("PLAYING", "live", "elements", "Process: CPU",
                     "Problems: none found", "Log: no errors or warnings"):
            check(text in out, f"summary has {text!r}", out)

        code, out, _ = status(tool, "--url", url, "--for", "1")
        check(code == 0 and "followed for 1.0 s" in out and
              "Problems: none found during the 1.0 s" in out,
              "--for on a quiet program", out)

        code, out, _ = status(tool, "--url", url, "--element", "q")
        check(code == 0, "--element exits 0", out)
        for text in ("(queue, GstQueue) PLAYING", "src -> ",
                     "buffers ", " / 2,", "max-size-buffers = 2"):
            check(text in out, f"--element has {text!r}", out)

        code, out, _ = status(tool, "--url", url, "--element", "nothing")
        check(code == 2, "an unknown element exits 2", out)

        code, out, _ = status(tool, "--url", url, "--graph")
        check(re.search(r"^  q \(queue\) PLAYING$", out, re.M), "--graph "
              "lists q", out)
        check("video/x-raw" in out, "--graph shows caps", out)

        code, out, _ = status(tool, "--url", url, "--json")
        types = [json.loads(line)["type"] for line in out.splitlines()]
        check(types == ["hello", "graph", "levels", "findings",
                        "performance", "log"], f"--json types {types}", out)
    finally:
        proc.terminate()
        proc.wait()

    code, out, err = status(tool, "--url", url)
    check(code == 3, f"nothing at the address exits 3, not {code}", err)


# --pad with --events: what was on the pad already, then what passed it
# while followed, oldest first; JSON as the plugin sends it.
def events(serve, tool):
    proc, url = start(serve, "videotestsrc is-live=true ! video/x-raw,"
                      "width=64,height=48 ! identity name=ev ! "
                      "fakesink sync=true")
    try:
        code, out, err = status(tool, "--url", url, "--pad", "ev:src",
                                "--events", "--for", "1.5")
        check(code == 0, f"--events exits 0, not {code} ({err})", out)
        for text in ("pipeline0/ev:src, watched\n", "Events and queries:\n",
                     "  before     ↓ stream-start: ",
                     "  before     ↓ caps: video/x-raw, ",
                     "width=64, height=48",
                     "  before     ↓ segment: time, 0 ns – ∞\n"):
            check(text in out, f"--events has {text!r}", out)
        code, out, _ = status(tool, "--url", url, "--pad", "ev:src",
                              "--events", "--for", "1", "--json")
        message = json.loads(out.splitlines()[-1])
        check(message["type"] == "pad-events" and any(
            e["type"] == "caps" and e.get("sticky")
            for e in message["pads"][0]["entries"]), "--events --json", out)
        code, _, err = status(tool, "--url", url, "--events")
        check(code == 2, f"--events without --pad is refused ({code})", err)
    finally:
        proc.terminate()
        proc.wait()


def pads(serve, tool):
    proc, url = start(serve,
                      "audiotestsrc is-live=true volume=0.5 ! audio/x-raw,"
                      "format=S16LE,channels=2 ! identity name=st ! "
                      "fakesink sync=true "
                      "audiotestsrc is-live=true wave=silence ! audio/x-raw,"
                      "format=F32LE,channels=6,channel-mask=(bitmask)0x3f ! "
                      "identity name=six ! fakesink sync=true "
                      "videotestsrc is-live=true ! timecodestamper ! "
                      "identity name=vid ! "
                      "fakesink sync=true")
    try:
        end = time.time() + 20
        while True:
            code, out, err = status(tool, "--url", url, "--pad", "st:src",
                                    "--for", "2.5")
            if "Audio:" in out or time.time() > end:
                break
            time.sleep(0.25)
        check(code == 0, f"--pad exits 0, not {code} ({err})", out)
        for text in ("pipeline0/st:src, watched for 2.5 s",
                     "src -> fakesink0:sink", "Flow: ", " buffers/s",
                     "Last buffer: PTS ",
                     "Audio: S16LE, 44.1 kHz, 2 channels\n",
                     "  FL   peak -6.0 dBFS, RMS -9.0 dBFS, clipped 0\n",
                     "  FR   peak -6.0 dBFS, RMS -9.0 dBFS, clipped 0\n"):
            check(text in out, f"--pad has {text!r}", out)

        code, out, _ = status(tool, "--url", url, "--pad",
                              "pipeline0/six:src", "--for", "2.5")
        # Every channel is measured (since 0.22): no "(FL FR measured)".
        for text in ("Audio: F32LE, 44.1 kHz, 6 channels\n",
                     "  FL   no signal, clipped 0, silent for ",
                     "  RR   no signal, clipped 0, silent for ",
                     "(digital silence: every sample 0)"):
            check(text in out, f"--pad of 5.1 has {text!r}", out)

        code, out, _ = status(tool, "--url", url, "--pad", "vid:src",
                              "--for", "2.5")
        check(code == 0 and "Flow: " in out and "Audio" not in out,
              "a video pad has flow and no audio", out)
        check(re.search(r"^Picture: 320x240 \S+; brightness avg \d+ %, max "
                        r"\d+ %; changing$", out, re.M),
              "a video pad has picture facts", out)
        check(re.search(r"^Metadata:\n  timecode      \d\d:\d\d:\d\d:\d\d, "
                        r"rate 30, drop_frame no  \(in every buffer\)$", out,
                        re.M), "a video pad has its timecodes", out)
        check("Metadata" not in status(tool, "--url", url, "--pad", "st:src",
                                       "--for", "1")[1],
              "an audio pad without metadata has none", out)

        code, out, _ = status(tool, "--url", url, "--pad", "st:src", "--json",
                              "--for", "2.5")
        lines = [json.loads(line) for line in out.splitlines()]
        check([m["type"] for m in lines] == ["pads", "audio"],
              "--pad --json: pads and audio", out)
        audio = lines[1]["audio"][0]
        check(len(audio["levels"][0]["peak"]) >= 5,
              "--pad --json merges the windows", out)

        code, _, err = status(tool, "--url", url, "--pad", "nothing:src")
        check(code == 2 and "no pad nothing:src" in err,
              "an unknown pad exits 2", err)
        code, _, err = status(tool, "--url", url, "--pad", "st:src",
                              "--graph")
        check(code == 2, "--pad with --graph is wrong use", err)

        # Without --for: the last second, each second, until stopped.
        w = subprocess.Popen([tool, "status", "--url", url, "--pad",
                              "st:src"], stdout=subprocess.PIPE)
        time.sleep(3.5)
        w.terminate()
        out = w.communicate(timeout=10)[0].decode("utf-8")
        check(out.count("pipeline0/st:src, the last second") >= 2 and
              out.count("  FL   peak -6.0 dBFS") >= 2,
              "--pad prints each second until stopped", out)
    finally:
        proc.terminate()
        proc.wait()


def recording(tool, folder):
    started = 1_000_000_000_000_000

    def at(s):
        return started + int(s * 1_000_000)

    graph = {"type": "graph", "protocol": 1, "time": at(0.1), "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [{
                     "id": 2, "name": "src", "path": "p/src",
                     "factory": "videotestsrc", "type": "GstVideoTestSrc",
                     "bin": False, "state": "PLAYING", "pads": [{
                         "id": 3, "name": "src", "path": "p/src:src",
                         "direction": "src", "presence": "always",
                         "caps": "audio/x-raw, format=(string)S16LE"}],
                     "children": []}]}]}
    error = {"id": "flow:p/src:src", "severity": "error", "element": 2,
             "path": "p/src", "text": "Data stopped at p/src:src: "
             "not-negotiated", "hint": "The formats did not match."}
    lines = [
        {"format": "pipeline-monitor-recording", "version": 1,
         "protocol": 1, "kind": "recording", "started": started,
         "hello": {"version": "0.13.0", "gstreamer": "1.28.0",
                   "program": "player", "pid": 7}},
        graph,
        {"type": "findings", "protocol": 1, "time": at(0.2),
         "findings": []},
        {"type": "pads", "protocol": 1, "time": at(0.5), "pads": [{
            "pad": 3, "pad_path": "p/src:src", "buffers": 20,
            "bytes": 80000, "lists": 0, "list_buffers": 0,
            "last": {"pts": 480000000, "dts": None, "duration": 23000000,
                     "running_time": 480000000, "delay": 2000000,
                     "size": 4000, "offset": None, "offset_end": None,
                     "flags": [], "age": 1000000},
            "segment": None,
            "window": {"seconds": 0.5, "buffers_per_s": 40.0,
                       "bytes_per_s": 160000.0, "gap_min": 20000000,
                       "gap_avg": 25000000, "gap_max": 30000000},
            "events": {"segment": 0, "flush": 0, "eos": 0, "caps": 0,
                       "gap": 0}}]},
        {"type": "metadata", "protocol": 1, "time": at(0.5), "metadata": [{
            "pad": 3, "pad_path": "p/src:src", "items": [{
                "kind": "net-address", "count": 20, "recent": 5,
                "recent_of": 5, "seen_ago": 1000000,
                "fields": {"from": "10.0.0.7:5004"}}]}]},
        {"type": "findings", "protocol": 1, "time": at(1),
         "findings": [error]},
        {"type": "log", "protocol": 1, "time": at(1), "entries": [
            {"id": 1, "level": "error", "source": "message", "element": 2,
             "path": "p/src", "text": "Internal data stream error.",
             "debug": "basesrc.c(1): loop (): /p/src:\nstreaming stopped, "
             "reason not-negotiated (-4)", "count": 1, "first": at(1),
             "last": at(1)}]},
        {"type": "graph", "protocol": 1, "time": at(1.5), "links": [],
         "threads": [], "pipelines": []},
        {"type": "end", "protocol": 1, "time": at(2), "reason": "stopped"},
    ]
    path = os.path.join(folder, "player.jsonl")
    with open(path, "w") as f:
        for line in lines:
            f.write(json.dumps(line) + "\n")

    code, out, _ = status(tool, path)
    check(code == 1, f"an error exits 1, not {code}", out)
    for text in ("of player (pid 7)", "at 0:00:02.000 of 0:00:02.000",
                 "ended: stopped", "as last seen, at 0:00:00.100",
                 "p  PLAYING", "1 element\n", "error    Data stopped at "
                 "p/src:src: not-negotiated", "The formats did not match.",
                 "Log: 1 error, 0 warnings",
                 "streaming stopped, reason not-negotiated (-4)"):
        check(text in out, f"the recording's summary has {text!r}", out)

    for ignore, shown in (("flow", False), ("flow:src", False),
                          ("flow:p/src", False), ("flow:rc", True),
                          ("stalled+flow:other", True)):
        out = status(tool, path, "--ignore", ignore)[1]
        check(("Data stopped at" in out) == shown,
              f"--ignore {ignore} {'keeps' if shown else 'leaves out'} "
              "the problem", out)
    code, _, err = status(tool, path, "--ignore", "flow:")
    check(code == 2 and "cannot read flow:" in err,
          f"an unreadable --ignore exits 2, not {code}", err)
    # A kind it does not know (a typo) is not taken as ignoring nothing.
    code, _, err = status(tool, path, "--ignore", "frozn+flow")
    check(code == 2 and "cannot read frozn" in err and
          "a kind of problem" in err,
          f"an unknown kind in --ignore exits 2, not {code}", err)

    code, out, _ = status(tool, path, "--at", "0.5")
    check(code == 0, f"before the error exits 0, not {code}", out)
    check("Problems: none found" in out, "no problems at 0.5 s", out)

    code, out, _ = status(tool, path, "--log")
    check("error   p/src: Internal data stream error." in out, "--log", out)

    code, out, _ = status(tool, path, "--pad", "src:src")
    for text in ("p/src:src\n", "Flow: 40.0 buffers/s, 156.2 KiB/s; gaps "
                 "20 ms / 25 ms / 30 ms (min / avg / max)",
                 "Last buffer: PTS 0:00:00.480, 3.9 KiB, 2 ms late",
                 "Audio levels: not in this recording",
                 "Metadata:\n  net-address   from 10.0.0.7:5004  "
                 "(in every buffer)"):
        check(text in out, f"--pad in a recording has {text!r}", out)
    code, out, _ = status(tool, path, "--pad", "src:src", "--at", "0.3")
    check("Flow: the pad was not watched while recording" in out,
          "--pad before the pad was watched", out)

    code, _, err = status(tool, path, "--at", "soon")
    check(code == 2, "a wrong --at exits 2", err)
    code, _, err = status(tool, os.path.join(folder, "none.jsonl"))
    check(code == 3, "a missing file exits 3", err)
    code, _, err = status(tool, os.path.join(folder, "p.dot"))
    check(code == 2 and "pipeline-monitor open" in err, ".dot points to "
          "open", err)


# A recording with appsink -> appsrc, a multiqueue, a bin, two elements of
# one name and recorded properties: what --element and --graph show.
def details(tool, folder):
    started = 1_000_000_000_000_000

    def at(s):
        return started + int(s * 1_000_000)

    def element(eid, name, path, factory, kind, pads=(), children=(),
                state="PLAYING", is_bin=False):
        return {"id": eid, "name": name, "path": path, "factory": factory,
                "type": kind, "bin": is_bin, "state": state,
                "pads": list(pads), "children": list(children)}

    def pad(pid, owner, name, direction, caps=None, presence="always"):
        p = {"id": pid, "name": name, "path": f"{owner}:{name}",
             "direction": direction, "presence": presence, "ghost": False,
             "mode": "push"}
        if caps:
            p["caps"] = caps
        return p

    def seg(start):
        return {"format": "time", "start": start, "base": 0, "rate": 1}

    video = "video/x-raw, format=(string)I420"
    graph = {"type": "graph", "protocol": 1, "time": at(0.1), "threads": [],
             "links": [{"src": 11, "sink": 21}, {"src": 22, "sink": 31}],
             "pipelines": [
                 element(1, "camera", "camera", "pipeline", "GstPipeline",
                         is_bin=True, children=[
                             element(10, "cam", "camera/cam", "videotestsrc",
                                     "GstVideoTestSrc",
                                     [pad(11, "camera/cam", "src", "src",
                                          video)]),
                             element(20, "mq", "camera/mq", "multiqueue",
                                     "GstMultiQueue",
                                     [pad(21, "camera/mq", "sink_0", "sink",
                                          video, "request"),
                                      pad(22, "camera/mq", "src_0", "src",
                                          video, "sometimes")]),
                             element(30, "out", "camera/out", "appsink",
                                     "GstAppSink",
                                     [pad(31, "camera/out", "sink", "sink",
                                          video)]),
                             element(40, "q", "camera/q", "queue",
                                     "GstQueue")]),
                 element(2, "display", "display", "pipeline", "GstPipeline",
                         is_bin=True, children=[
                             element(50, "in", "display/in", "appsrc",
                                     "GstAppSrc",
                                     [pad(51, "display/in", "src", "src")]),
                             element(60, "box", "display/box", "bin",
                                     "GstBin", is_bin=True, children=[
                                         element(70, "q", "display/box/q",
                                                 "queue", "GstQueue")])])]}
    levels = {"type": "levels", "protocol": 1, "time": at(1), "pipelines": [
        {"element": 1, "path": "camera", "state": "PLAYING",
         "clock": "GstSystemClock", "base_time": 0, "running_time": 1000000000,
         "latency": {"live": True, "min": 20000000, "max": None}}],
        "queues": [
            {"element": 20, "path": "camera/mq", "kind": "multiqueue",
             "limits": {"buffers": 5, "bytes": 0, "time": 2000000000},
             "overruns": 1, "underruns": 2, "buffering": None,
             "levels": [{"pad": 21, "pad_path": "camera/mq:sink_0",
                         "buffers": 5, "bytes": 1000, "time": 1500000000}]},
            {"element": 30, "path": "camera/out", "kind": "appsink",
             "at_limit": "blocks", "leaky": "none",
             "limits": {"buffers": 3, "bytes": None, "time": None},
             "counts": {"in": 9, "out": 6, "dropped": 0},
             "levels": [], "segment": seg(5000000000), "last_pts": 6000000000},
            {"element": 50, "path": "display/in", "kind": "appsrc",
             "at_limit": "signals", "leaky": "downstream",
             "limits": {"buffers": 0, "bytes": 200000, "time": 0},
             "counts": {"in": 9, "out": 9, "dropped": 0},
             "levels": [{"buffers": 0, "bytes": 0, "time": 0}],
             "segment": None,
             "fed_by": [{"element": 30, "path": "camera/out", "samples": 4,
                         "shared": True, "last": at(0.9),
                         "in_pts": 6000000000, "out_pts": 1000000000,
                         "delay": 3000000, "in_segment": seg(5000000000),
                         "out_segment": seg(0)}]}]}
    properties = {"type": "properties", "protocol": 1, "time": at(1),
                  "elements": [{"element": 50, "path": "display/in",
                                "properties": [
        {"name": "format", "type": "GstFormat", "changed": True,
         "value": {"nick": "time", "value": 3}},
        {"name": "caps", "type": "GstCaps", "changed": True,
         "value": {"caps": video}},
        {"name": "parent", "type": "GstObject", "changed": True,
         "value": {"object": "display", "type": "GstPipeline"}},
        {"name": "clock", "type": "GstClock", "changed": True,
         "value": {"object": None}},
        {"name": "uri", "type": "gchararray", "changed": True, "value": None},
        {"name": "name", "type": "gchararray", "changed": True,
         "value": "in"},
        {"name": "block", "type": "gboolean", "changed": True,
         "value": True},
        {"name": "max-bytes", "type": "guint64", "changed": False,
         "value": 200000},
        # GST_CLOCK_TIME_NONE: above what json-glib keeps exactly.
        {"name": "duration", "type": "guint64", "changed": True,
         "value": 18446744073709551615}]}]}
    lines = [
        {"format": "pipeline-monitor-recording", "version": 1, "protocol": 1,
         "kind": "snapshot", "started": started,
         "hello": {"version": "0.13.0", "gstreamer": "1.28.0",
                   "program": "relay", "pid": 9}},
        graph, levels, properties,
        "not json: skipped",
    ]
    path = os.path.join(folder, "relay.jsonl")
    with open(path, "w") as f:
        for line in lines:
            f.write((line if isinstance(line, str) else json.dumps(line)) +
                    "\n")

    code, out, _ = status(tool, path, "--element", "in")
    check(code == 0, "--element in exits 0", out)
    for text in ("display/in (appsrc, GstAppSrc) PLAYING",
                 "Queue (appsrc)", "at a limit: only signals enough-data",
                 "in 9, out 9, dropped 0", "leaky: downstream",
                 "segment: none yet",
                 "Fed by camera/out (detected from the data, seen 0.1 s "
                 "ago)", "PTS 0:00:06.000 into the appsink, 0:00:01.000 out",
                 "segment from 0:00:05.000 into the appsink, from "
                 "0:00:00.000 out", "the same buffers also went into another",
                 "Properties changed from their defaults", "format = time",
                 "caps = video/x-raw", "parent = display", "clock = none",
                 "uri = none", "block = true",
                 "duration = 18446744073709551615"):
        check(text in out, f"--element in has {text!r}", out)
    check("max-bytes" not in out, "unchanged properties left out", out)

    code, out, _ = status(tool, path, "--element", "out")
    for text in ("Queue (appsink)", "level: not available",
                 "at a limit: waits for the program to pull",
                 "segment received: time, from 0:00:05.000",
                 "Feeds display/in (detected from the data)",
                 "Properties: not in the recording"):
        check(text in out, f"--element out has {text!r}", out)

    code, out, _ = status(tool, path, "--element", "mq")
    for text in ("sink_0: buffers 5 / 5", "time 1.5 s / 2 s",
                 "overruns 1, underruns 2", "sink_0 <- cam:src [request]",
                 "src_0 -> out:sink [sometimes]"):
        check(text in out, f"--element mq has {text!r}", out)

    # Two of one name: which ones, and the path picks one.
    code, out, err = status(tool, path, "--element", "q")
    check(code == 2 and "2 elements named q" in err and
          "display/box/q" in err, "two named q: asked for the path", err)
    code, out, _ = status(tool, path, "--element", "box/q")
    check(code == 0 and "display/box/q (queue, GstQueue)" in out,
          "a path's end picks one", out)
    code, out, _ = status(tool, path, "--element", "nothing-here")
    check(code == 2, "an unknown element exits 2", out)

    code, out, _ = status(tool, path, "--graph")
    for text in ("camera (pipeline) PLAYING", "  box (bin) PLAYING",
                 "    q (queue) PLAYING", "src -> mq:sink_0"):
        check(text in out, f"--graph has {text!r}", out)

    code, out, _ = status(tool, path)
    check("queues, fullest first: mq 100 % buffers" in out,
          "the fullest queue first", out)

    code, _, err = status(tool, "--no-such-option")
    check(code == 2, "a wrong option exits 2", err)
    code, _, err = status(tool, path, "--url", "http://127.0.0.1:1/")
    check(code == 2, "a file and --url together exit 2", err)
    code, _, err = status(tool, path, "--for", "2")
    check(code == 2, "a file and --for together exit 2", err)


# A program that answers like the tracer, sending these messages over its
# WebSocket ((seconds after connecting, message) pairs); over HTTP the first
# of each type. With ends (seconds), the program says bye and closes then.
# Returns (server, url).
def fake_program(script, ends=None):
    def handler_class():
        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_GET(self):
                if self.path == "/ws":
                    return self.websocket()
                kind = self.path.removeprefix("/api/")
                first = next((m for _, m in script if m["type"] == kind),
                             None)
                body = json.dumps(first).encode() if first else b""
                self.send_response(200 if first else 404)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def websocket(self):
                key = self.headers["Sec-WebSocket-Key"]
                accept = base64.b64encode(hashlib.sha1(
                    (key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode())
                    .digest()).decode()
                self.wfile.write(
                    ("HTTP/1.1 101 Switching Protocols\r\nUpgrade: "
                     "websocket\r\nConnection: Upgrade\r\n"
                     f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
                start = time.time()
                for at, message in script:
                    time.sleep(max(0, start + at - time.time()))
                    data = json.dumps(message).encode()
                    head = bytes([0x81, len(data)]) if len(data) < 126 \
                        else bytes([0x81, 126]) + len(data).to_bytes(2, "big")
                    try:
                        self.wfile.write(head + data)
                        self.wfile.flush()
                    except OSError:
                        return
                if ends is not None:
                    time.sleep(max(0, start + ends - time.time()))
                    data = json.dumps({"type": "bye", "protocol": 1,
                                       "time": 0}).encode()
                    try:
                        self.wfile.write(bytes([0x81, len(data)]) + data +
                                         bytes([0x88, 0]))
                        self.wfile.flush()
                    except OSError:
                        pass
                    self.close_connection = True
                    return
                # Open until the client goes.
                self.connection.settimeout(30)
                try:
                    while self.connection.recv(1024):
                        pass
                except OSError:
                    pass
                self.close_connection = True
        return Handler

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                             handler_class())
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, f"http://127.0.0.1:{server.server_port}/"


# --for: what happened while following, not only the end: a problem seen
# and gone, the warnings logged meanwhile (not the older ones), the
# highest queue fill; an error seen makes the exit code 1.
def follow(tool):
    now = int(time.time() * 1e6)

    def msg(kind, **fields):
        return {"type": kind, "protocol": 1, "time": now, **fields}

    queue = {"id": 2, "name": "q", "path": "p/q", "factory": "queue",
             "type": "GstQueue", "state": "PLAYING", "pads": [],
             "children": []}
    out = {**queue, "id": 3, "name": "out", "path": "p/out",
           "factory": "fakesink", "type": "GstFakeSink"}
    graph = msg("graph", pipelines=[{
        "id": 1, "name": "p", "path": "p", "factory": None,
        "type": "GstPipeline", "state": "PLAYING", "pads": [],
        "children": [queue, out]}], links=[])

    # The sink's margin moves with the queue: late while it is full.
    def levels(buffers):
        ms = {5: (20, 10), 10: (-30, -50), 2: (25, 15)}[buffers]
        qos = {5: 3, 10: 10, 2: 12}[buffers]
        lost = {5: 1, 10: 7, 2: 9}[buffers]
        return msg("levels", qos=[{"element": 2, "path": "p/q",
                                   "processed": 100, "dropped": qos}],
                   transport=[{"element": 2, "path": "p/q", "kind": "rtp",
                               "pushed": 500, "lost": lost, "late": 1,
                               "duplicates": 0, "jitter": 2000000,
                               "rtx_requests": 0, "rtx_success": 0,
                               "rtx_rtt": 0}],
                   queues=[{
            "element": 2, "path": "p/q", "kind": "queue",
            "limits": {"buffers": 10, "bytes": 0, "time": 0},
            "levels": [{"buffers": buffers}]}], pipelines=[], sinks=[{
                "element": 3, "path": "p/out", "sync": True,
                "ts_offset": 0, "render_delay": 0, "max_lateness": -1,
                "margin": {"avg": ms[0] * 1000000, "min": ms[1] * 1000000,
                           "buffers": 30, "late": 30 if ms[0] < 0 else 0},
                "rendered": 900, "dropped": 0}])

    def entry(id, level, text, last):
        return {"id": id, "level": level, "source": "message", "element": 2,
                "path": "p/q", "text": text, "count": 1, "first": last,
                "last": last}

    full = {"id": "full:p/q", "severity": "warning", "element": 2,
            "path": "p/q", "text": "p/q is full", "hint": ""}
    flow = {"id": "flow:p/q:src", "severity": "error", "element": 2,
            "path": "p/q", "text": "Data stopped at p/q:src", "hint": ""}
    script = [
        (0, msg("hello", version="0.15.0", gstreamer="1.28.0",
                program="fake", pid=7)),
        (0, graph),
        (0, msg("log", entries=[entry(1, "warning", "from before",
                                      now - 60_000_000)])),
        (0, levels(5)),
        (0.3, {**levels(10), "time": now + 300_000}),
        (0.3, msg("log", entries=[entry(2, "warning", "meanwhile",
                                        now + 300_000)])),
        (0.4, {**msg("findings", findings=[flow, full]),
               "time": now + 400_000}),
        (0.6, {**msg("findings", findings=[]), "time": now + 600_000}),
        (0.6, {**levels(2), "time": now + 600_000}),
    ]
    server, url = fake_program(script)
    try:
        code, out, err = status(tool, "--url", url, "--for", "1.5")
        check(code == 1, f"an error seen exits 1, not {code} ({err})", out)
        for text in ("followed for 1.5 s",
                     "q 20 % buffers (highest 100 % buffers)",
                     "error    Data stopped at p/q:src (seen, gone by the "
                     "end)",
                     "warning  p/q is full (seen, gone by the end)",
                     "Log during the 1.5 s: 0 errors, 1 warning",
                     "Sinks, buffers against their time: out 25 ms early",
                     "p/q: meanwhile"):
            check(text in out, f"--for has {text!r}", out)
        check("from before" not in out, "older log entries left out", out)
        check(out.index("Data stopped") < out.index("is full"),
              "errors first", out)

        code, out, _ = status(tool, "--url", url, "--element", "q", "--for",
                              "1")
        check("highest during the 1.0 s: 100 % (buffers)" in out,
              "--element --for has the highest fill", out)
        for text in ("QoS: dropped 9 buffers during the 1.0 s",
                     "QoS: dropped 12 of 112 buffers",
                     "RTP: pushed 500 · lost 9 · late 1 · duplicates 0 · "
                     "jitter 2 ms", "lost 8, late 0 during the 1.0 s"):
            check(text in out, f"--element --for has {text!r}", out)

        code, out, _ = status(tool, "--url", url, "--element", "out",
                              "--for", "1")
        for text in ("Timing (against the pipeline clock)",
                     "buffers arrive avg 25 ms early · min 15 ms early; 0 of 30 "
                     "late in the last second",
                     "max during the 1.0 s: 50 ms late",
                     "rendered 900, dropped 0"):
            check(text in out, f"--element out --for has {text!r}", out)
    finally:
        server.shutdown()

    code, _, err = status(tool, "--for", "2", "--watch")
    check(code == 2, "--for with --watch is wrong use", err)
    code, _, err = status(tool, "--for", "0")
    check(code == 2 and "--for takes a time" in err, "--for 0 exits 2", err)


# The rarer values: sinks not synced, pulling or not measured yet, the
# settings that shift a sink's time, QoS without a processed count, an SRT
# listener's callers, and a program that ends while followed.
def follow_ends(tool):
    now = int(time.time() * 1e6)

    def msg(kind, **fields):
        return {"type": kind, "protocol": 1, "time": now, **fields}

    def element(eid, name, factory, pads=()):
        return {"id": eid, "name": name, "path": f"p/{name}",
                "factory": factory, "type": "GstElement", "state": "PLAYING",
                "pads": list(pads), "children": []}
    pad = {"id": 30, "name": "sink", "path": "p/out:sink",
           "direction": "sink", "presence": "always", "mode": "push"}
    graph = msg("graph", links=[], pipelines=[{
        "id": 1, "name": "p", "path": "p", "factory": None,
        "type": "GstPipeline", "state": "PLAYING", "pads": [], "children": [
            element(2, "out", "fakesink", [pad]),
            element(3, "free", "fakesink"), element(4, "pulled", "fakesink"),
            element(5, "waiting", "fakesink"), element(6, "conv",
                                                       "videoconvert"),
            element(7, "in", "srtsrc"), element(8, "rtc", "webrtcbin")]}])

    def sink(eid, name, **fields):
        return {"element": eid, "path": f"p/{name}", "pulls": False,
                "sync": True, "ts_offset": 0, "render_delay": 0,
                "max_lateness": -1, "margin": None, "rendered": 10,
                "dropped": 0, **fields}

    def link(packets):
        return {"packets": packets, "lost": 2, "retransmitted": 2,
                "dropped": 0, "rtt_ms": 12.5, "rate_mbps": 2.4,
                "latency_ms": 125}
    levels = msg("levels", queues=[], pipelines=[], sinks=[
        sink(2, "out", ts_offset=300000000, render_delay=5000000,
             max_lateness=20000000, margin={"avg": 40000000,
                                            "min": 30000000, "buffers": 30,
                                            "late": 0}),
        sink(3, "free", sync=False, dropped=5),
        sink(4, "pulled", pulls=True), sink(5, "waiting")],
        qos=[{"element": 6, "path": "p/conv", "processed": None,
              "dropped": 7}],
        transport=[{"element": 7, "path": "p/in", "kind": "srt-receive",
                    "links": [link(9000), link(800)]},
                   {"element": 8, "path": "p/rtc", "kind": "webrtc",
                    "connection": "connected", "ice": "connected",
                    "dtls": "connected", "rtt_ms": 41.5,
                    "route": {"local": "srflx", "remote": "relay",
                              "protocol": "udp"},
                    "streams": [
                        {"media": "video", "direction": "send",
                         "codec": "VP8", "packets": 1200, "bytes": 900000,
                         "bitrate": 2400000, "lost": None,
                         "fraction_lost": 0.031, "jitter_ms": 2.5,
                         "rtt_ms": 41.5, "nack": 12, "pli": 3, "fir": 1,
                         "discarded": None, "duplicated": None},
                        {"media": "audio", "direction": "receive",
                         "codec": None, "packets": 800, "bytes": 64000,
                         "bitrate": None, "lost": 4, "fraction_lost": None,
                         "jitter_ms": None, "rtt_ms": None, "nack": 0,
                         "pli": 0, "fir": 0, "discarded": 0,
                         "duplicated": 0}]}])
    pads = {**msg("pads", pads=[{"pad": 30, "pad_path": "p/out:sink",
                                 "element": 2}]), "time": now + 200000}
    script = [(0, msg("hello", version="0.15.0", gstreamer="1.28.0",
                      program="fake", pid=8)),
              (0, graph), (0, msg("log", entries=[])), (0, levels),
              (0.2, pads)]
    server, url = fake_program(script, ends=2.5)
    try:
        code, out, err = status(tool, "--url", url, "--for", "5")
        for text in ("followed for", "until the program ended",
                     "out 40 ms early", "free not timed (sync off), "
                     "dropped 5", "pulled not timed (pulls its data)",
                     "waiting not measured"):
            check(text in out, f"--for until the end has {text!r}", out)
        code, out, _ = status(tool, "--url", url, "--element", "out")
        for text in ("ts-offset 300 ms: shown that much later",
                     "render-delay 5 ms",
                     "max-lateness 20 ms: drops buffers later than this"):
            check(text in out, f"--element out has {text!r}", out)
        for name, text in (("free", "not timed: sync is off"),
                           ("pulled", "not timed: it pulls its data"),
                           ("waiting", "not measured yet"),
                           ("conv", "QoS: dropped 7 buffers\n"),
                           ("in", "SRT, receiving:\n  packets 9000 · lost "
                            "2 · retransmitted 2 · dropped 0 · RTT 12.5 ms · "
                            "2.4 Mbit/s · latency 125 ms\n  packets 800"),
                           ("rtc", "WebRTC: connected · ICE connected · DTLS "
                            "connected\n  route srflx <-> relay, udp\n"
                            "  round trip 41.5 ms\n"
                            "  video sent: VP8 · 1200 packets · 2400 kbit/s "
                            "· lost 3.1 % · jitter 2.5 ms · NACK 12 · "
                            "keyframe requests 4\n"
                            "  audio received: ? · 800 packets · lost 4\n")):
            code, out, _ = status(tool, "--url", url, "--element", name)
            check(text in out, f"--element {name} has {text!r}", out)
        # Over a time: what the SRT links dropped meanwhile, summed.
        code, out, _ = status(tool, "--url", url, "--element", "in",
                              "--for", "1")
        check(re.search(r"\n  dropped 0 during the [0-9.]+ s\n", out),
              "--element in --for: the links' drops meanwhile", out)
        # --pad until the program ends: each second, then exit 3.
        code, out, err = status(tool, "--url", url, "--pad", "out:sink")
        check(code == 3 and "the program ended" in err and
              "p/out:sink, the last second (until Ctrl+C)" in out,
              f"--pad until the program ends ({code}, {err})", out)
    finally:
        server.shutdown()


# A program on another machine: refused without its token, with what to
# do; the printed link (with ?token=) works for every request.
def remote(serve, tool):
    proc, url = start(serve, "videotestsrc is-live=true ! queue name=q ! "
                      "fakesink sync=true", ",address=0.0.0.0,token=t0ken")
    try:
        check(url.endswith("/?token=t0ken"), "the link has the token", url)
        port = re.search(r":(\d+)/", url).group(1)
        local = f"http://127.0.0.1:{port}/"
        code, _, err = status(tool, "--url", local)
        check(code == 3 and "needs its token" in err,
              f"refused without the token ({code})", err)
        code, out, err = status(tool, "--url", local + "?token=t0ken",
                                "--element", "q", "--for", "1")
        check(code == 0 and "Queue (queue)" in out and "followed for" in out,
              f"the link works, also over the WebSocket ({err})", out)
    finally:
        proc.terminate()
        proc.wait()


# --watch prints again every second until stopped.
def watch(serve, tool):
    proc, url = start(serve, "videotestsrc is-live=true ! fakesink")
    try:
        w = subprocess.Popen([tool, "status", "--watch", "--url",
                              url.rstrip("/")], stdout=subprocess.PIPE)
        time.sleep(3.5)
        w.terminate()
        out = w.communicate(timeout=10)[0].decode("utf-8")
        check(out.count("pipeline0  PLAYING") >= 2,
              "--watch prints again (and --url takes no slash)", out)
    finally:
        proc.terminate()
        proc.wait()


def free_port():
    import socket
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def get_json(port, path):
    import urllib.request
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/{path}",
                                timeout=5) as r:
        return json.load(r)


def sink_names(port):
    text = json.dumps(get_json(port, "api/graph"))
    return sorted(set(re.findall(r'"name": "((?:video|audio|other)-\d+)"',
                                 text)))


def wait_for(condition, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        try:
            if condition():
                return True
        except OSError:
            pass
        time.sleep(0.3)
    return False


# pipeline-monitor watch: a file plays to its end with a sink per output,
# named by kind, the first video and sound pinned (hello says so); a
# stream that stops (an SRT listener whose sender leaves) is started again
# and takes the sender back.
def watch_command(serve, tool, folder):
    media = os.path.join(folder, "watch.mkv")
    # In a pipeline description a backslash escapes: "/" on Windows.
    media_launch = media.replace("\\", "/")
    subprocess.run([serve, "videotestsrc num-buffers=45 ! video/x-raw,"
                    "width=80,height=60,framerate=30/1 ! matroskamux name=m "
                    f"! filesink location=\"{media_launch}\" audiotestsrc "
                    "num-buffers=70 ! audio/x-raw,rate=48000,channels=2 ! m."],
                   env={**os.environ, "GST_TRACERS": ""}, timeout=30,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    check(os.path.getsize(media) > 0, "the test file was made", media)
    port = free_port()
    w = subprocess.Popen([tool, "watch", media, "--no-browser",
                          "--record=off", "--port", str(port)],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        check(wait_for(lambda: sink_names(port) == ["audio-0", "video-0"]),
              "watch: a sink for the video and one for the sound",
              str(sink_names(port)) if wait_for(lambda: True, 1) else "")
        hello = get_json(port, "api/hello")
        check(hello.get("pin") == ["watch/video-0:sink",
                                   "watch/audio-0:sink"],
              "watch: hello names the pads to pin", json.dumps(hello))
        code = w.wait(timeout=30)
    finally:
        if w.poll() is None:
            w.kill()
    out = w.stdout.read().decode("utf-8", "replace")
    check(code == 0 and "the end of the file" in out,
          "watch: a file ends the command", out)

    # A file that is not there: an error and the end, not a wait.
    missing = os.path.join(folder, "missing.mkv")
    r = subprocess.run([tool, "watch", missing, "--no-browser",
                        "--record=off", "--port", str(free_port())],
                       capture_output=True, timeout=30)
    err = (r.stdout + r.stderr).decode("utf-8", "replace")
    check(r.returncode == 1 and "Resource not found" in err,
          "watch: a missing file ends with an error", err)

    srt_port = free_port()
    sender = ("videotestsrc is-live=true ! video/x-raw,width=80,height=60,"
              "framerate=15/1 ! matroskamux streamable=true ! srtsink "
              f"uri=srt://127.0.0.1:{srt_port}?mode=caller")
    port = free_port()
    log_path = os.path.join(folder, "watch.log")
    log = open(log_path, "wb")
    w = subprocess.Popen([tool, "watch",
                          f"srt://:{srt_port}?mode=listener", "--no-browser",
                          "--record=off", "--port", str(port)],
                         stdout=log, stderr=subprocess.STDOUT)
    senders = []

    def output():
        with open(log_path, encoding="utf-8", errors="replace") as f:
            return f.read()
    try:
        def send():
            p = subprocess.Popen([serve, sender], env={**os.environ,
                                 "GST_TRACERS": ""},
                                 stdout=subprocess.DEVNULL,
                                 stderr=subprocess.PIPE)
            senders.append(p)
            return p
        first = send()
        time.sleep(1.5)
        if first.poll() is not None:
            print("watch: skipped the SRT check (no srtsink here)")
            return
        check(wait_for(lambda: "video-0" in sink_names(port)),
              "watch: the SRT stream plays", str(sink_names(port)))
        first.terminate()
        first.wait(timeout=10)
        check(wait_for(lambda: "starting again" in output(), 20),
              "watch: a stopped stream starts again", output())
        # Started again: a new pipeline, listening, with no sinks until the
        # sender is back. The sender starts only then: Matroska (here) is
        # not readable from the middle, as MPEG-TS would be.
        check(wait_for(lambda: "video-0" not in sink_names(port) and
                       '"name": "decode"' in json.dumps(
                           get_json(port, "api/graph"))),
              "watch: a new pipeline", str(sink_names(port)))
        time.sleep(1)
        send()
        check(wait_for(lambda: "video-0" in sink_names(port), 30),
              "watch: the sender is taken back", output())
    finally:
        for p in senders:
            if p.poll() is None:
                p.terminate()
                p.wait(timeout=10)
        w.terminate()
        try:
            w.wait(timeout=10)
        except subprocess.TimeoutExpired:
            w.kill()
        log.close()


# The A/V sync test signal out of GStreamer and back: sync-source's help
# and wrong use; a file it writes, measured by watch --sync-test (audio
# late by AAC's start-up delay, 21 ms or more; one video sink); the same live
# over SRT, where MPEG-TS replaces its first video output (still one video
# sink, video-0, the pinned one).
def sync_source(tool, folder):
    r = subprocess.run([tool, "sync-source", "--help"], capture_output=True,
                       timeout=30)
    out = r.stdout.decode("utf-8", "replace")
    check(r.returncode == 0 and "watch URI --sync-test" in out,
          "sync-source --help", out)
    for args in ([], ["srt://127.0.0.1:1", "--file", "x.mp4"],
                 ["--file", "x.mp4", "--size", "big"]):
        r = subprocess.run([tool, "sync-source", *args], capture_output=True,
                           timeout=30)
        check(r.returncode == 2, f"sync-source {args}: wrong use",
              (r.stdout + r.stderr).decode("utf-8", "replace"))

    media = os.path.join(folder, "sync.mp4")
    r = subprocess.run([tool, "sync-source", "--file", media, "--duration",
                        "20", "--size", "320x180"], capture_output=True,
                       timeout=120)
    err = (r.stdout + r.stderr).decode("utf-8", "replace")
    if r.returncode == 1 and "encoder" in err:
        print("sync-source: skipped (no H.264 or AAC encoder here)")
        return
    check(r.returncode == 0 and os.path.getsize(media) > 0,
          "sync-source writes a file", err)

    def pair(port):
        pairs = get_json(port, "api/levels").get("sync", [])
        return pairs[0] if len(pairs) == 1 else None

    def measured(port):
        p = pair(port)
        return p is not None and p["status"] == "measured" and p["pairs"] >= 3

    def offset_ok(p, what):
        # Audio late by AAC's start-up delay, as the help says: 1024
        # samples (21 ms) with FFmpeg's encoder, more with some encoders
        # and muxers (33 ms seen on Debian 13 through MPEG-TS).
        meant = (p["offset"] + p["video_late"]) / 1e6
        check(0 <= meant <= 50, f"{what}: audio about 21-45 ms late",
              json.dumps(p))

    port = free_port()
    w = subprocess.Popen([tool, "watch", media, "--sync-test",
                          "--no-browser", "--record=off", "--port",
                          str(port)],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        # (Encoders and decoders start slowly on a busy machine.)
        check(wait_for(lambda: measured(port), 45),
              "watch --sync-test measures the file",
              json.dumps(get_json(port, "api/levels").get("sync")))
        offset_ok(pair(port), "the file")
        check(sink_names(port) == ["audio-0", "video-0"],
              "the file: one video sink", str(sink_names(port)))
        r = subprocess.run([tool, "status", "--url",
                            f"http://127.0.0.1:{port}"], capture_output=True,
                           timeout=30)
        out = r.stdout.decode("utf-8", "replace")
        check("A/V sync, test signal: video-0 + audio-0: audio" in out,
              "status: the A/V sync line", out)
        w.wait(timeout=30)
    finally:
        if w.poll() is None:
            w.kill()

    srt_port = free_port()
    port = free_port()
    # Their output to files: a pipe nobody reads can fill and stop them.
    w_log = open(os.path.join(folder, "srt-watch.log"), "w+b")
    s_log = open(os.path.join(folder, "srt-source.log"), "w+b")

    # What uridecodebin3 did with its outputs, for a failure to show
    # (on Windows the audio has sometimes not come).
    debug = {"GST_DEBUG": "uridecodebin3:5,decodebin3:5,tsdemux:4",
             "GST_DEBUG_NO_COLOR": "1"}
    outputs = re.compile(r"pad|output|collection|select|stream-start|"
                         r"pipeline-monitor|error|warn", re.I)

    def logs():
        text = ""
        for name, f in (("watch", w_log), ("sync-source", s_log)):
            f.flush()
            f.seek(0)
            lines = f.read().decode("utf-8", "replace").splitlines()
            lines = [l for l in lines if outputs.search(l)][-150:]
            text += f"\n--- {name} ---\n" + "\n".join(lines)[-20000:]
        return text

    w = subprocess.Popen([tool, "watch", f"srt://:{srt_port}?mode=listener",
                          "--sync-test", "--no-browser", "--record=off",
                          "--port", str(port)],
                         stdout=w_log, stderr=subprocess.STDOUT,
                         env={**os.environ, **debug})
    s = None
    try:
        time.sleep(1)
        s = subprocess.Popen([tool, "sync-source",
                              f"srt://127.0.0.1:{srt_port}", "--size",
                              "320x180"], stdout=s_log,
                             stderr=subprocess.STDOUT)
        time.sleep(2)
        if s.poll() is not None:
            print("sync-source: skipped the SRT check (no srtsink here)")
            return
        check(wait_for(lambda: measured(port), 60),
              "watch --sync-test measures an SRT stream",
              json.dumps(get_json(port, "api/levels").get("sync")) +
              f"\nsinks: {sink_names(port)}" + logs())
        offset_ok(pair(port), "SRT")
        check(sink_names(port) == ["audio-0", "video-0"],
              "SRT: the replaced output gone, one video sink",
              str(sink_names(port)))
    finally:
        for p in (s, w):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    p.kill()
        w_log.close()
        s_log.close()


def main():
    # The status output has arrows and the like, which Windows' console
    # encoding cannot print: a failure's message would fail itself.
    sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    serve, tool = sys.argv[1], sys.argv[2]
    with tempfile.TemporaryDirectory() as folder:
        recording(tool, folder)
        details(tool, folder)
        watch_command(serve, tool, folder)
        sync_source(tool, folder)
    follow(tool)
    follow_ends(tool)
    live(serve, tool)
    pads(serve, tool)
    events(serve, tool)
    remote(serve, tool)
    watch(serve, tool)
    print("status: all checks passed")


if __name__ == "__main__":
    main()
