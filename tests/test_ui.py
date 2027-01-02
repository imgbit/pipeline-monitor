# SPDX-FileCopyrightText: 2026 Łukasz Huńczak
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Checks the web UI in headless Chrome over the DevTools protocol.

Usage: test_ui.py SERVE_EXECUTABLE [--screenshot FILE]
Exits with 77 (skipped) when Chrome is not available.
With PM_JS_COVERAGE=FILE, writes which lines of the page code ran to FILE.
"""

import base64
import colorsys
import functools
import http.server
import json
import math
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from xml.etree import ElementTree

PIPELINE = ("videotestsrc is-live=true ! jpegenc ! decodebin3 ! queue ! "
            "tee name=t ! queue ! videoconvert ! fakesink")
# The README screenshot: test pattern bars with an orange ball, and two
# beating sines, so the picture and the meter both show something.
SHOT_PIPELINE = (
    "compositor name=mix sink_1::width=320 sink_1::height=240 ! "
    "videoconvert ! queue name=display ! fakesink sync=true "
    "videotestsrc is-live=true pattern=smpte ! mix. "
    "videotestsrc is-live=true pattern=ball foreground-color=0xffff8a00 "
    "background-color=0x00000000 ! "
    "video/x-raw,format=BGRA,width=160,height=120 ! mix. "
    # 5.1 (FL FR C LFE RL RR), each channel at its own level and RR silent:
    # its problem border shows.
    "audiomixer name=amix ! audio/x-raw,channels=2 ! "
    "audiomixmatrix in-channels=2 out-channels=6 channel-mask=0x3f "
    "matrix=\"<<(double)1,(double)0>,<(double)0,(double)0.8>,"
    "<(double)0.5,(double)0.5>,<(double)0.15,(double)0.15>,"
    "<(double)0.6,(double)0>,<(double)0,(double)0>>\" ! "
    "queue name=sound ! fakesink name=speakers sync=true "
    "audiotestsrc is-live=true freq=440 volume=0.3 ! amix. "
    "audiotestsrc is-live=true freq=441 volume=0.3 ! amix.")
TRANSFORM = "document.querySelector('#graph > g').getAttribute('transform')"
AUTO_FIT = "document.getElementById('auto-fit').getAttribute('aria-pressed')"
NODES = "document.querySelectorAll('#graph .node').length"

# A Windows console cannot print every character the output has.
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
sys.stderr.reconfigure(encoding="utf-8", errors="replace")


def find_chrome():
    candidates = [os.environ.get("CHROME"),
                  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
                  "/Applications/Chromium.app/Contents/MacOS/Chromium"]
    candidates += [shutil.which(n) for n in
                   ("google-chrome", "google-chrome-stable", "chromium",
                    "chromium-browser", "chrome")]
    # Windows: Chrome is usually not on PATH.
    for base in ("PROGRAMFILES", "PROGRAMFILES(X86)", "LOCALAPPDATA"):
        if os.environ.get(base):
            candidates.append(os.path.join(os.environ[base], "Google",
                                           "Chrome", "Application",
                                           "chrome.exe"))
    return next((c for c in candidates if c and os.path.exists(c)), None)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class WebSocket:
    def __init__(self, url):
        hostport, path = url[len("ws://"):].split("/", 1)
        host, port = hostport.split(":")
        self.sock = socket.create_connection((host, int(port)))
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((
            f"GET /{path} HTTP/1.1\r\nHost: {hostport}\r\n"
            "Upgrade: websocket\r\nConnection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        ).encode())
        self.file = self.sock.makefile("rb")
        assert b" 101 " in self.file.readline()
        while self.file.readline() not in (b"\r\n", b""):
            pass

    def send(self, text):
        data = text.encode()
        mask = os.urandom(4)
        n = len(data)
        if n < 126:
            head = bytes([0x81, 0x80 | n])
        elif n < 65536:
            head = bytes([0x81, 0x80 | 126]) + struct.pack(">H", n)
        else:
            head = bytes([0x81, 0x80 | 127]) + struct.pack(">Q", n)
        body = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        self.sock.sendall(head + mask + body)

    def recv(self):
        b0, b1 = self.file.read(2)
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self.file.read(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", self.file.read(8))[0]
        return self.file.read(n).decode()

    def close(self):
        self.sock.close()


# Waits are longer on Windows: its CI machines are often slow.
SLOW = 3 if sys.platform == "win32" else 1

class Browser:
    def __init__(self, chrome, profile):
        # CI machines sometimes start Chrome very slowly: one more try.
        page = self.start(chrome, profile, 1) or self.start(chrome, profile, 2)
        if page is None:
            with open(self.log.name, errors="replace") as f:
                output = f.read()[-3000:]
            raise AssertionError(f"Chrome did not start ({self.state}):\n"
                                 f"{output}")
        self.attach(page)
        self.call("Runtime.enable")
        self.call("Page.enable")
        # The last "properties" messages, shown when a check about them
        # fails.
        self.frames = []
        # The last clicks, and in each page what the details panel showed
        # and when: printed when a click finds nothing.
        self.clicks = []
        self.call("Page.addScriptToEvaluateOnNewDocument", source=DETAILS_LOG)
        self.call("Network.enable")
        self.coverage_file = os.environ.get("PM_JS_COVERAGE")
        self.coverage = {}
        if self.coverage_file:
            self.call("Profiler.enable")
            self.call("Profiler.startPreciseCoverage", detailed=True)

    # Starts Chrome; returns its page target, or None after stopping it.
    def start(self, chrome, profile, attempt):
        port = free_port()
        args = [chrome, "--headless=new", f"--remote-debugging-port={port}",
                f"--user-data-dir={profile}", "--hide-scrollbars",
                "--no-first-run", "--window-size=1400,800"]
        # CI containers and Ubuntu 24.04 runners often block Chrome's sandbox.
        if os.environ.get("CI"):
            args.append("--no-sandbox")
        # Kept so a failed start can say why.
        self.log = open(os.path.join(profile, f"chrome-{attempt}.log"), "wb")
        self.proc = subprocess.Popen(
            args + ["about:blank"],
            stdout=subprocess.DEVNULL, stderr=self.log)
        page = None
        end = time.time() + 30
        while page is None and time.time() < end and self.proc.poll() is None:
            try:
                targets = json.load(urllib.request.urlopen(
                    f"http://127.0.0.1:{port}/json/list"))
                page = next(t for t in targets if t["type"] == "page")
            except Exception:
                time.sleep(0.1)
        if page is None:
            code = self.proc.poll()
            self.proc.kill()
            self.proc.wait()
            self.log.close()
            self.state = (f"exited with code {code}" if code is not None
                          else "no answer within 30 s")
        self.port = port
        return page

    def attach(self, page):
        self.target = page["id"]
        self.ws = WebSocket(page["webSocketDebuggerUrl"])
        self.next_id = 0
        self.errors = []
        self.frames = []
        self.clicks = []
        self.coverage_file = None

    # A tab this page opened, whose address ends with end, to control like
    # this one; close it with close_tab().
    def other_tab(self, end, timeout=10):
        deadline = time.time() + timeout
        while time.time() < deadline:
            targets = json.load(urllib.request.urlopen(
                f"http://127.0.0.1:{self.port}/json/list"))
            found = [t for t in targets if t["type"] == "page" and
                     t["id"] != self.target and t["url"].endswith(end)]
            if found:
                tab = Browser.__new__(Browser)
                tab.port = self.port
                tab.attach(found[0])
                tab.call("Runtime.enable")
                tab.call("Page.enable")
                return tab
            time.sleep(0.1)
        raise AssertionError(f"no tab opened at ...{end}")

    def close_tab(self):
        urllib.request.urlopen(
            f"http://127.0.0.1:{self.port}/json/close/{self.target}").read()
        self.ws.close()

    def call(self, method, **params):
        # Coverage is per document: kept before the page is replaced.
        if method in ("Page.navigate", "Page.reload") and self.coverage_file:
            self.take_coverage()
        self.next_id += 1
        self.ws.send(json.dumps({"id": self.next_id, "method": method,
                                 "params": params}))
        while True:
            msg = json.loads(self.ws.recv())
            if msg.get("method") == "Runtime.exceptionThrown":
                details = msg["params"]["exceptionDetails"]
                self.errors.append(details.get("exception", {})
                                   .get("description", details.get("text")))
            elif msg.get("method") == "Network.webSocketFrameReceived":
                data = msg["params"]["response"]["payloadData"]
                if data.startswith('{"type":"properties"'):
                    self.frames = self.frames[-11:] + [data]
            elif (msg.get("method") == "Runtime.consoleAPICalled"
                  and msg["params"]["type"] in ("error", "warning")):
                self.errors.append(" ".join(
                    str(a.get("value", a.get("description")))
                    for a in msg["params"]["args"]))
            if msg.get("id") == self.next_id:
                if "error" in msg:
                    raise RuntimeError(msg["error"])
                return msg["result"]

    def eval(self, expression):
        result = self.call("Runtime.evaluate", expression=expression,
                           returnByValue=True, awaitPromise=True)
        if "exceptionDetails" in result:
            raise RuntimeError(result["exceptionDetails"])
        return result["result"].get("value")

    # Errors count as "not yet": right after a reload the page may not have
    # its elements.
    def wait(self, expression, timeout=10):
        end = time.time() + timeout * SLOW
        while time.time() < end:
            try:
                if self.eval(expression):
                    return True
            except RuntimeError:
                pass
            time.sleep(0.1)
        return False

    def click(self, selector):
        where = (f"(() => {{ const n = document.querySelector("
                 f"{json.dumps(selector)}); if (!n) return null; const r = "
                 "n.getBoundingClientRect(); const x = r.x + r.width / 2, "
                 "y = r.y + r.height / 2; const top = document"
                 ".elementFromPoint(x, y); return [x, y, !!top && (top === n "
                 "|| n.contains(top))]; })()")
        point = self.eval(where)
        # Not on top yet (a panel still being drawn there): wait for it, or
        # the click lands on what is under it.
        end = time.time() + 3
        while point and not point[2] and time.time() < end:
            time.sleep(0.05)
            point = self.eval(where)
        assert point, f"nothing matches {selector}\n{self.history()}"
        self.press(selector, point[:2])

    # Clicks at point, noting what was there.
    def press(self, what, point):
        under = self.eval(
            f"(n => n ? n.tagName + (n.id ? '#' + n.id : '') + "
            f"(n.getAttribute('class') ? '.' + n.getAttribute('class') : '') + "
            f"(n.closest('[data-id]') ? ' in ' + "
            f"n.closest('[data-id]').dataset.id : '') : 'nothing')"
            f"(document.elementFromPoint({point[0]}, {point[1]}))")
        self.clicks = self.clicks[-14:] + [
            f"{time.time():.2f} {what} at {point[0]:.0f},{point[1]:.0f}: "
            f"{under}"]
        for kind in ("mousePressed", "mouseReleased"):
            self.call("Input.dispatchMouseEvent", type=kind, x=point[0],
                      y=point[1], button="left", clickCount=1)

    def history(self):
        try:
            details = self.eval("JSON.stringify(window.detailsLog || [])")
            sockets = self.eval("JSON.stringify(window.socketLog || [])")
            state = self.eval(
                "JSON.stringify({hash: location.hash, connection: "
                "document.getElementById('connection')?.textContent, "
                "details: !document.getElementById('details')?.hidden})")
        except RuntimeError as e:
            details, state, sockets = "[]", f"cannot read: {e}", "[]"
        return ("last clicks:\n  " + "\n  ".join(self.clicks) +
                f"\npage: {state}\ndetails shown (time, element):\n  " +
                "\n  ".join(" ".join(map(str, d))
                             for d in json.loads(details or "[]")) +
                "\nWebSocket (time, event):\n  " +
                "\n  ".join(" ".join(map(str, d))
                             for d in json.loads(sockets or "[]")))

    # The live graph can move between finding an element and clicking it.
    def click_until(self, selector, condition, tries=3):
        for _ in range(tries):
            self.click(selector)
            if self.wait(condition, timeout=3):
                return True
        return False

    # Clicks the element an expression returns, at once (it may not last).
    def click_point(self, expression):
        assert self.try_click_point(expression), \
            f"nothing to click: {expression}\n{self.history()}"

    # As click_point; False if there is nothing to click.
    def try_click_point(self, expression):
        point = self.eval(
            f"(() => {{ const n = {expression}; if (!n) return null;"
            " const r = n.getBoundingClientRect();"
            " return [r.x + r.width / 2, r.y + r.height / 2]; })()")
        if point:
            self.press(expression[:60], point)
        return bool(point)

    # Drags the element a selector matches by (dx, dy) in small steps.
    def drag(self, selector, dx, dy, steps=10):
        point = self.eval(
            f"(() => {{ const n = document.querySelector({json.dumps(selector)});"
            " if (!n) return null; const r = n.getBoundingClientRect();"
            " return [r.x + 20, r.y + r.height / 2]; })()")
        assert point, f"nothing matches {selector}"
        x, y = point
        self.call("Input.dispatchMouseEvent", type="mousePressed", x=x, y=y,
                  button="left", clickCount=1)
        for i in range(1, steps + 1):
            self.call("Input.dispatchMouseEvent", type="mouseMoved",
                      x=x + dx * i / steps, y=y + dy * i / steps,
                      button="left", buttons=1)
        self.call("Input.dispatchMouseEvent", type="mouseReleased",
                  x=x + dx, y=y + dy, button="left", clickCount=1)

    # Moves the pointer over the element an expression returns until the
    # condition holds: the live graph can be redrawn under the pointer.
    def hover_until(self, expression, condition, tries=3):
        for _ in range(tries):
            point = self.eval(
                f"(() => {{ const n = {expression}; if (!n) return null;"
                " const r = n.getBoundingClientRect();"
                " return [r.x + r.width / 2, r.y + r.height / 2]; })()")
            assert point, f"nothing to hover: {expression}"
            under = self.eval(
                f"(n => n ? n.tagName + (n.getAttribute('class') ? '.' + "
                f"n.getAttribute('class') : '') : 'nothing')"
                f"(document.elementFromPoint({point[0]}, {point[1]}))")
            self.clicks = self.clicks[-14:] + [
                f"{time.time():.2f} hover {expression[:40]} at "
                f"{point[0]:.0f},{point[1]:.0f}: {under}"]
            # Away first, so that coming back is a new hover.
            self.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)
            self.call("Input.dispatchMouseEvent", type="mouseMoved",
                      x=point[0], y=point[1])
            if self.wait(condition, timeout=3):
                return True
        return False

    # Moves the mouse to the middle of the element an expression returns.
    def hover(self, expression):
        point = self.eval(
            f"(() => {{ const n = {expression}; if (!n) return null;"
            " const r = n.getBoundingClientRect();"
            " return [r.x + r.width / 2, r.y + r.height / 2]; })()")
        assert point, f"nothing to hover: {expression}"
        self.call("Input.dispatchMouseEvent", type="mouseMoved", x=point[0],
                  y=point[1])

    # Chooses a file for an <input type="file">, as a person would.
    # path: one file, or a list of files chosen together.
    def set_file(self, selector, path):
        root = self.call("DOM.getDocument")["root"]["nodeId"]
        node = self.call("DOM.querySelector", nodeId=root,
                         selector=selector)["nodeId"]
        self.call("DOM.setFileInputFiles",
                  files=path if isinstance(path, list) else [path],
                  nodeId=node)

    def screenshot(self, path):
        data = self.call("Page.captureScreenshot")["data"]
        with open(path, "wb") as f:
            f.write(base64.b64decode(data))

    # Counts per character of each script: nested ranges come after the
    # ones they are in, and override them.
    def take_coverage(self):
        result = self.call("Profiler.takePreciseCoverage")["result"]
        for script in result:
            path = urllib.parse.urlparse(script["url"]).path
            # The page's files are flat in web/, also when served under
            # /pipeline-monitor/ as on the site.
            name = path.rsplit("/", 1)[-1]
            if not name.endswith(".js") or "/vendor/" in path:
                continue
            ranges = sorted((r for f in script["functions"]
                             for r in f["ranges"]),
                            key=lambda r: (r["startOffset"], -r["endOffset"]))
            counts = {}
            for r in ranges:
                for i in range(r["startOffset"], r["endOffset"]):
                    counts[i] = r["count"]
            ran = self.coverage.setdefault(name, set())
            ran.update(i for i, c in counts.items() if c > 0)

    def write_coverage(self, web_dir):
        lines_out = []
        for name in sorted(self.coverage):
            with open(os.path.join(web_dir, name), encoding="utf-8") as f:
                source = f.read()
            ran = self.coverage[name]
            missed, total, offset = [], 0, 0
            for number, line in enumerate(source.split("\n"), 1):
                code = line.strip()
                start = offset + len(line) - len(line.lstrip())
                offset += len(line) + 1
                if not code or code.startswith(("//", "*", "/*")) or \
                        code in ("}", "});", "};", ")", ");", "]", "];"):
                    continue
                total += 1
                if not any(i in ran for i in range(start, start + len(code))):
                    missed.append(number)
            share = 100 * (total - len(missed)) / total if total else 100
            spans = []
            for n in missed:
                if spans and spans[-1][1] == n - 1:
                    spans[-1][1] = n
                else:
                    spans.append([n, n])
            lines_out.append(f"{name:14} {total - len(missed):5}/{total:<5} "
                             f"{share:5.1f}%  " + ",".join(
                                 str(a) if a == b else f"{a}-{b}"
                                 for a, b in spans))
        with open(self.coverage_file, "w") as f:
            f.write("\n".join(lines_out) + "\n")

    def close(self):
        if self.coverage_file:
            self.take_coverage()
            self.write_coverage(os.path.join(
                os.path.dirname(os.path.abspath(__file__)), "..", "web"))
        self.ws.close()
        self.proc.terminate()
        self.proc.wait()
        self.log.close()


# In each page: the element the details panel shows (null: none), each time
# it changes, with the time.
DETAILS_LOG = """
window.detailsLog = [];
window.socketLog = [];
(() => {
  const Real = window.WebSocket;
  const note = (what) => {
    window.socketLog = window.socketLog.slice(-19)
      .concat([[(Date.now() / 1000).toFixed(2), what]]);
  };
  window.WebSocket = function (url, protocols) {
    const ws = new Real(url, protocols);
    note("connect " + url);
    ws.addEventListener("open", () => note("open"));
    ws.addEventListener("close", (e) => note(`close ${e.code} ${e.reason}`));
    return ws;
  };
  window.WebSocket.prototype = Real.prototype;
  Object.assign(window.WebSocket, { CONNECTING: 0, OPEN: 1, CLOSING: 2,
    CLOSED: 3 });
})();
document.addEventListener("DOMContentLoaded", () => {
  const details = document.getElementById("details");
  if (!details)
    return;
  let last;
  new MutationObserver(() => {
    const now = details.hidden ? null
      : details.querySelector("h2")?.textContent ?? null;
    if (now !== last) {
      last = now;
      window.detailsLog = window.detailsLog.slice(-19)
        .concat([[(Date.now() / 1000).toFixed(2), now]]);
    }
  }).observe(details, { childList: true, subtree: true, attributes: true });
});
"""


# Recordings of the test runs go here, not to the user's folder.
RECORDINGS = tempfile.mkdtemp(prefix="pm-ui-rec-")


# wait: the program starts only once a page is connected; extra: more
# tracer options.
def start_server(serve, pipeline, *args, debug=None, port=0, wait=False,
                 extra="", env_extra=None):
    # In GST_TRACERS a backslash escapes: Windows paths use "/".
    folder = RECORDINGS.replace("\\", "/")
    options = f'port={port},recordings="{folder}"' + \
        (",wait=true" if wait else "") + (f",{extra}" if extra else "")
    env = dict(os.environ, GST_TRACERS=f"pipeline-monitor({options})",
               **(env_extra or {}))
    if debug:
        env["GST_DEBUG"] = debug
    proc = subprocess.Popen([serve, *args, pipeline], env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                            text=True)
    found = {}
    # The last lines it printed, shown when a check fails.
    proc.lines = []

    def read():
        for line in proc.stderr:
            proc.lines = proc.lines[-199:] + [line.rstrip()]
            m = re.match(r"pipeline-monitor: (http://\S+)", line)
            if m and "url" not in found:
                found["url"] = m.group(1)

    threading.Thread(target=read, daemon=True).start()
    # The first run after a build can spend a while scanning plugins.
    end = time.time() + 60
    while "url" not in found and time.time() < end:
        time.sleep(0.05)
    assert "url" in found, "server did not report its address"
    return proc, found["url"]


def element_selector(name):
    return ("[...document.querySelectorAll('#graph .node')]"
            ".find(n => n.querySelector(':scope > .name')?.textContent === "
            f"{json.dumps(name)})")


def check(browser, url):
    browser.call("Page.navigate", url=url)
    if not browser.wait(f"{NODES} > 0"):
        status = browser.eval("document.getElementById('connection')"
                              "?.textContent")
        raise AssertionError(f"graph was not drawn: connection {status!r}, "
                             f"errors {browser.errors}")
    assert browser.eval("document.getElementById('welcome').hidden"), \
        "the site's welcome on the live page"
    assert browser.eval("document.getElementById('connection').textContent") \
        == "connected"
    assert browser.eval("document.getElementById('empty').hidden")

    # The About box under the name: maker and links, closed by Esc and by
    # a click elsewhere.
    about = "document.getElementById('about')"
    browser.click("#brand")
    assert browser.wait(f"!{about}.hidden"), "About box did not open"
    assert browser.eval(f"{about}.querySelector('a[href=\"https://"
                        "imaginarybit.com\"]') !== null")
    assert browser.eval("document.getElementById('about-feedback')"
                        ".getAttribute('href') === 'https://github.com/"
                        "imgbit/pipeline-monitor/discussions'"), \
        "no Questions and feedback link in About"
    browser.call("Input.dispatchKeyEvent", type="keyDown", key="Escape")
    assert browser.wait(f"{about}.hidden"), "Esc did not close About"
    browser.click("#brand")
    assert browser.wait(f"!{about}.hidden")
    browser.click("#graph")
    assert browser.wait(f"{about}.hidden"), "a click elsewhere did not close it"

    mq = browser.eval(f"{element_selector('multiqueue0')}?.dataset.id")
    assert mq, "multiqueue0 not drawn"
    assert browser.click_until(
        f'#graph .node[data-id="{mq}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'multiqueue0'"), \
        "details panel did not open"
    assert browser.wait("(n => n && getComputedStyle(n).display === 'none')("
                        "document.querySelector('#details .dot-note'))"), \
        "the .dot note shows for a live program"

    assert browser.eval(AUTO_FIT) == "false", "auto-fit still on after a click"
    view = browser.eval(TRANSFORM)
    count = browser.eval(NODES)
    assert browser.wait(f"{NODES} !== {count}"), "graph did not update live"
    assert browser.eval(TRANSFORM) == view, "view moved after the user clicked"

    assert browser.click_until(
        '.toggle[data-path$="parsebin0"] rect',
        "!!document.querySelector('#graph .node.collapsed')"), \
        "bin did not collapse"
    assert not browser.eval(f"!!{element_selector('typefind')}"), \
        "children of a collapsed bin are still drawn"

    browser.click("#auto-fit")
    assert browser.wait(f"{AUTO_FIT} === 'true'"), "auto-fit did not turn on"
    # A branch coming and going no longer changes the zoom (keepPlaces),
    # so check that the fit follows the window.
    view = browser.eval(TRANSFORM)
    browser.call("Emulation.setDeviceMetricsOverride", width=1000, height=700,
                 deviceScaleFactor=1, mobile=False)
    assert browser.wait(f"{TRANSFORM} !== {json.dumps(view)}"), \
        "auto-fit did not follow the window"
    browser.call("Emulation.clearDeviceMetricsOverride")
    # The wheel zooms where the pointer is, and stops auto-fit.
    view = browser.eval(TRANSFORM)
    browser.call("Input.dispatchMouseEvent", type="mouseWheel", x=400, y=300,
                 deltaX=0, deltaY=-240)
    assert browser.wait(f"{TRANSFORM} !== {json.dumps(view)} && "
                        f"{AUTO_FIT} === 'false'"), "the wheel did not zoom"
    # Dragging the graph moves it and selects no text (Safari did), and the
    # wheel still zooms after the drag.
    assert browser.eval(
        "(t => { const e = new Event('selectstart', {bubbles: true, "
        "cancelable: true}); t.dispatchEvent(e); return e.defaultPrevented; })"
        "(document.querySelector('#graph .node text'))"), \
        "a text selection can start on the graph"
    view = browser.eval(TRANSFORM)
    browser.call("Input.dispatchMouseEvent", type="mousePressed", x=400,
                 y=300, button="left", clickCount=1)
    for step in range(1, 6):
        browser.call("Input.dispatchMouseEvent", type="mouseMoved",
                     x=400 - 20 * step, y=300, button="left", buttons=1)
    browser.call("Input.dispatchMouseEvent", type="mouseReleased", x=300,
                 y=300, button="left", clickCount=1)
    assert browser.wait(f"{TRANSFORM} !== {json.dumps(view)}"), \
        "dragging did not move the graph"
    assert browser.eval("String(getSelection()) === ''"), \
        "dragging selected text: " + browser.eval("String(getSelection())")
    view = browser.eval(TRANSFORM)
    browser.call("Input.dispatchMouseEvent", type="mouseWheel", x=400, y=300,
                 deltaX=0, deltaY=-240)
    assert browser.wait(f"{TRANSFORM} !== {json.dumps(view)}"), \
        "the wheel did not zoom after a drag"

    browser.call("Page.reload")
    assert browser.wait("!!document.querySelector('#graph .node.collapsed')"), \
        "collapsed bin not remembered after reload"
    assert browser.eval(f"{AUTO_FIT} === 'true'"), \
        "auto-fit not back on after zooming and a reload"
    assert browser.click_until(
        '.toggle[data-path$="parsebin0"] rect',
        "!document.querySelector('#graph .node.collapsed')"), \
        "bin did not expand"

    # Auto-fit turned off with its button stays off after a reload (the
    # graph is fitted once).
    if browser.eval(f"{AUTO_FIT} === 'false'"):
        browser.click("#auto-fit")
    assert browser.wait(f"{AUTO_FIT} === 'true'")
    browser.click("#auto-fit")
    assert browser.wait(f"{AUTO_FIT} === 'false'")
    browser.call("Page.reload")
    assert browser.wait(f"!!{element_selector('queue0')}", timeout=10)
    time.sleep(1)
    assert browser.eval(f"{AUTO_FIT} === 'false'"), \
        "auto-fit off not remembered after reload"
    assert browser.eval(
        "(g => { const r = g.getBoundingClientRect(), s = document."
        "getElementById('graph').getBoundingClientRect(); return r.width > 0 "
        "&& r.left >= s.left - 1 && r.right <= s.right + 1 && "
        "r.top >= s.top - 1 && r.bottom <= s.bottom + 1; })"
        "(document.querySelector('#graph > g'))"), \
        "the graph was not fitted after reload"
    browser.click("#auto-fit")
    assert browser.wait(f"{AUTO_FIT} === 'true'")
    browser.call("Page.reload")
    assert browser.wait(f"!!{element_selector('queue0')}", timeout=10)
    assert browser.wait(f"{AUTO_FIT} === 'true'")

    counts = set()
    end = time.time() + 5
    while time.time() < end:
        counts.add(browser.eval(NODES))
        time.sleep(0.2)
    assert len(counts) > 1, f"graph did not update live: {counts}"

    check_log(browser)
    check_held_click(browser)
    check_caps(browser)
    check_units(browser)
    check_levels_label(browser)
    check_places(browser)
    check_levels(browser)
    check_properties(browser)
    check_element_pins(browser)
    check_latency(browser)
    check_charts_live(browser)
    # The test pipeline is healthy.
    assert browser.wait("!document.querySelector('#problems-counter .count')"
                        " && document.getElementById('problems-counter')"
                        ".textContent === 'Problems'"), \
        "problems found in a healthy pipeline"
    check_pins(browser)
    check_paths(browser)

    browser.call("Emulation.setDeviceMetricsOverride", width=390, height=760,
                 deviceScaleFactor=1, mobile=True)
    time.sleep(0.3)
    assert not browser.eval("document.documentElement.scrollWidth > innerWidth")
    browser.call("Emulation.clearDeviceMetricsOverride")

    assert not browser.errors, f"errors in the page: {browser.errors}"


# Closes the details panel and waits until it is gone: the page hides it a
# moment after the click, and a selection made before then is lost.
def close_details(browser):
    browser.click("#details .close")
    assert browser.wait("document.getElementById('details').hidden"), \
        f"the details panel did not close\n{browser.history()}"


PANELS = {"log": "log", "problems": "findings", "recordings": "recordings",
          "performance": "performance", "charts": "charts"}


# Opens a bottom panel, also if it is open already (the page keeps the open
# one across reloads).
def open_panel(browser, name):
    panel = f"document.getElementById('{PANELS[name]}-panel')"
    if browser.eval(f"{panel}.hidden"):
        browser.click(f"#{name}-counter")
    # What was where, if it does not open.
    state = (f"JSON.stringify({{button: (b => b && [b.getBoundingClientRect()"
             f".toJSON(), getComputedStyle(b).display, b.ariaPressed])("
             f"document.getElementById('{name}-counter')), window: "
             f"[innerWidth, innerHeight], hidden: {panel}?.hidden}})")
    assert browser.wait(f"!{panel}.hidden"), \
        f"{name} panel did not open: {browser.eval(state)}\n" \
        f"{browser.history()}"


def close_panel(browser, name):
    if not browser.eval(f"document.getElementById('{PANELS[name]}-panel')"
                        ".hidden"):
        browser.click(f"#{PANELS[name]}-close")


# A click on the details panel is not lost when the page updates while
# the button is pressed (the example changes its graph every 2 s): the
# panel waits for the release.
def check_held_click(browser):
    node = browser.eval(f"{element_selector('t')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 't'",
        tries=5), "could not select t"
    close = "document.querySelector('#details .close')"
    # The button actually pressed: the panel may be redrawn between finding
    # the button and the press, and then the press lands on the new one.
    browser.eval("window.heldClose = null; document.addEventListener("
                 "'pointerdown', e => { window.heldClose = e.target.closest("
                 "'.close'); }, { capture: true, once: true })")
    where = (f"(b => {{ const r = b.getBoundingClientRect(); const x = r.x + "
             f"r.width / 2, y = r.y + r.height / 2; const top = document"
             f".elementFromPoint(x, y); return [x, y, top === b || "
             f"b.contains(top)]; }})({close})")
    end = time.time() + 3
    x, y, on_top = browser.eval(where)
    while not on_top and time.time() < end:
        time.sleep(0.05)
        x, y, on_top = browser.eval(where)
    browser.call("Input.dispatchMouseEvent", type="mousePressed", x=x, y=y,
                 button="left", clickCount=1)
    assert browser.eval("!!window.heldClose"), "the press missed the button"
    time.sleep(4.5)
    assert browser.eval(f"{close} === window.heldClose && "
                        "window.heldClose.isConnected"), \
        "the panel was rebuilt under a pressed button"
    browser.call("Input.dispatchMouseEvent", type="mouseReleased", x=x, y=y,
                 button="left", clickCount=1)
    assert browser.wait("document.getElementById('details').hidden"), \
        f"the held click was lost\n{browser.history()}"


# The server runs "serve --warnings": the tee "t" posts a warning each time
# a branch is added or removed (every two seconds).
def check_log(browser):
    counter = "document.getElementById('log-counter')"
    rows = "document.querySelectorAll('#log-rows .log-row').length"
    tee = element_selector("t")
    badge = f"{tee}?.querySelector('.badge')"

    assert browser.wait(f"!!{counter}.querySelector('.count.warning')"), \
        "warning count did not appear"
    assert browser.eval(f"{counter}.title.includes('warning')")
    assert browser.wait(f"!!{badge}"), "no badge on the tee"

    open_panel(browser, "log")
    assert browser.wait("!document.getElementById('log-panel').hidden"), \
        "log panel did not open"
    assert browser.wait(f"{rows} > 0"), "no rows in the log panel"
    assert browser.eval("document.querySelector('#log-rows .log-path')"
                        ".textContent") == "t"
    assert browser.eval("document.querySelector('#log-rows .log-path')"
                        ".title.startsWith('pipeline0/t')")

    browser.click("#log-rows .log-path")
    assert browser.wait("document.querySelector('#details h2')?.textContent"
                        " === 't'"), "clicking a row did not select the tee"

    # The panel may still be filling in and move the button under the
    # click: clicked again until it takes. If it never does, show what
    # happened: the clicks, and when the details changed.
    assert browser.click_until("#details .mute-toggle", f"{rows} === 0"), \
        f"muted rows still shown\n{browser.history()}"
    assert browser.wait(f"{badge}?.classList.contains('muted')"), \
        "badge not shown as muted"
    browser.call("Page.reload")
    assert browser.wait(f"{badge}?.classList.contains('muted')"), \
        "mute not remembered after reload"
    assert browser.wait("!document.getElementById('log-panel').hidden"), \
        "the open panel not kept after reload"
    # The list is drawn again when the log arrives: click until it works.
    assert browser.click_until("#log-muted .unmute", f"{rows} > 0"), \
        "unmuting did not bring rows back"

    browser.click("#log-clear")
    # A new warning may arrive at any time: check both at once.
    assert browser.wait(f"{rows} === 0"
                        f" && !{counter}.querySelector('.count')"), \
        "clear did not empty the panel and the count: " + browser.eval(
            f"`rows ${{{rows}}}, count '${{{counter}.textContent}}'`")
    assert browser.wait(f"{rows} > 0", timeout=6), \
        "new warnings did not appear after clear"
    assert browser.eval("document.querySelector('#log-rows .log-count')"
                        ".textContent") == "", "count did not restart at clear"
    close_panel(browser, "log")


CAPS_SUMMARIES = [
    ("video/x-raw, format=(string)I420, width=(int)1280, height=(int)720, "
     "framerate=(fraction)30/1", "video/x-raw I420 1280×720 30/1"),
    ("audio/x-raw, format=(string)S16LE, layout=(string)interleaved, "
     "rate=(int)44100, channels=(int)2", "audio/x-raw S16LE 44100 Hz 2 ch"),
    ("video/x-h264, stream-format=(string)avc, alignment=(string)au, "
     "width=(int)640, height=(int)480", "video/x-h264 avc au 640×480"),
    ("video/x-raw(memory:GLMemory), format=(string)RGBA, width=(int)1920, "
     "height=(int)1080, framerate=(fraction)0/1",
     "video/x-raw(GLMemory) RGBA 1920×1080"),
    ("video/x-raw(memory:SystemMemory), format=(string)NV12, width=(int)2, "
     "height=(int)2", "video/x-raw NV12 2×2"),
    ("image/jpeg", "image/jpeg"),
    ("", ""),
]

# parseCaps: commas inside lists, arrays and quotes stay in the value.
CAPS_FIELDS = [
    ('video/x-raw, format=(string){ I420, NV12 }, width=(int)2',
     [["format", "{ I420, NV12 }"], ["width", "2"]]),
    ('audio/x-opus, streamheader=(buffer)< 4f70, 4f71 >, name=(string)"a, b"',
     [["streamheader", "< 4f70, 4f71 >"], ["name", "a, b"]]),
]


def check_caps(browser):
    labels = "document.querySelectorAll('#graph .edge-label').length"
    switch = "document.getElementById('caps-labels').getAttribute('aria-pressed')"

    got = browser.eval("import('./caps.js').then(m => " +
                       json.dumps([c for c, _ in CAPS_SUMMARIES]) +
                       ".map(m.summarizeCaps))")
    assert got == [s for _, s in CAPS_SUMMARIES], f"caps summaries: {got}"
    got = browser.eval("import('./caps.js').then(m => " +
                       json.dumps([c for c, _ in CAPS_FIELDS]) +
                       ".map((c) => m.parseCaps(c).fields))")
    assert got == [f for _, f in CAPS_FIELDS], f"caps fields: {got}"

    tee = element_selector("t")
    tee_id = browser.eval(f"{tee}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{tee_id}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 't'"), \
        "could not select the tee"
    assert browser.wait("document.querySelector('#details .caps-toggle')"
                        "?.textContent.startsWith('video/x-raw')"), \
        "no caps in the details panel"
    full = "document.querySelector('#details tr.caps-full')"
    browser.click("#details .caps-toggle")
    assert browser.wait(f"{full}?.textContent.includes('width')"), \
        "full caps did not open"
    browser.click("#details .caps-toggle")
    assert browser.wait(f"!{full}"), "full caps did not close"

    tip = "document.querySelector('.tooltip')"
    pad = (f"{tee}?.querySelector('.pad[data-port]')")
    browser.hover(pad)
    assert browser.wait(f"!{tip}.hidden && {tip}.textContent.includes('t:sink')"
                        f" && {tip}.querySelector('.caps-media')"
                        "?.textContent.startsWith('video/x-raw')"), \
        "no pad tooltip with caps"
    assert browser.eval(f"{tip}.textContent.includes('click to pin')"), \
        "the live pad tooltip does not offer pinning"
    assert browser.eval(f"{tip}.textContent.includes('modepush')"), \
        "no mode in the pad tooltip"
    browser.hover("[...document.querySelectorAll('#graph .edge-hit')]"
                  ".find(p => p.dataset.edge)")
    assert browser.wait(f"!{tip}.hidden && {tip}.textContent.includes('→')"), \
        "no link tooltip"
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)
    assert browser.wait(f"{tip}.hidden"), "tooltip did not hide"

    assert browser.eval(labels) == 0, "caps labels shown with the switch off"
    browser.click("#caps-labels")
    assert browser.wait(f"{switch} === 'true' && {labels} > 0"), \
        "caps switch did not show labels"
    browser.call("Page.reload")
    assert browser.wait(f"{switch} === 'true' && {labels} > 0"), \
        "caps switch not remembered after reload"
    browser.click("#caps-labels")
    assert browser.wait(f"{switch} === 'false' && {labels} === 0"), \
        "caps switch did not hide labels"


UNITS = [
    ("formatStamp", 4802684583, "auto", "0:00:04.802684583"),
    ("formatStamp", 3723000000001, "auto", "1:02:03.000000001"),
    ("formatStamp", 4802684583, "ms", "4802.685 ms"),
    ("formatStamp", None, "auto", "—"),
    ("formatSpan", 850, "auto", "850 ns"),
    ("formatSpan", 850000, "auto", "850.0 µs"),
    ("formatSpan", 33333333, "auto", "33.3 ms"),
    ("formatSpan", -12400000, "auto", "-12.4 ms"),
    ("formatSpan", 2500000000, "auto", "2.500 s"),
    ("formatSpan", 33333333, "ns", "33333333 ns"),
    ("formatSpan", 33333333, "s", "0.033333 s"),
    ("formatBytes", 115200, None, "112.5 KiB"),
]


LEVELS = [
    (233333334 / 233333332, "100 %", "full"),
    (0.996, "100 %", "full"),
    (1.3, "130 %", "full"),
    (0.8, "80 %", "high"),
    (0.746, "75 %", "high"),
    (0.5, "50 %", "ok"),
]


def check_levels_label(browser):
    got = browser.eval("import('./levels.js').then(m => " +
                       json.dumps([r for r, _, _ in LEVELS]) +
                       ".map((r) => [m.percent(r), m.fillClass(r)]))")
    assert got == [[p, c] for _, p, c in LEVELS], f"level labels: {got}"


def check_units(browser):
    got = browser.eval("import('./units.js').then(m => " +
                       json.dumps([[f, v, u] for f, v, u, _ in UNITS]) +
                       ".map(([f, v, u]) => m[f](v, u)))")
    assert got == [s for *_, s in UNITS], f"units: {got}"
    # Cards: to the millisecond (the exact value in the tooltip).
    short = browser.eval("import('./units.js').then(m => [m.formatStamp("
                         "4802684583, 'auto', true), m.formatStamp("
                         "-3723000000001, 'auto', true)])")
    assert short == ["0:00:04.802", "-1:02:03.000"], short


# keepPlaces: two unconnected parts; the upper one shrinks (a branch goes
# away), the lower one must stay where it was.
PLACES = """
import('./layout.js').then(({ keepPlaces }) => {
  const make = (lowerY) => ({
    width: 300, height: lowerY + 60,
    children: [
      { id: 'a', x: 10, y: 10, width: 50, height: 30,
        ports: [{ id: 'pa', x: 60, y: 20 }] },
      { id: 'b', x: 100, y: 10, width: 50, height: 30,
        ports: [{ id: 'pb', x: 100, y: 20 }] },
      { id: 'c', x: 10, y: lowerY, width: 50, height: 30, ports: [] },
    ],
    edges: [{ sources: ['pa'], targets: ['pb'], sections: [{
      startPoint: { x: 60, y: 20 }, endPoint: { x: 100, y: 20 } }] }],
  });
  const memory = { tops: new Map() };
  const first = make(120);
  keepPlaces(first, memory);
  const second = make(60);
  keepPlaces(second, memory);
  const third = make(200);
  keepPlaces(third, memory);
  return [first.children[2].y, second.children[2].y, second.height,
          second.children[0].y, second.edges[0].sections[0].startPoint.y,
          third.children[2].y];
})"""


def check_places(browser):
    got = browser.eval(PLACES)
    assert got == [120, 120, 180, 10, 20, 200], f"keepPlaces: {got}"


def check_levels(browser):
    times = "document.getElementById('pipeline-times')"
    assert browser.wait(f"!{times}.hidden && "
                        f"{times}.textContent.includes('running 0:')"), \
        "no pipeline times in the header"
    assert browser.wait("document.querySelectorAll('#graph .level-fill')"
                        ".length >= 2"), "no fill bars on queues"
    # The clock's name in the tooltip, not the header's text.
    assert browser.eval(f"!{times}.textContent.includes('clock') && "
                        f"{times}.dataset.tip.startsWith('clock ')"), \
        "clock: " + str(browser.eval(f"{times}.textContent + ' | ' + "
                                     f"{times}.dataset.tip"))

    queue = element_selector("queue0")
    tip = "document.querySelector('.tooltip')"
    browser.hover(f"{queue}?.querySelector('rect.box')")
    assert browser.wait(f"!{tip}.hidden && "
                        f"{tip}.textContent.includes('queue0 (queue)') && "
                        f"{tip}.textContent.includes('overruns')"), \
        "no queue tooltip"
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)

    # The level text sits on the queue; a click there selects the queue.
    assert browser.eval(
        "[...document.querySelectorAll('#graph .level-text')].every(t => {"
        " const r = t.getBoundingClientRect();"
        " const n = document.elementFromPoint(r.x + r.width / 2,"
        " r.y + r.height / 2);"
        " return !!n?.closest('.node[data-level]'); })"), \
        "the level text takes clicks meant for the queue"
    qid = browser.eval(f"{queue}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{qid}"] > rect.box',
        "document.querySelector('#details .queue-levels')"
        "?.textContent.includes('underruns')"), "no queue details"


# Hovers a value marked for charting and clicks its chart button; for a
# value of several numbers, then the one named choose in its menu.
def chart_value(browser, selector, choose=None):
    browser.eval(f"document.querySelector({json.dumps(selector)})"
                 ".dispatchEvent(new PointerEvent('pointerover', "
                 "{bubbles: true}))")
    add = "document.querySelector('.chart-add-value')"
    assert browser.wait(f"!{add}.hidden"), f"no chart button on {selector}"
    # Clicked at once: a real mouse elsewhere would start its hide timer.
    browser.eval(f"{add}.click()")
    if choose is None:
        return
    menu = "[...document.querySelectorAll('.chart-menu button')]"
    assert browser.wait(f"{menu}.length > 0 && !document.querySelector("
                        "'.chart-menu').hidden"), "no menu of its numbers"
    assert browser.eval(f"{menu}.map(b => b.textContent).includes("
                        f"{json.dumps(choose)})"), \
        browser.eval(f"{menu}.map(b => b.textContent)")
    browser.eval(f"{menu}.find(b => b.textContent === {json.dumps(choose)})"
                 ".click()")


CHART = "document.getElementById('chart-canvas').dataset"
LEGEND = "[...document.querySelectorAll('#chart-legend .chart-series')]" \
    ".map(s => s.textContent.replace(/×$/, ''))"


# A file the charts offer (PNG or CSV): its name, type and text.
def chart_download(browser, button):
    browser.eval("window.offered = null; HTMLAnchorElement.prototype.click ="
                 " function () { window.offered = [this.href, this.download];"
                 " };")
    browser.click(button)
    assert browser.wait("!!window.offered"), f"{button}: nothing offered"
    return browser.eval(
        "fetch(window.offered[0]).then(async r => { const b = await r.blob();"
        " return {name: window.offered[1], type: b.type, size: b.size, "
        "text: /^text|svg/.test(b.type) ? await b.text() : ''}; })")


# Charts, live: a queue's fill over time; the window, pause; kept in the
# browser across a reload.
def check_charts_live(browser):
    # A saved setup this page does not fully know (another version, or
    # edited): what it knows is kept, the rest left out.
    browser.eval("localStorage.setItem('pipeline-monitor.charts', "
                 "JSON.stringify({tabs: [{name: 'old', series: ["
                 "'queue|pipeline0/queue0|0|time', 'gone|x|0|y', 7]}, null, "
                 "{series: 'no'}], active: 'two', window: 12345}))")
    browser.call("Page.reload")
    assert browser.wait(f"!!{element_selector('queue0')}", timeout=10)
    open_panel(browser, "charts")
    assert browser.wait(f"{LEGEND}.join() === 'queue0 time (ms)'"), \
        browser.eval(LEGEND)
    assert browser.eval("[...document.querySelectorAll('.chart-tab')]"
                        ".map(t => t.firstChild.textContent).join()") == \
        "old,chart 2", "the saved tabs"
    assert browser.wait("document.getElementById('chart-span').textContent"
                        ".startsWith('all (')"), "a bad saved span not left out"
    assert not browser.errors, browser.errors
    close_panel(browser, "charts")
    browser.eval("localStorage.removeItem('pipeline-monitor.charts')")
    browser.call("Page.reload")
    assert browser.wait(f"!!{element_selector('queue0')}", timeout=10)
    assert browser.eval("!document.getElementById('charts-counter').hidden"), \
        "no Charts button"
    open_panel(browser, "charts")
    assert browser.eval("!document.getElementById('chart-empty').hidden && "
                        "!!document.querySelector('#chart-empty svg')"), \
        "an empty chart does not show how to add a value"
    # Nothing to zoom, switch, clear or save yet.
    assert browser.eval("['chart-zoom-in', 'chart-zoom-out', 'chart-time', "
                        "'chart-clear', 'chart-png', 'chart-svg', "
                        "'chart-csv'].every(id => document.getElementById(id)"
                        ".disabled)"), "chart buttons enabled with no chart"
    close_panel(browser, "charts")
    qid = browser.eval(f"{element_selector('queue0')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{qid}"] > rect.box',
        "!!document.querySelector('#details .queue-levels dd[data-chart]')")
    # A level with a limit: itself, or how full.
    menu = "[...document.querySelectorAll('.chart-menu button')]" \
        ".map(b => b.textContent)"
    chart_value(browser, "#details .queue-levels dd[data-chart*='|buffers']",
                "queue0 buffers")
    assert browser.eval(menu) == ["queue0 buffers",
                                  "queue0 buffers, of its limit",
                                  "all of them"], browser.eval(menu)
    assert browser.wait("!document.getElementById('charts-panel').hidden"), \
        "adding a value did not open the charts"
    assert browser.wait(f"{LEGEND}.join() === 'queue0 buffers (buffers)'"), \
        browser.eval(LEGEND)
    assert browser.wait(f"Number({CHART}.points) >= 4", timeout=10), \
        f"no points drawn: {browser.eval(f'JSON.stringify({CHART})')}"
    check_chart_zoom_live(browser)
    # Clear: the values start again; removed and added again: the same.
    browser.click("#chart-clear")
    assert browser.wait(f"Number({CHART}.points) <= 1")
    assert browser.wait(f"Number({CHART}.points) >= 3", timeout=10)
    browser.click("#chart-legend .chart-series-remove")
    assert browser.wait(f"{LEGEND}.length === 0")
    chart_value(browser, "#details .queue-levels dd[data-chart*='|buffers']",
                "queue0 buffers")
    assert browser.wait(f"{LEGEND}.length === 1")
    assert browser.eval(f"Number({CHART}.points) <= 1"), \
        "added again, it still has its old values"
    # Elapsed: from the first point.
    browser.click("#chart-time")
    assert browser.wait(f"{CHART}.zero !== ''"), "no zero for elapsed"
    assert browser.eval("document.getElementById('chart-time')"
                        ".textContent") == "axis: elapsed"
    browser.click("#chart-time")
    assert browser.wait(f"{CHART}.zero === ''")
    assert browser.eval("document.getElementById('chart-time')"
                        ".textContent") == "axis: time of day"
    # A value that gets nothing (not measured): "no data" after a few
    # seconds, with why.
    browser.eval("(d => { d.id = 'none-value'; d.dataset.chart = "
                 "'latency|pipeline0/queue0|0|avg'; d.textContent = 'x'; "
                 "document.body.append(d); })(document.createElement('span'))")
    chart_value(browser, "#none-value")
    item = ("[...document.querySelectorAll('#chart-legend .chart-series')]"
            ".find(s => s.textContent.startsWith('queue0 latency avg'))")
    assert browser.eval(f"!{item}.classList.contains('no-data')"), \
        "no data before it had time to come"
    assert browser.wait(f"{item}?.classList.contains('no-data')",
                        timeout=10), "a value with nothing not marked"
    assert browser.eval(f"{item}.querySelector('.chart-no-data').dataset"
                        ".tip") == "Only while it is measured"
    assert browser.eval(f"!{LEGEND}[0].includes('no data')"), \
        "a value with data marked as without"
    browser.eval(f"{item}.querySelector('.chart-series-remove').click()")
    browser.eval("document.getElementById('none-value').remove()")
    # A new chart is named at once; the field stays while the chart is
    # drawn again meanwhile ("no data" is looked at again after 5 s).
    browser.click("#chart-clear")
    browser.click("#chart-add")
    assert browser.wait("document.activeElement?.classList.contains("
                        "'chart-tab-input')"), "a new chart is not named"
    time.sleep(6)
    assert browser.eval("document.activeElement?.classList.contains("
                        "'chart-tab-input')"), "the name field went away"
    browser.eval("document.activeElement.value = 'mine'")
    browser.call("Input.dispatchKeyEvent", type="keyDown", key="Enter",
                 code="Enter", windowsVirtualKeyCode=13)
    assert browser.wait("document.querySelector('.chart-tab[aria-pressed="
                        "\"true\"]')?.textContent.startsWith('mine')"), \
        browser.eval("document.getElementById('chart-tabs').textContent")
    browser.click(".chart-tab[aria-pressed=\"true\"] .chart-tab-close")
    assert browser.wait("document.querySelectorAll('.chart-tab').length "
                        "=== 1")
    # The setup comes back after a reload; the points start again.
    browser.call("Page.reload")
    assert browser.wait(f"!!{element_selector('queue0')}", timeout=10)
    open_panel(browser, "charts")
    assert browser.wait(f"{LEGEND}.join() === 'queue0 buffers (buffers)'"), \
        "the chart is not kept after a reload"
    assert browser.eval("document.getElementById('chart-span').textContent"
                        ".startsWith('last ')"), "the span is not kept"
    browser.click("#chart-legend .chart-series-remove")
    assert browser.wait(f"{LEGEND}.length === 0"), browser.eval(
        "(b => { const r = b.getBoundingClientRect(); const t = document."
        "elementFromPoint(r.x + r.width / 2, r.y + r.height / 2); return "
        "JSON.stringify([r, t?.outerHTML.slice(0, 120)]); })(document."
        "querySelector('#chart-legend .chart-series-remove'))")
    close_panel(browser, "charts")


# Drags across the chart from one share of its plot to another.
def chart_drag(browser, a, b, shift=False):
    box = browser.eval("(r => [r.x, r.y, r.width, r.height])(document."
                       "getElementById('chart-canvas').getBoundingClientRect())")
    left = 64
    width = box[2] - 12 - left
    y = box[1] + box[3] / 2
    xa, xb = box[0] + left + width * a, box[0] + left + width * b
    keys = 8 if shift else 0
    browser.call("Input.dispatchMouseEvent", type="mousePressed", x=xa, y=y,
                 button="left", clickCount=1, modifiers=keys)
    for i in range(1, 6):
        browser.call("Input.dispatchMouseEvent", type="mouseMoved",
                     x=xa + (xb - xa) * i / 5, y=y, button="left", buttons=1,
                     modifiers=keys)
    browser.call("Input.dispatchMouseEvent", type="mouseReleased", x=xb, y=y,
                 button="left", clickCount=1, modifiers=keys)


CANVAS = "document.getElementById('chart-canvas')"


# Zoom, live: all by default, following now; + and the wheel for less time,
# still following; a drag holds a stretch still, "live" follows again;
# double click: all.
def check_chart_zoom_live(browser):
    span = "document.getElementById('chart-span').textContent"
    live = "document.getElementById('chart-live')"
    redraw = f"{CANVAS}.dispatchEvent(new PointerEvent('pointermove'))"
    assert browser.wait(f"{span}.startsWith('all (')"), browser.eval(span)
    assert browser.eval(f"{live}.hidden"), "live shown while following"
    browser.click("#chart-zoom-in")
    assert browser.wait(f"{span}.startsWith('last ')"), browser.eval(span)
    to = browser.eval(f"Number({CHART}.to)")
    time.sleep(1)
    browser.eval(redraw)
    assert browser.wait(f"Number({CHART}.to) > {to}"), "+ stopped following"
    chart_drag(browser, 0.3, 0.7)
    assert browser.wait(f"{span}.startsWith('paused · ') && !{live}.hidden"), \
        browser.eval(span)
    to = browser.eval(f"Number({CHART}.to)")
    time.sleep(1)
    browser.eval(redraw)
    assert browser.eval(f"Number({CHART}.to)") == to, "held, but it moved"
    browser.click("#chart-live")
    assert browser.wait(f"{live}.hidden && Number({CHART}.to) > {to}"), \
        "live did not follow again"
    browser.eval(f"{CANVAS}.dispatchEvent(new MouseEvent('dblclick', "
                 "{bubbles: true}))")
    assert browser.wait(f"{span}.startsWith('all (')"), browser.eval(span)
    browser.eval(f"(c => {{ const r = c.getBoundingClientRect(); "
                 "c.dispatchEvent(new WheelEvent('wheel', {bubbles: true, "
                 "cancelable: true, deltaY: -300, clientX: r.x + r.width / 2, "
                 f"clientY: r.y + r.height / 2}})); }})({CANVAS})")
    assert browser.wait(f"{span}.startsWith('last ')"), \
        "the wheel did not zoom in"


def check_properties(browser):
    # The open panel covers the right side, where the sink is.
    close_details(browser)
    sink = browser.eval(f"{element_selector('fakesink0')}?.dataset.id")
    rows = "[...document.querySelectorAll('#details table.props tr')]"
    assert browser.click_until(
        f'#graph .node[data-id="{sink}"] > rect.box',
        f"{rows}.some(r => r.cells[1]?.textContent === 'sync')"), \
        "no properties in the details panel"
    stats = (f"{rows}.find(r => r.cells[1]?.textContent === 'stats')"
             "?.querySelector('button.caps-toggle')")
    assert browser.wait(f"!!{stats}"), "no stats structure"
    browser.eval(f"{stats}.click()")
    assert browser.wait("document.querySelector('#details dl.fields')"
                        "?.textContent.includes('rendered')"), \
        "structure did not open"
    # Stays open across refreshes.
    time.sleep(1.5)
    assert browser.eval("!!document.querySelector('#details dl.fields')")


def rendered_seen(browser):
    seen = []
    for data in browser.frames:
        message = json.loads(data)
        rendered = [p["value"]["fields"].get("rendered")
                    for e in message.get("elements", [])
                    for p in e.get("properties", []) if p["name"] == "stats"]
        seen.append((message["time"], rendered))
    return seen


def check_element_pins(browser):
    # The panel is open on fakesink0 (check_properties).
    rows = "[...document.querySelectorAll('#details table.props tr')]"
    deadline = (f"{rows}.find(r => r.cells[1]?.textContent === "
                "'processing-deadline')?.cells[2].textContent")
    assert browser.wait(f"{deadline} === '20.0 ms'"), "time not readable"

    card = ("[...document.querySelectorAll('.pin-card')].find(c => "
            "c.querySelector('.pin-title').textContent === 'fakesink0')")
    browser.eval(f"{rows}.find(r => r.cells[1]?.textContent === 'stats')"
                 ".querySelector('.pin-prop').click()")
    assert browser.wait(f"!!{card}"), "no element card"
    rendered = (f"[...{card}.querySelectorAll('dt')].find(d => d.textContent "
                "=== 'rendered')?.nextElementSibling.textContent")
    assert browser.wait(f"/^[0-9]+ \\(\\+[0-9.]+\\/s\\)$/.test({rendered})",
                        timeout=10), \
        f"no counter rate: {browser.eval(f'{card}?.innerText')!r}; " \
        f"last properties messages (time, rendered): {rendered_seen(browser)}"
    sink = browser.eval(f"{element_selector('fakesink0')}?.dataset.id")
    assert browser.eval(f"document.querySelector('#graph .node[data-id="
                        f"\"{sink}\"]').classList.contains('pinned')")
    assert browser.eval(f"{rows}.find(r => r.cells[1]?.textContent === "
                        "'stats').querySelector('.pin-prop.on') !== null")

    # A second property joins the card; removing it keeps the card.
    def prop(name):
        return (f"{rows}.find(r => r.cells[1]?.textContent === "
                f"'{name}').querySelector('.pin-prop')")
    names = f"[...{card}.querySelectorAll('dt')].map(d => d.textContent)"
    browser.eval(f"{prop('sync')}.click()")
    assert browser.wait(f"{names}.includes('sync')"), \
        "second property not on the card"
    browser.eval(f"{prop('sync')}.click()")
    assert browser.wait(f"!!{card} && !{names}.includes('sync') && "
                        f"{names}.includes('rendered')"), \
        "removing one property changed the rest of the card"

    browser.call("Page.reload")
    assert browser.wait(f"!!{card} && /^[0-9]/.test({rendered})"), \
        "element pin not remembered after reload"
    browser.eval(f"{card}.querySelector('.pin-close').click()")
    assert browser.wait(f"!{card}"), "element card not removed"


def check_latency(browser):
    labels = "document.querySelectorAll('#graph .latency-text').length"
    button = "document.getElementById('measure-all')"
    assert browser.wait(f"!!{element_selector('queue0')}")
    browser.click("#measure-all")
    assert browser.wait(f"{button}.getAttribute('aria-pressed') === 'true'"), \
        "measure all did not start"
    assert browser.wait(f"{labels} >= 3", timeout=6), "no latency labels"

    queue = browser.eval(f"{element_selector('queue0')}?.dataset.id")
    section = "document.querySelector('#details .latency-section')"
    assert browser.click_until(
        f'#graph .node[data-id="{queue}"] > rect.box',
        f"{section}?.textContent.includes('measured')"), "no latency section"
    assert browser.wait(f"/[0-9.]+ (ns|µs|ms) avg/.test({section}.textContent)"),\
        "no measured latency in the panel"
    # Every element measured: the element's own switch is greyed out.
    toggle = f"{section}.querySelector('.measure-toggle')"
    assert browser.eval(f"{toggle}.disabled && {toggle}.textContent === "
                        "'Measure'"), "the element's Measure is not greyed out"

    browser.click("#measure-all")
    assert browser.wait(f"{button}.getAttribute('aria-pressed') === 'false'"
                        f" && {button}.textContent === 'latency'")
    assert browser.wait(f"{labels} === 0", timeout=4), \
        "measure all labels did not go away"
    assert browser.wait(f"!{toggle}.disabled"), "Measure stays greyed out"
    # The element alone, then not.
    browser.eval(f"{toggle}.click()")
    assert browser.wait(f"{section}.textContent.includes('Stop measuring')")
    assert browser.wait(f"{labels} === 1", timeout=4)
    browser.eval(f"{toggle}.click()")
    assert browser.wait(f"{labels} === 0", timeout=4)
    close_details(browser)


def check_paths(browser):
    def pin(element, pad):
        port = browser.eval(pad_id_expression(element, pad))
        browser.click_point(f"document.querySelector('#graph "
                            f"[data-port=\"p{port}\"]')")
        return port

    def card(name):
        return ("[...document.querySelectorAll('.pin-card')].find(c => "
                "c.querySelector('.pin-title').textContent === "
                f"{json.dumps(name)})")

    def row(name, label_start):
        return (f"[...{card(name)}.querySelectorAll('dt')].find(d => "
                f"!d.hidden && d.textContent.startsWith("
                f"{json.dumps(label_start)}))")

    assert browser.wait(f"!!{element_selector('queue0')}")
    pin("queue0", "sink")
    assert browser.wait(f"!!{card('queue0:sink')}")
    pin("fakesink0", "sink")
    assert browser.wait(f"!!{card('fakesink0:sink')}")
    button = f"{card('fakesink0:sink')}.querySelector('.pin-from')"
    pressed = f"{button}.getAttribute('aria-pressed')"
    # Nothing measured until a pad is chosen.
    time.sleep(2)
    assert not browser.eval(f"!!{row('fakesink0:sink', 'from ')}"), \
        "measured without a pad chosen"
    assert browser.eval(pressed) == "false"

    # The button: choosing (marked), Esc or a second click cancels.
    hint = "document.getElementById('pick-hint')"
    for cancel in ("Escape", "click"):
        browser.eval(f"{button}.click()")
        assert browser.wait(f"!{hint}.hidden && {pressed} === 'true'")
        if cancel == "Escape":
            browser.call("Input.dispatchKeyEvent", type="keyDown",
                         key="Escape")
        else:
            browser.eval(f"{button}.click()")
        assert browser.wait(f"{hint}.hidden && {pressed} === 'false'"), \
            f"{cancel} did not cancel"
    # A pad chosen: measured from it, the button stays marked, the time
    # can be charted.
    browser.eval(f"{button}.click()")
    port = browser.eval(pad_id_expression("videotestsrc0", "src"))
    browser.click_point(f"document.querySelector('#graph "
                        f"[data-port=\"p{port}\"]')")
    chosen = row("fakesink0:sink", "from videotestsrc0:src")
    assert browser.wait(f"!!{chosen}"), "chosen pad not used"
    assert browser.wait(f"/[0-9.]+ (ns|µs|ms) \\(/.test("
                        f"{chosen}?.nextElementSibling.textContent)",
                        timeout=10), "no time from the chosen pad"
    assert browser.eval(pressed) == "true"
    assert browser.eval(f"{chosen}.nextElementSibling.dataset.chart") == \
        ("latency|pipeline0/videotestsrc0:src>pipeline0/fakesink0:sink|0|"
         "avg"), browser.eval(f"{chosen}.nextElementSibling.dataset.chart")
    assert browser.eval("import('./chart-series.js').then(m => m.seriesInfo("
                        "'latency|p/a:src>p/b:sink|0|avg').label)") == \
        "a:src → b:sink latency avg"
    assert not browser.eval(f"!!{card('videotestsrc0:src')}"), \
        "choosing a pad pinned it"
    # Clicked again: no longer measured.
    browser.eval(f"{button}.click()")
    assert browser.wait(f"!{row('fakesink0:sink', 'from ')} && "
                        f"{pressed} === 'false'"), "did not stop measuring"

    # Unpinning the card that is choosing stops choosing.
    browser.eval(f"{card('queue0:sink')}.querySelector('.pin-from').click()")
    assert browser.wait(f"!{hint}.hidden")
    browser.eval(f"{card('queue0:sink')}.querySelector('.pin-close').click()")
    assert browser.wait(f"{hint}.hidden"), "unpin did not cancel choosing"

    browser.eval(f"{card('fakesink0:sink')}.querySelector('.pin-close').click()")
    assert browser.wait("document.querySelectorAll('.pin-card').length === 0")


# Tee branches without queues, not live: the data flow blocks.
FAULTY_PIPELINE = "videotestsrc ! tee name=ft ! fakesink ft. ! fakesink"


def check_mute_problems(browser, url, counter, rows):
    """Mute one problem, then its kind everywhere: out of the list, the
    count and the graph; kept after a reload; back with the muted button."""
    count = f"Number({counter}.querySelector('.count')?.textContent ?? 0)"
    row = ("[...document.querySelectorAll('.finding')].find(r => "
           "r.textContent.includes('blocked at'))")
    muted = "document.getElementById('findings-muted')"
    before = browser.eval(count)
    kind = browser.eval(f"{row}.querySelectorAll('.log-mute')[1]"
                        ".textContent").split(" ", 1)[1]
    for button, chip in ((0, " at "), (1, f"all {kind}")):
        browser.eval(f"{row}.querySelectorAll('.log-mute')[{button}].click()")
        assert browser.wait(f"!{rows}.textContent.includes('blocked at')"), \
            "a muted problem is still listed"
        assert browser.wait(f"{count} === {before} - 1"), \
            browser.eval(f"{counter}.outerHTML")
        assert browser.wait(f"{muted}.textContent.includes({chip!r})"), \
            browser.eval(f"{muted}.textContent")
        if button == 0:
            browser.call("Page.navigate", url=url)
            assert browser.wait(f"{muted}?.textContent.includes(' at ')",
                                timeout=10), "muting not kept"
            assert browser.wait(f"{count} === {before} - 1", timeout=10), \
                "a muted problem counted after a reload"
            open_panel(browser, "problems")
            assert not browser.eval(f"{rows}.textContent"
                                    ".includes('blocked at')")
        browser.eval(f"{muted}.querySelector('.unmute').click()")
        assert browser.wait(f"{rows}.textContent.includes('blocked at') && "
                            f"!{muted}.textContent"), "unmuting failed"
        assert browser.wait(f"{count} === {before}")
    assert browser.wait("!!document.querySelector('#graph "
                        ".pad.problem-warning')"), "mark not back"


def check_findings(browser, serve):
    server, url = start_server(serve, FAULTY_PIPELINE)
    try:
        counter = "document.getElementById('problems-counter')"
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"/^[0-9]+$/.test({counter}.querySelector("
                            "'.count.warning')?.textContent)", timeout=10), \
            "no problems found in a faulty pipeline"
        # One panel at a time; the open one's button is pressed.
        open_panel(browser, "log")
        assert browser.wait("!document.getElementById('log-panel').hidden")
        open_panel(browser, "problems")
        assert browser.wait("document.getElementById('log-panel').hidden && "
                            "!document.getElementById('findings-panel')"
                            ".hidden"), "two panels open"
        assert browser.eval(f"{counter}.getAttribute('aria-pressed')") == \
            "true"
        rows = "document.getElementById('findings-rows')"
        assert browser.wait(f"{rows}.textContent.includes('Data flow "
                            "blocked at')"), "blocked finding not listed"
        assert browser.wait("!!document.querySelector('#graph "
                            ".pad.problem-warning')"), "pad not marked"
        assert browser.wait("!!document.querySelector('#graph "
                            ".edge.problem-warning')"), "link not marked"
        check_mute_problems(browser, url, counter, rows)
        # Its text can be selected and copied, and stays selected while the
        # list would be redrawn.
        browser.eval("(() => { const p = [...document.querySelectorAll("
                     "'.finding-place')].find(b => b.textContent.includes("
                     "'blocked at')); const r = document.createRange(); "
                     "r.selectNodeContents(p); getSelection()"
                     ".removeAllRanges(); getSelection().addRange(r); })()")
        time.sleep(1.5)
        assert browser.eval("getSelection().toString().includes("
                            "'blocked at') && getComputedStyle(document"
                            ".querySelector('.finding-place')).userSelect "
                            "!== 'none'"), "problem text cannot be selected"
        browser.eval("getSelection().removeAllRanges()")
        browser.eval("[...document.querySelectorAll('.finding-place')]"
                     ".find(b => b.textContent.includes('blocked at'))"
                     ".click()")
        assert browser.wait("document.querySelector('#details h2')"
                            "?.textContent === 'ft'"), \
            "clicking a problem did not select its element"
        assert browser.wait("document.querySelector('#details "
                            ".element-problems')?.textContent"
                            ".includes('blocked at')"), \
            "no problems in the details"
        # The panels cover the sink.
        close_panel(browser, "problems")
        close_details(browser)
        sink = browser.eval(f"{element_selector('fakesink1')}?.dataset.id")
        box = f'#graph .node[data-id="{sink}"] > rect.box'
        # On a slow machine the graph can still be moving, or something
        # can lie over it: click once its middle is the sink's.
        assert browser.wait(f"(r => r.width > 0 && document.elementFromPoint("
                            f"r.x + r.width / 2, r.y + r.height / 2)"
                            f"?.closest('.node')?.dataset.id === '{sink}')"
                            f"(document.querySelector('{box}')"
                            ".getBoundingClientRect())", timeout=10), \
            "fakesink1 not clickable"
        assert browser.click_until(
            box, "document.querySelector('#details h2')?.textContent === "
            "'fakesink1'", tries=5), "could not select fakesink1"
        assert browser.wait("document.querySelector('#details dl')"
                            "?.textContent.includes('prerollwaiting for "
                            "data')"), "no preroll in the details"
        assert not browser.errors, f"errors in the page: {browser.errors}"
    finally:
        server.terminate()
        server.wait()


# The program ends by itself (EOS after 30 frames) and exits.
ENDING_PIPELINE = "videotestsrc num-buffers=30 ! queue ! fakesink sync=true"


def check_ended(browser, serve):
    server, url = start_server(serve, ENDING_PIPELINE)
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"{NODES} > 0"), "graph was not drawn"
        server.wait(timeout=10)
        status = "document.getElementById('connection')"
        assert browser.wait(f"{status}.textContent === 'program ended'"), \
            "page did not see the program end"
        assert browser.eval("!document.getElementById('ended').hidden")
        # Measuring all, turned on now: it waits for the next run; the
        # button keeps its text, pressed.
        browser.click("#measure-all")
        button = "document.getElementById('measure-all')"
        assert browser.wait(f"{button}.getAttribute('aria-pressed') === "
                            f"'true' && {button}.textContent === 'latency'")
        browser.click("#measure-all")
        assert browser.wait(f"{button}.getAttribute('aria-pressed') === "
                            "'false'")
        # The last state stays on screen (laid out again in the background).
        assert browser.wait(f"{NODES} > 0"), "last state not kept"
        assert browser.wait("document.getElementById('pipeline-state')"
                            ".textContent.includes('NULL')"), \
            "the stopped pipeline is not shown as NULL"
        queue = browser.eval(f"{element_selector('queue0')}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{queue}"] > rect.box',
            "document.querySelector('#details h2')?.textContent === "
            "'queue0'"), "could not select queue0"
        # Buttons stay usable; what they turn on starts with the next run.
        toggle = "document.querySelector('#details .measure-toggle')"
        assert browser.wait(f"!!{toggle}?.offsetParent")
        assert browser.eval("!!document.querySelector('#details "
                            ".mute-toggle')?.offsetParent")
        browser.eval(f"{toggle}.click()")
        assert browser.wait("document.querySelector('#details "
                            ".latency-section').textContent.includes("
                            "'starts when the program runs')"), \
            "no note that measuring starts with the next run"
        browser.eval(f"{toggle}.click()")
        assert browser.wait(f"{toggle}.textContent === 'Measure'")
    finally:
        if server.poll() is None:
            server.terminate()
            server.wait()


# Presses ".dot" and fetches the file the page offers: {name, text}, the
# name from the tracer's Content-Disposition.
def saved_dot(browser):
    browser.eval("window.offered = null; HTMLAnchorElement.prototype.click ="
                 " function () { window.offered = this.href; };")
    browser.click("#save-dot")
    assert browser.wait("!!window.offered"), "no .dot offered"
    return browser.eval(
        "fetch(window.offered).then(async r => ({href: window.offered, "
        "name: (r.headers.get('Content-Disposition') || '')"
        ".match(/filename=\"([^\"]+)\"/)?.[1], text: await r.text()}))")


# Graphviz reads the file, where it is installed (CI).
def check_dot_syntax(text):
    if not shutil.which("dot"):
        return
    done = subprocess.run(["dot", "-Tsvg"], input=text, capture_output=True,
                          text=True, timeout=30)
    assert done.returncode == 0, f"Graphviz cannot read it: {done.stderr}"


# Two pipelines: a selector; .dot saves the one shown; an element that makes
# new timestamps cannot be measured.
TWO_PIPELINES = ("audiotestsrc is-live=true ! identity name=retime "
                 "datarate=1000 ! fakesink sync=false")
SECOND_PIPELINE = "videotestsrc is-live=true ! fakesink name=other-sink"


def check_two_pipelines(browser, serve):
    server, url = start_server(serve, TWO_PIPELINES, "--second",
                               SECOND_PIPELINE)
    select = "document.getElementById('pipeline-select')"
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!{select}.hidden && {select}.options.length "
                            "=== 2", timeout=10), \
            "no pipeline selector: " + str(browser.eval(
                f"JSON.stringify({{hidden: {select}.hidden, options: "
                f"[...{select}.options].map(o => o.textContent), "
                "connection: document.querySelector('.connection')"
                "?.textContent, nodes: document.querySelectorAll("
                "'#graph .node').length})")) + \
            "\nprogram: " + "\n".join(server.lines[-10:])
        for want in ("other-sink", "retime"):
            browser.eval(f"(s => {{ s.value = [...s.options].find(o => "
                         f"o.selected === false).value; s.dispatchEvent("
                         f"new Event('change')); }})({select})")
            if browser.wait(f"!!{element_selector(want)}"):
                continue
            browser.eval(f"(s => {{ s.value = [...s.options].find(o => "
                         f"o.selected === false).value; s.dispatchEvent("
                         f"new Event('change')); }})({select})")
            assert browser.wait(f"!!{element_selector(want)}"), \
                f"selecting a pipeline did not show {want}"
            # GStreamer's own .dot of the pipeline shown, named after it.
            shown = browser.eval(f"{select}.selectedOptions[0].textContent")
            dot = saved_dot(browser)
            assert "/api/dot?pipeline=" in dot["href"], dot["href"]
            assert re.fullmatch(re.escape(shown) + r"_PLAYING_\d{8}-\d{6}"
                                r"\.dot", dot["name"] or ""), dot["name"]
            assert dot["text"].startswith("digraph") and want in \
                dot["text"], dot["text"][:300]
            check_dot_syntax(dot["text"])

        node = browser.eval(f"{element_selector('retime')}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{node}"] > rect.box',
            "document.querySelector('#details h2')?.textContent === "
            "'retime'", tries=5), "could not select retime"
        browser.eval("document.querySelector('#details .latency-section "
                     ".measure-toggle').click()")
        assert browser.wait("[...document.querySelectorAll('#graph "
                            ".latency-text')].some(t => t.textContent"
                            ".startsWith('latency ?'))", timeout=10), \
            "no 'latency ?' for an element that makes new timestamps"
        browser.eval("document.querySelector('#details .latency-section "
                     ".measure-toggle').click()")
        # Text selected in the details panel stays selected while the live
        # program updates it; the panel catches up once it is let go.
        # A value in Properties: read again and redrawn every second.
        path = ("document.querySelector('#details .props tr:nth-child(1) "
                "td:last-child')")
        browser.eval(f"(n => {{ const r = document.createRange(); "
                     f"r.selectNodeContents(n); getSelection()"
                     f".removeAllRanges(); getSelection().addRange(r); "
                     f"window.selectedNode = n; }})({path})")
        time.sleep(2)
        assert browser.eval("!getSelection().isCollapsed && "
                            "window.selectedNode.isConnected"), \
            "the selection was lost to an update"
        browser.eval("getSelection().removeAllRanges()")
        assert browser.wait("!window.selectedNode.isConnected"), \
            "the panel did not catch up after the selection"
        # A choice list in the details panel, focused (open), survives
        # redraws: rebuilt, it would close under the pointer. Once left, the
        # panel catches up.
        browser.eval("(d => { const s = document.createElement('select'); "
                     "s.append(new Option('a'), new Option('b')); "
                     "d.querySelector('h2').after(s); s.focus(); "
                     "window.testList = s; })(document.getElementById("
                     "'details'))")
        for _ in range(2):
            browser.eval("document.getElementById('caps-labels').click()")
        time.sleep(0.5)
        assert browser.eval("window.testList.isConnected"), \
            "the panel was rebuilt under an open choice list"
        browser.eval("window.testList.blur()")
        assert browser.wait("!window.testList.isConnected"), \
            "the panel did not catch up after the list"
        # A redraw keeps the list's options: replacing them would close the
        # list while it is open.
        browser.eval(f"window.keptOption = {select}.options[0]")
        for _ in range(2):
            browser.eval("document.getElementById('caps-labels').click()")
        assert browser.eval(f"{select}.options[0] === window.keptOption"), \
            "the pipeline list was rebuilt on a redraw"
        assert not browser.errors, f"errors in the page: {browser.errors}"
    except (AssertionError, RuntimeError):
        # What the page and the program showed.
        for what, expression in (
                ("selector", f"JSON.stringify({{hidden: {select}?.hidden, "
                 f"options: [...({select}?.options ?? [])].map(o => "
                 "o.textContent)})"),
                ("api/graph pipelines", "fetch('/api/graph').then(r => "
                 "r.json()).then(g => JSON.stringify(g.pipelines.map(p => "
                 "[p.name, p.state, p.children.length])))")):
            try:
                print(f"{what}: {browser.eval(expression)}", file=sys.stderr)
            except RuntimeError as e:
                print(f"{what}: not readable: {str(e)[:200]}",
                      file=sys.stderr)
        print(f"page errors: {browser.errors}", file=sys.stderr)
        print(browser.history(), file=sys.stderr)
        print(f"program: exit {server.poll()}; last output:", file=sys.stderr)
        for line in server.lines[-40:]:
            print("  " + line, file=sys.stderr)
        raise
    finally:
        server.terminate()
        server.wait()


# Audio levels in pinned pads: stereo at half scale, 5.1 silence with two
# channels shown, and compressed audio with its reason.
AUDIO_PIPELINE = (
    "audiotestsrc is-live=true volume=0.5 ! audio/x-raw,format=S16LE,"
    "channels=2 ! identity name=au-stereo ! fakesink sync=true "
    "audiotestsrc is-live=true wave=silence ! audio/x-raw,format=F32LE,"
    "channels=6,channel-mask=(bitmask)0x3f ! identity name=au-surround ! "
    "fakesink sync=true "
    "audiotestsrc is-live=true ! opusenc ! identity name=au-opus ! "
    "fakesink sync=true "
    "audiotestsrc is-live=true volume=0.2 ! audio/x-raw,format=S16LE,"
    "channels=32,channel-mask=(bitmask)0x0 ! identity name=au-many ! "
    "fakesink sync=true")


def check_audio_meters(browser, serve):
    server, url = start_server(serve, AUDIO_PIPELINE)

    def card(name):
        return ("[...document.querySelectorAll('.pin-card')].find(c => "
                "c.querySelector('.pin-title').textContent === "
                f"{json.dumps(name)})")

    def audio_row(name, label):
        return (f"[...{card(name)}.querySelectorAll('.pin-audio dt')]"
                f".find(d => d.textContent === {json.dumps(label)})"
                "?.nextElementSibling.textContent")

    def pin(element):
        # Open cards could cover the next pad.
        browser.eval("document.querySelectorAll('.pin-card:not(.folded) "
                     ".pin-fold').forEach(b => b.click())")
        port = browser.eval(pad_id_expression(element, "src"))
        cards = "document.querySelectorAll('.pin-card').length"
        n = browser.eval(cards)
        assert browser.click_until(f"#graph [data-port=\"p{port}\"]",
                                   f"{cards} === {n + 1}"), \
            f"click did not pin {element}"

    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('au-opus')}", timeout=10)
        pin("au-stereo")
        stereo = card("au-stereo:src")
        assert browser.wait(f"!{stereo}.querySelector('.pin-audio').hidden "
                            f"&& {stereo}.querySelectorAll('.meter').length "
                            "=== 2"), "no meters for stereo"
        assert browser.eval(f"[...{stereo}.querySelectorAll('.meter-label')]"
                            ".map(l => l.textContent).join()") == "FL,FR"
        assert browser.wait(f"/^−6\\.0 \\/ −9\\.0 dBFS$/.test("
                            f"{audio_row('au-stereo:src', 'FL')})"), \
            f"FL: {browser.eval(audio_row('au-stereo:src', 'FL'))}"
        assert browser.eval(audio_row("au-stereo:src", "FR")) == \
            "−6.0 / −9.0 dBFS"
        assert browser.eval(audio_row("au-stereo:src", "audio")) == \
            "S16LE · 44.1 kHz · 2 ch"
        # -6 dBFS on a -60..0 scale: the bar ends at 90 %.
        left = browser.eval(f"parseFloat({stereo}.querySelector("
                            "'.meter-off').style.left)")
        assert 89 < left < 91, f"bar at {left} %"
        assert browser.eval(f"[...{stereo}.querySelectorAll('.pin-audio dt')]"
                            ".every(d => d.dataset.tip)"), "rows without tips"

        pin("au-surround")
        assert browser.wait(f"{json.dumps('F32LE · 44.1 kHz · 6 ch')}"
                            f" === {audio_row('au-surround:src', 'audio')}"), \
            browser.eval(audio_row("au-surround:src", "audio"))
        # 3-16 channels: vertical bars; the values in the channels tab.
        surround = card("au-surround:src")
        assert browser.wait(f"{surround}.querySelectorAll("
                            "'.meter-bar.vertical').length === 6"), \
            browser.eval(f"{surround}.querySelector('.meter-bars').className")
        assert browser.eval(f"![...{surround}.querySelectorAll('.pin-tabs "
                            "button')].find(b => b.textContent === "
                            "'channels').hidden"), "no channels tab"
        # A bar clicked: its row in the channels tab.
        browser.eval(f"{surround}.querySelectorAll('.meter-bar.vertical')[1]"
                     ".click()")
        picked = f"{surround}.querySelector('.channel-table tr.picked')"
        assert browser.wait(f"{picked}?.querySelector('.col-ch')"
                            ".textContent === '2 FR' && "
                            f"!{surround}.querySelector('.pin-channels')"
                            ".hidden"), browser.eval(f"{picked}?.textContent")
        assert browser.wait(f"{picked}.querySelector('.col-state')"
                            ".textContent === 'silent' && /^Silent for [2-9] "
                            f"s$/.test({picked}.querySelector('.col-state')"
                            ".dataset.tip)", timeout=6), \
            browser.eval(f"{picked}.textContent")
        browser.eval(f"[...{surround}.querySelectorAll('.pin-tabs button')]"
                     ".find(b => b.textContent === 'live').click()")

        # More than 16: one dot each, 24 to a row.
        pin("au-many")
        many = card("au-many:src")
        assert browser.wait(f"{many}.querySelectorAll('.meter-dot').length "
                            "=== 32"), "no dots for 32 channels"
        assert browser.eval(f"[...{many}.querySelectorAll("
                            "'.meter-dots-label')].map(l => l.textContent)"
                            ".join()") == "1,25"

        pin("au-opus")
        opus = card("au-opus:src")
        # Compressed audio: no meter and nothing about it.
        assert browser.wait(f"!{opus}.querySelector(':scope > .pin-rows')"
                            ".hidden"), "no values for opus"
        assert browser.eval(f"{opus}.querySelector('.pin-audio').hidden"), \
            "a meter block for opus"
        assert browser.wait(f"!{opus}.querySelector(':scope > .pin-rows')"
                            ".hidden"), "pad rows hidden for opus"

        # Folded: small bars in the head instead.
        assert browser.wait(f"!{stereo}.querySelector('.meter-mini').hidden"
                            f" && {stereo}.querySelector('.pin-audio')"
                            ".offsetParent === null"), "no small bars folded"
        assert_no_value_titles(browser)
        assert not browser.errors, browser.errors
    finally:
        server.terminate()
        server.wait()


# A program that keeps warning: the graph comes again with new counts, the
# page draws it without a new layout.
def check_warn_often(browser, serve):
    server, url = start_server(serve, "videotestsrc is-live=true ! "
                               "queue name=wo-queue ! fakesink sync=true",
                               "--warn-often")
    layouts = "Number(document.getElementById('graph').dataset.layouts ?? 0)"
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('wo-queue')}", timeout=10)
        time.sleep(1)
        before = browser.eval(layouts)
        time.sleep(2)
        after = browser.eval(layouts)
        assert after == before, f"{after - before} new layouts in 2 s"
        assert not browser.errors, browser.errors
    finally:
        server.terminate()
        server.wait()


# Pictures in pinned pads: a white picture, a still black one, and
# compressed video with its reason.
PICTURE_PIPELINE = (
    "videotestsrc is-live=true pattern=white ! video/x-raw,format=I420,"
    "width=320,height=240,framerate=30/1 ! identity name=pic-white ! "
    "fakesink sync=true "
    "videotestsrc is-live=true pattern=black ! video/x-raw,format=NV12,"
    "width=640,height=360,framerate=30/1 ! identity name=pic-black ! "
    "fakesink sync=true "
    "videotestsrc is-live=true ! video/x-raw,width=320,height=240 ! "
    "jpegenc ! identity name=pic-jpeg ! fakesink sync=true")


# pin= (as pipeline-monitor watch sets it): the page pins those pads when
# it connects, as if clicked; unpinned, the card goes as usual.
def check_pin_option(browser, serve):
    server, url = start_server(serve, "videotestsrc is-live=true ! "
                               "fakesink name=pinned-sink",
                               extra="pin=pipeline0/pinned-sink:sink")
    card = ("[...document.querySelectorAll('.pin-card')].find(c => "
            "c.querySelector('.pin-title').textContent === "
            "'pinned-sink:sink')")
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{card}", timeout=10), browser.eval(
            "[...document.querySelectorAll('.pin-title')]"
            ".map(t => t.textContent).join()")
        browser.eval(f"{card}.querySelector('.pin-close').click()")
        assert browser.wait(f"!{card}"), "the card stayed"
    finally:
        server.terminate()
        server.wait()


def check_pictures(browser, serve):
    server, url = start_server(serve, PICTURE_PIPELINE)

    def card(name):
        return ("[...document.querySelectorAll('.pin-card')].find(c => "
                "c.querySelector('.pin-title').textContent === "
                f"{json.dumps(name)})")

    def row(name, label):
        return (f"[...{card(name)}.querySelectorAll('.pin-video dt')]"
                f".find(d => d.textContent === {json.dumps(label)})"
                "?.nextElementSibling.textContent")

    def pin(element):
        browser.eval("document.querySelectorAll('.pin-card:not(.folded) "
                     ".pin-fold').forEach(b => b.click())")
        port = browser.eval(pad_id_expression(element, "src"))
        cards = "document.querySelectorAll('.pin-card').length"
        n = browser.eval(cards)
        assert browser.click_until(f"#graph [data-port=\"p{port}\"]",
                                   f"{cards} === {n + 1}"), \
            f"click did not pin {element}"

    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('pic-jpeg')}", timeout=10)
        # The page tells the program its pins and charts (for recordings
        # made without it): the new pin is sent within a few seconds.
        browser.eval("window.sentViews = []; (send => { "
                     "WebSocket.prototype.send = function (d) { try { "
                     "const m = JSON.parse(d); if (m.type === 'view') "
                     "window.sentViews.push(m.view); } catch {} "
                     "return send.call(this, d); }; })"
                     "(WebSocket.prototype.send)")
        pin("pic-white")
        assert browser.wait("window.sentViews.some(v => v.pins.some(p => "
                            "p.path.endsWith('pic-white:src')) && "
                            "Array.isArray(v.charts))", timeout=6), \
            browser.eval("JSON.stringify(window.sentViews)")
        white = card("pic-white:src")
        canvas = f"{white}.querySelector('.pin-picture')"
        assert browser.wait(f"!{canvas}.hidden && {canvas}.width === 160 "
                            f"&& {canvas}.height === 120"), "no picture"
        pixel = browser.eval(f"[...{canvas}.getContext('2d').getImageData("
                             "80, 60, 1, 1).data].join()")
        assert all(int(v) > 240 for v in pixel.split(",")), pixel
        assert browser.eval(row("pic-white:src", "picture")) == "320×240 I420"
        # Limited-range white is RGB 254: 99 %.
        assert re.fullmatch(r"avg (99|100) % · max (99|100) %", browser.eval(
            row("pic-white:src", "brightness"))), \
            browser.eval(row("pic-white:src", "brightness"))
        assert browser.eval(f"[...{white}.querySelectorAll('.pin-video dt')]"
                            ".every(d => d.dataset.tip)"), "rows without tips"

        # Selected values are left as they are, so they can be copied.
        for label, scope in (("brightness", ".pin-video dt"),
                             ("buffers/s", ":scope > .pin-rows dt")):
            browser.eval(f"(d => {{ const r = document.createRange(); "
                         f"r.selectNodeContents(d); const s = "
                         f"getSelection(); s.removeAllRanges(); "
                         f"s.addRange(r); }})([...{white}.querySelectorAll("
                         f"{json.dumps(scope)})].find(t => t.textContent === "
                         f"{json.dumps(label)}).nextElementSibling)")
            time.sleep(1.5)
            assert browser.eval("getSelection().toString().length > 0"), \
                f"an update cleared the selection of {label}"
        browser.eval("getSelection().removeAllRanges()")

        # The picture's rows and the card's own: values in one column, a
        # line between them.
        lined = (f"(c => {{ const x = (q) => Math.round(c.querySelector(q)"
                 f".getBoundingClientRect().left); return x('.pin-video "
                 f".pin-rows > dd') === x(':scope > .pin-rows > dd') && "
                 f"getComputedStyle(c.querySelector(':scope > .pin-rows'))"
                 f".borderTopWidth === '1px'; }})({white})")
        assert browser.wait(lined), browser.eval(
            f"[...{white}.querySelectorAll('.pin-rows > dd')].map(d => "
            "Math.round(d.getBoundingClientRect().left)).join(',')")
        # A long label is cut: the label column stays at most 110 px.
        assert browser.eval(f"[...{white}.querySelectorAll('.pin-rows > dt')]"
                            ".every(d => d.getBoundingClientRect().width "
                            "<= 111)")
        # Every card: some room between its tabs and its first row.
        assert browser.eval("[...document.querySelectorAll('.pin-card')]"
                            ".filter(c => c.querySelector(':scope > "
                            ".pin-rows > dt')?.getClientRects().length)"
                            ".every(c => c.querySelector(':scope > .pin-rows"
                            " > dt').getBoundingClientRect().top - c"
                            ".querySelector('.pin-tabs').getBoundingClientRect()"
                            ".bottom >= 3)")
        # A card with neither: no line at its top.
        assert browser.eval("[...document.querySelectorAll('.pin-card')]"
                            ".filter(c => c.querySelector('.pin-video[hidden]')"
                            " || !c.querySelector('.pin-video, .pin-audio'))"
                            ".every(c => !c.querySelector('.pin-audio:not("
                            "[hidden])') ? getComputedStyle(c.querySelector("
                            "':scope > .pin-rows')).borderTopWidth === '0px' "
                            ": true)")

        # A click on the card's title, its pad on screen: the pad flashes,
        # the graph stays where it is.
        pad = (f"document.querySelector('#graph [data-port=\"p"
               f"{browser.eval(pad_id_expression('pic-white', 'src'))}\"]')")
        before = browser.eval(f"JSON.stringify({pad}.getBoundingClientRect())")
        browser.click_point(f"{white}.querySelector('.pin-title')")
        assert browser.wait(f"{pad}.classList.contains('flash')"), \
            "the pad did not flash"
        assert browser.eval(f"JSON.stringify({pad}.getBoundingClientRect())"
                            ) == before, "the graph moved"

        pin("pic-black")
        brightness = row("pic-black:src", "brightness")
        unchanged = row("pic-black:src", "same picture")
        assert browser.wait(f"/ · black$/.test({brightness})"), \
            browser.eval(brightness)
        assert browser.wait(f"/^[2-9] s$/.test({unchanged})", timeout=6), \
            browser.eval(unchanged)
        assert browser.eval(f"{card('pic-black:src')}.querySelector("
                            "'.pin-picture').height") == 90

        pin("pic-jpeg")
        # Compressed video: no picture and nothing about it.
        jpeg = card("pic-jpeg:src")
        assert browser.wait(f"!{jpeg}.querySelector(':scope > .pin-rows')"
                            ".hidden"), "no values for JPEG"
        assert browser.eval(f"{jpeg}.querySelector('.pin-video').hidden"), \
            "a picture block for JPEG"

        # A drag the browser cancels (as touch scrolling or its own drag
        # can) ends there: later moves do not move the card.
        moved = browser.eval(f"""(h => {{
          h.setPointerCapture = () => {{}};
          const ev = (type, x, y, buttons) => h.dispatchEvent(new
            PointerEvent(type, {{bubbles: true, pointerId: 7,
              pointerType: 'touch', clientX: x, clientY: y, buttons,
              button: 0}}));
          const r = h.getBoundingClientRect();
          const x = r.x + 20, y = r.y + r.height / 2;
          ev('pointerdown', x, y, 1);
          for (let i = 1; i < 6; i++)
            ev('pointermove', x + 30 * i, y + 10 * i, 1);
          ev('pointercancel', x + 150, y + 50, 0);
          const left = h.parentElement.getBoundingClientRect().x;
          for (let i = 6; i < 12; i++)
            ev('pointermove', x + 30 * i, y + 10 * i, 1);
          return h.parentElement.getBoundingClientRect().x - left;
        }})({white}.querySelector('.pin-head'))""")
        assert moved == 0, f"the card kept following after a cancel ({moved})"
        assert_no_value_titles(browser)
        assert not browser.errors, browser.errors
    finally:
        server.terminate()
        server.wait()


# Timecodes on one pad, none on another: a "metadata" tab only where the
# buffers carry something; it stays chosen across a reload.
META_PIPELINE = (
    "videotestsrc is-live=true ! video/x-raw,width=64,height=48,"
    "framerate=30000/1001 ! timecodestamper drop-frame=true ! "
    "identity name=md-tc ! fakesink sync=true "
    "videotestsrc is-live=true ! video/x-raw,width=64,height=48 ! "
    "identity name=md-plain ! fakesink sync=true")


def check_metadata(browser, serve):
    server, url = start_server(serve, META_PIPELINE)

    def card(name):
        return ("[...document.querySelectorAll('.pin-card')].find(c => "
                "c.querySelector('.pin-title').textContent === "
                f"{json.dumps(name)})")

    def tab(name):
        return (f"[...{card(name)}.querySelectorAll('.pin-tabs button')]"
                ".find(b => b.textContent === 'metadata')")

    def pin(element):
        port = browser.eval(pad_id_expression(element, "src"))
        cards = "document.querySelectorAll('.pin-card').length"
        n = browser.eval(cards)
        assert browser.click_until(f"#graph [data-port=\"p{port}\"]",
                                   f"{cards} === {n + 1}"), \
            f"click did not pin {element}"

    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('md-plain')}", timeout=10)
        pin("md-tc")
        pin("md-plain")
        assert browser.wait(f"!!{tab('md-tc:src')} && "
                            f"!{tab('md-tc:src')}.hidden"), "no metadata tab"
        browser.eval(f"{tab('md-tc:src')}.click()")
        text = f"{card('md-tc:src')}.querySelector('.pin-meta').innerText"
        assert browser.wait(f"/timecode\\s+seen\\s+in every frame\\s+"
                            f"from\\s+GstVideoTimeCodeMeta\\s+"
                            f"value\\s+\\d\\d:\\d\\d:\\d\\d;\\d\\d\\s+"
                            f"fps\\s+29.97, drop-frame/.test({text})"), \
            browser.eval(text)
        # The live tab's content is hidden meanwhile.
        assert browser.eval(f"getComputedStyle({card('md-tc:src')}"
                            ".querySelector('.pin-meta')).display") != "none"
        time.sleep(1.5)
        assert browser.eval(f"{tab('md-plain:src')}.hidden"), \
            "metadata tab on a pad without metadata"

        browser.call("Page.reload")
        assert browser.wait(f"!!{tab('md-tc:src')} && "
                            f"!{tab('md-tc:src')}.hidden", timeout=10)
        assert browser.wait(f"{tab('md-tc:src')}.classList.contains('on')"
                            f" && /timecode/.test({text})"), \
            "the metadata tab was not kept"
    finally:
        server.terminate()
        server.wait()


# KLV that pipeline-monitor does not decode: "decoded: not available" with
# the ⓘ link. With an add-on module that decodes it (the test module, from
# PM_ADDONS_PATH): the decoded value, no ⓘ.
def check_klv_decoding(browser, serve, addon):
    folder = tempfile.mkdtemp(prefix="pm-klv-")
    klv = os.path.join(folder, "telemetry.klv")
    packet = bytes([0x06, 0x0e, 0x2b, 0x34, 0x02, 0x0b, 0x01, 0x01, 0x0e,
                    0x01, 0x03, 0x01, 0x01, 0x00, 0x00, 0x00, 0x0e]) + b"x" * 14
    with open(klv, "wb") as f:
        f.write(packet * 3000)
    pipeline = (f'filesrc location="{klv.replace(chr(92), "/")}" '
                "blocksize=31 ! meta/x-klv,parsed=true ! "
                "identity name=telemetry sleep-time=40000 ! fakesink")
    card = "document.querySelector('.pin-card')"
    rows = (f"[...{card}.querySelectorAll('.pin-meta dt')].map(d => "
            "d.textContent + '=' + d.nextElementSibling.textContent)"
            ".join('|')")
    modules = os.path.join(folder, "addons")
    os.mkdir(modules)
    shutil.copy(addon, modules)

    for decoder in (False, True):
        server, url = start_server(
            serve, pipeline,
            env_extra={"PM_ADDONS_PATH": modules} if decoder else None)
        try:
            browser.call("Page.navigate", url=url)
            assert browser.wait(f"!!{element_selector('telemetry')}",
                                timeout=10)
            if not browser.eval(f"!!{card}"):
                pad = browser.eval(pad_id_expression("telemetry", "src"))
                assert browser.click_until(f'#graph [data-port="p{pad}"]',
                                           f"!!{card}"), "could not pin"
            tab = (f"[...{card}.querySelectorAll('.pin-tabs button')]"
                   ".find(b => b.textContent === 'metadata')")
            assert browser.wait(f"!{tab}.hidden", timeout=10), "no tab"
            browser.eval(f"{tab}.click()")
            if decoder:
                assert browser.wait(f"{rows}.includes('decoded=latitude "
                                    "52.2297, longitude 21.0122 (test "
                                    "decoder)')"), browser.eval(rows)
                assert browser.eval(f"!{card}.querySelector('.pin-meta-more')")
            else:
                assert browser.wait(f"{rows}.includes('type=MISB ST 0601 UAS "
                                    "Datalink') && "
                                    f"{rows}.includes('decoded=not available')"),\
                    browser.eval(rows)
                more = f"{card}.querySelector('.pin-meta-more')"
                assert browser.eval(f"{more}?.href") == \
                    "https://imaginarybit.com/"
                assert "Get in touch" in browser.eval(f"{more}.dataset.tip")
        finally:
            server.terminate()
            server.wait()
    browser.eval(f"{card}.querySelector('.pin-close').click()")
    shutil.rmtree(folder, ignore_errors=True)


# Negotiation fails when the source starts: the finding compares what each
# side handles, and a press on its place selects the element.
FORMAT_PIPELINE = "videotestsrc ! capsfilter name=cf ! fakesink"


PULL_PIPELINE = ("fakesrc can-activate-pull=true ! "
                 "fakesink can-activate-pull=true can-activate-push=false")


def check_pull_mode(browser, serve):
    server, url = start_server(serve, PULL_PIPELINE)
    try:
        browser.call("Page.navigate", url=url)
        sink = element_selector("fakesink0")
        assert browser.wait(f"!!{sink}", timeout=15), "no graph"
        tip = "document.querySelector('.tooltip')"
        browser.hover(f"{sink}?.querySelector('.pad[data-port]')")
        assert browser.wait(f"!{tip}.hidden && {tip}.textContent"
                            ".includes('modepull')"), "no pull mode in the tooltip"
        assert browser.eval(f"{tip}.textContent.includes("
                            "'no caps (data is pulled)')"), \
            "a pulled pad's tooltip waits for caps"
        browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)
        sink_id = browser.eval(f"{sink}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{sink_id}"] > rect.box',
            "document.querySelector('#details h2')?.textContent"
            " === 'fakesink0'"), "could not select the sink"
        cells = ("[...document.querySelectorAll('#details tr')].find(r => "
                 "r.cells[0]?.textContent === 'sink')")
        assert browser.wait(f"{cells}?.cells[1].textContent === 'pull'"), \
            "no mode in the details panel"
        assert browser.eval(f"{cells}.cells[4].dataset.tip.includes("
                            "'pulled')")
        close_details(browser)
    finally:
        server.terminate()
        server.wait()


# The "threads" view: links and elements in their thread's colour, a queue
# split where its input thread ends and its own starts, a legend, the
# threads named in tooltips; off again clears it. Nine queues: ten threads,
# more than the eight first colours, and still no two alike.
THREADS_PIPELINE = ("videotestsrc is-live=true name=tsrc ! queue name=tq ! " +
                    "".join(f"queue name=tq{i} ! " for i in range(2, 10)) +
                    "fakesink name=tsink")


# How different two "hsl(h s% l% / a)" fills look over the light page
# background: CIEDE2000 of the blended colours (about 10: clearly apart).
def fill_difference(a, b):
    def lab(colour):
        h, sat, light, alpha = map(float, re.findall(r"[\d.]+", colour))
        rgb = colorsys.hls_to_rgb(h / 360, light / 100, sat / 100)
        bg = (0xf6 / 255, 0xf7 / 255, 0xf9 / 255)
        rgb = [alpha * c + (1 - alpha) * k for c, k in zip(rgb, bg)]
        lin = [v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4
               for v in rgb]
        x = (0.4124 * lin[0] + 0.3576 * lin[1] + 0.1805 * lin[2]) / 0.95047
        y = 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2]
        z = (0.0193 * lin[0] + 0.1192 * lin[1] + 0.9505 * lin[2]) / 1.08883
        f = [t ** (1 / 3) if t > 0.008856 else 7.787 * t + 16 / 116
             for t in (x, y, z)]
        return (116 * f[1] - 16, 500 * (f[0] - f[1]), 200 * (f[1] - f[2]))

    (l1, a1, b1), (l2, a2, b2) = lab(a), lab(b)
    cb = (math.hypot(a1, b1) + math.hypot(a2, b2)) / 2
    g = 0.5 * (1 - math.sqrt(cb ** 7 / (cb ** 7 + 25 ** 7)))
    a1, a2 = (1 + g) * a1, (1 + g) * a2
    c1, c2 = math.hypot(a1, b1), math.hypot(a2, b2)
    h1 = math.degrees(math.atan2(b1, a1)) % 360
    h2 = math.degrees(math.atan2(b2, a2)) % 360
    dh = 0 if c1 * c2 == 0 else (h2 - h1 + 180) % 360 - 180
    dl, dc = l2 - l1, c2 - c1
    dhh = 2 * math.sqrt(c1 * c2) * math.sin(math.radians(dh / 2))
    lm, cm = (l1 + l2) / 2, (c1 + c2) / 2
    hm = h1 + h2 if c1 * c2 == 0 else (h1 + h2) / 2 if abs(h1 - h2) <= 180 \
        else (h1 + h2 + 360) / 2 if h1 + h2 < 360 else (h1 + h2 - 360) / 2
    t = (1 - 0.17 * math.cos(math.radians(hm - 30)) +
         0.24 * math.cos(math.radians(2 * hm)) +
         0.32 * math.cos(math.radians(3 * hm + 6)) -
         0.20 * math.cos(math.radians(4 * hm - 63)))
    rc = 2 * math.sqrt(cm ** 7 / (cm ** 7 + 25 ** 7))
    rt = -math.sin(math.radians(60 * math.exp(-((hm - 275) / 25) ** 2))) * rc
    sl = 1 + 0.015 * (lm - 50) ** 2 / math.sqrt(20 + (lm - 50) ** 2)
    sc, sh = 1 + 0.045 * cm, 1 + 0.015 * cm * t
    return math.sqrt((dl / sl) ** 2 + (dc / sc) ** 2 + (dhh / sh) ** 2 +
                     rt * (dc / sc) * (dhh / sh))


DOT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data",
                       "dot")

# Reads a .dot in the page (dot.js): {elements, pads, links, caps,
# accepts}, or {error}.
DOT_COUNT = """async (text) => { const m = await import('/dot.js');
  try { const g = m.dotToGraph(m.parseDot(text));
    let elements = 0, pads = 0, caps = 0, accepts = 0;
    const v = (e) => { elements++; for (const p of e.pads) { pads++;
      if (p.caps) caps++; if (p.accepts) accepts++; }
      e.children.forEach(v); };
    g.pipelines.forEach(v);
    return {elements, pads, links: g.links.length, caps, accepts};
  } catch (e) { return {error: String(e)}; } }"""


# GStreamer's .dot of a running pipeline (GET /api/dot) read by the page
# gives the same elements, bins, pads and links as the tracer's own graph
# of that moment; the sample files are read whole, at every detail level.
def check_dot_reading(browser, serve):
    pipelines = [
        # Not "t": serve adds and removes a branch on a tee of that name,
        # which could come between the two readings.
        "videotestsrc is-live=true ! tee name=split split. ! queue ! "
        "fakesink split. ! queue ! fakesink",
        "videotestsrc is-live=true ! jpegenc ! decodebin3 ! videoconvert ! "
        "queue ! fakesink sync=true",
        "audiotestsrc is-live=true ! audioconvert ! audioresample ! queue ! "
        "fakesink sync=true",
    ]
    compare = """async () => {
      const m = await import('/dot.js');
      const graph = await (await fetch('/api/graph')).json();
      const dot = await (await fetch('/api/dot?pipeline=' +
        graph.pipelines[0].id)).text();
      const real = await (await fetch('/api/graph')).json();
      const read = m.dotToGraph(m.parseDot(dot));
      const flat = (g) => { const els = {}, pads = {}, byId = {};
        const v = (e) => { els[e.path] = e.bin;
          for (const p of e.pads) { byId[p.id] = p.path;
            pads[p.path] = [p.direction, !!p.ghost, p.presence ?? null]; }
          e.children.forEach(v); };
        g.pipelines.forEach(v);
        const links = g.links.filter(l => byId[l.src] && byId[l.sink])
          .map(l => byId[l.src] + ' > ' + byId[l.sink]).sort();
        return {els, pads, links}; };
      const a = flat(real), b = flat(read), out = [];
      const keys = (x) => Object.keys(x).sort().join('|');
      if (keys(a.els) !== keys(b.els)) out.push('elements');
      for (const k in a.els) if (a.els[k] !== b.els[k]) out.push('bin ' + k);
      if (keys(a.pads) !== keys(b.pads)) out.push('pads');
      for (const k in b.pads) { const [d, g, p] = b.pads[k];
        if (a.pads[k] && (a.pads[k][0] !== d || a.pads[k][1] !== g ||
            (p !== null && a.pads[k][2] !== p))) out.push('pad ' + k); }
      if (a.links.join() !== b.links.join()) out.push('links');
      return {elements: Object.keys(b.els).length, differences: out};
    }"""
    for description in pipelines:
        server, url = start_server(serve, description)
        try:
            browser.call("Page.navigate", url=url)
            assert browser.wait(f"{NODES} > 2", timeout=15)
            time.sleep(1.5)
            result = browser.eval(f"({compare})()")
            assert not result["differences"] and result["elements"] > 2, \
                f"{description}: the .dot reads differently: {result}"
        finally:
            server.terminate()
            server.wait()
    # The samples (tests/make-dot-fixtures.py): whole, at every level; read
    # before negotiation, links say what each side accepts.
    server, url = start_server(serve, "videotestsrc ! fakesink")
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"{NODES} > 0", timeout=15)
        expected = {"tee": (7, 10, 5), "names": (4, 4, 2), "mux": (10, 16, 8)}
        for name in sorted(os.listdir(DOT_DIR)):
            with open(os.path.join(DOT_DIR, name), encoding="utf-8") as f:
                got = browser.eval(f"({DOT_COUNT})({json.dumps(f.read())})")
            assert "error" not in got, f"{name}: {got}"
            pipeline, level = name.split(".")[:2]
            if pipeline in expected:
                assert (got["elements"], got["pads"], got["links"]) == \
                    expected[pipeline], f"{name}: {got}"
            if level == "ready":
                assert got["accepts"] > 0, f"{name}: nothing accepted: {got}"
            if level == "states":
                assert got["caps"] == 0, f"{name}: caps without the flag"
        # Not a GStreamer graph, or damaged: refused, never a page error.
        for text in ("", "graph g { a -- b }", "digraph g {", "digraph",
                     "digraph g { subgraph cluster_x { ", "{" * 300,
                     "digraph g { a -> }", "\x00digraph"):
            got = browser.eval(f"({DOT_COUNT})({json.dumps(text)})")
            assert "error" in got, f"{text!r} was read: {got}"
        assert not browser.errors, f"errors in the page: {browser.errors}"
    finally:
        server.terminate()
        server.wait()


# A .dot added to the viewer: one moment, named by its file; the factory
# looked up; what does not apply (performance, problems, log) hidden.
def check_dot_viewer(browser):
    banner = "document.getElementById('viewing')"
    path = os.path.join(DOT_DIR, "names.all.dot")
    browser.set_file("#file-input", path)
    open_added(browser, "names.all.dot")
    assert browser.wait(f"!{banner}.hidden && document.getElementById("
                        "'viewing-text').textContent.startsWith("
                        "'names.all.dot')"), "the .dot did not open"
    assert browser.eval("['performance-counter', 'problems-counter', "
                        "'log-counter'].every(id => getComputedStyle("
                        "document.getElementById(id)).display === 'none')"), \
        "panels that do not apply are shown"
    odd = 'a b "c" ł'
    assert browser.wait(f"!!{element_selector(odd)}"), "no element by name"
    node = browser.eval(f"{element_selector(odd)}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        f"document.querySelector('#details h2')?.textContent === "
        f"{json.dumps(odd)}"), "could not select it"
    factory = ("[...document.querySelectorAll('#details dl dt')].find(d => "
               "d.textContent === 'factory')?.nextElementSibling.textContent")
    assert browser.eval(factory) == "identity (looked up from the type)", \
        browser.eval(factory)
    # Why the list of properties is short.
    assert browser.eval("(n => n && getComputedStyle(n).display !== 'none')("
                        "document.querySelector('#details .dot-note'))"), \
        "no note on a .dot's properties"
    close_details(browser)
    browser.click("#viewing-close")
    assert browser.wait(f"{banner}.hidden")
    assert browser.eval("getComputedStyle(document.getElementById("
                        "'problems-counter')).display !== 'none'"), \
        "the panels stay hidden after the .dot is closed"


# A phone: the page as wide as the screen, the header in two rows; a pinch
# zooms the graph, a tap on an element shows its details.
# Property times follow the "time:" button, in the details and on a pinned
# property, and are back as they were with the button back on auto.
def check_property_units(browser, serve):
    server, url = start_server(serve, "videotestsrc is-live=true ! "
                               "queue name=pu-q ! fakesink")
    unit = "document.getElementById('time-unit')"
    row = ("[...document.querySelectorAll('#details .props tr')].find(r => "
           "r.children[1]?.textContent === 'max-size-time')")
    card = ("[...document.querySelectorAll('.pin-card')].find(c => c"
            ".textContent.includes('max-size-time'))")
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('pu-q')}", timeout=15)
        assert browser.eval(f"{unit}.textContent") == "time: auto"
        node = browser.eval(f"{element_selector('pu-q')}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{node}"] > rect.box',
            "document.querySelector('#details h2')?.textContent === 'pu-q'")
        assert browser.wait(f"{row}?.children[2].textContent === '1.000 s'"), \
            browser.eval(f"{row}?.children[2].textContent")
        browser.eval(f"{row}.scrollIntoView({{block: 'center'}})")
        browser.eval(f"{row}.querySelector('.pin-prop').id = 'pu-pin'")
        assert browser.click_until("#pu-pin", f"!!{card}"), "did not pin"
        assert browser.wait(f"{card}?.textContent.includes('1.000 s')"), \
            browser.eval(f"{card}?.textContent")
        # auto -> ns -> ms
        for _ in range(2):
            browser.eval(f"{unit}.click()")
        assert browser.eval(f"{unit}.textContent") == "time: ms"
        assert browser.wait(f"{row}?.children[2].textContent === "
                            "'1000.000 ms'"), \
            browser.eval(f"{row}?.children[2].textContent")
        assert browser.wait(f"{card}?.textContent.includes('1000.000 ms')"), \
            browser.eval(f"{card}?.textContent")
        # ms -> s -> auto
        for _ in range(2):
            browser.eval(f"{unit}.click()")
        assert browser.eval(f"{unit}.textContent") == "time: auto"
        assert browser.wait(f"{card}?.textContent.includes('1.000 s')")
        browser.eval(f"{card}.querySelector('.pin-prop-close').click()")
        assert browser.wait(f"!{card}"), "the pin did not go"
        browser.eval("document.getElementById('details').scrollTop = 0")
        close_details(browser)
    finally:
        server.terminate()
        server.wait()


def check_phone(browser, serve):
    server, url = start_server(serve, "videotestsrc is-live=true ! "
                               "queue name=ph-q ! fakesink name=ph-sink")
    browser.call("Emulation.setDeviceMetricsOverride", width=393, height=852,
                 deviceScaleFactor=1, mobile=True)
    browser.call("Emulation.setTouchEmulationEnabled", enabled=True,
                 maxTouchPoints=5)
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('ph-q')}", timeout=15)
        time.sleep(1)
        # Against the screen: on a phone, innerWidth grows with a page that
        # is too wide.
        wide = ("[...document.querySelectorAll('header > *:not([hidden]), "
                ".toolbar > *')].filter(e => e.getBoundingClientRect().right "
                "> visualViewport.width + 1).map(e => e.id || e.className)")
        assert browser.eval(f"document.documentElement.scrollWidth <= "
                            f"visualViewport.width + 1 && {wide}.length === 0"),\
            "wider than the screen: " + str(browser.eval(wide)) + " page " + \
            str(browser.eval("document.documentElement.scrollWidth"))
        scale = ("(t => t ? Number(t.match(/scale\\(([\\d.]+)\\)/)"
                 f"?.[1] ?? 1) : 1)({TRANSFORM})")
        before = browser.eval(scale)
        r = browser.eval("(r => [r.left + r.width / 2, r.top + r.height / 2])"
                         "(document.getElementById('graph')"
                         ".getBoundingClientRect())")
        cx, cy = r

        def touch(kind, d):
            points = [] if kind == "touchEnd" else [
                {"x": cx - d, "y": cy, "id": 1}, {"x": cx + d, "y": cy,
                                                   "id": 2}]
            browser.call("Input.dispatchTouchEvent", type=kind,
                         touchPoints=points)
        touch("touchStart", 30)
        for d in (45, 60, 75, 90):
            touch("touchMove", d)
        touch("touchEnd", 0)
        after = browser.eval(scale)
        assert after > before * 2.5, \
            f"a pinch did not zoom: {before} -> {after}"
        # A tap on the queue: its details.
        box = browser.eval(f"(r => [r.left + r.width / 2, r.top + 8])("
                           f"{element_selector('ph-q')}.querySelector("
                           "':scope > rect.box').getBoundingClientRect())")
        for kind in ("touchStart", "touchEnd"):
            browser.call("Input.dispatchTouchEvent", type=kind, touchPoints=[]
                         if kind == "touchEnd" else [{"x": box[0],
                                                      "y": box[1]}])
        assert browser.wait("document.querySelector('#details h2')"
                            "?.textContent === 'ph-q'"), \
            "a tap did not show the element's details"
        close_details(browser)
    finally:
        browser.call("Emulation.setTouchEmulationEnabled", enabled=False)
        browser.call("Emulation.clearDeviceMetricsOverride")
        server.terminate()
        server.wait()


# Two pads close together, both pinned: the second card goes where it
# does not cover the first.
def check_pin_cards_apart(browser, serve):
    server, url = start_server(serve, "videotestsrc is-live=true ! "
                               "identity name=pc ! fakesink")
    cards = "document.querySelectorAll('.pin-card')"
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('pc')}", timeout=15)
        browser.eval(f"{cards}.forEach(c => c.querySelector('.pin-close')"
                     "?.click())")
        for pad in ("sink", "src"):
            port = browser.eval(pad_id_expression("pc", pad))
            browser.click_point(f"document.querySelector('#graph "
                                f"[data-port=\"p{port}\"]')")
        assert browser.wait(f"{cards}.length === 2 && [...{cards}].every("
                            "c => /[0-9]/.test(c.textContent))"), "no cards"
        time.sleep(1)
        rects = browser.eval(f"[...{cards}].map(c => (r => [r.left, r.top, "
                             "r.right, r.bottom])(c.getBoundingClientRect()))")
        a, b = rects
        assert a[2] <= b[0] or b[2] <= a[0] or a[3] <= b[1] or b[3] <= a[1], \
            f"the pin cards cover each other: {rects}"
        # Both in view: at least their title rows.
        view = browser.eval("(r => [r.left, r.top, r.right, r.bottom])("
                            "document.getElementById('graph')"
                            ".getBoundingClientRect())")
        assert all(r[0] >= view[0] and r[2] <= view[2] and r[1] >= view[1]
                   and r[1] + 40 <= view[3] for r in rects), \
            f"a pin card is out of view: {rects} in {view}"
        browser.eval(f"{cards}.forEach(c => c.querySelector('.pin-close')"
                     "?.click())")
    finally:
        server.terminate()
        server.wait()


# A funnel fed by two threads at once: its output in grey, both threads
# named, and the graph not sent again on every buffer. (A syncing sink
# would let one queue wait for the funnel's lock for seconds on Linux.)
def check_funnel_threads(browser, serve):
    server, url = start_server(serve, "funnel name=fun ! fakesink name=fsink "
                               "sync=false videotestsrc is-live=true ! queue "
                               "name=fq1 ! fun. videotestsrc is-live=true ! "
                               "queue name=fq2 ! fun.")
    legend = "document.getElementById('threads-legend')"
    # Counts the graphs the page receives.
    count = browser.call(
        "Page.addScriptToEvaluateOnNewDocument", source=(
            "window.__graphs = 0; const Open = WebSocket; window.WebSocket ="
            " function (...a) { const ws = new Open(...a); ws.addEventListener"
            "('message', e => { if (typeof e.data === 'string' && e.data"
            ".includes('\"type\":\"graph\"')) window.__graphs++; }); "
            "return ws; };"))["identifier"]
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('fsink')}", timeout=15)
        if browser.eval("document.getElementById('threads')"
                        ".getAttribute('aria-pressed') !== 'true'"):
            browser.click("#threads")
        assert browser.wait(f"{legend}.textContent.includes("
                            "'several threads at once')"), \
            "legend: " + str(browser.eval(f"{legend}.textContent"))
        title = (f"{element_selector('fsink')}.querySelector(':scope > "
                 "title').textContent")
        assert browser.wait(f"/threads: fq[12]:src and fq[12]:src$/"
                            f".test({title})"), \
            "sink's tooltip: " + str(browser.eval(title))
        # The graph stays as it is while both threads push.
        before = browser.eval("window.__graphs")
        time.sleep(3)
        graphs = browser.eval("window.__graphs") - before
        assert before > 0 and graphs <= 1, \
            f"the graph was sent {graphs} times in 3 s"
    finally:
        browser.call("Page.removeScriptToEvaluateOnNewDocument",
                     identifier=count)
        server.terminate()
        server.wait()


def check_threads_view(browser, serve):
    server, url = start_server(serve, THREADS_PIPELINE)
    legend = "document.getElementById('threads-legend')"
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('tsink')}", timeout=15), \
            "no graph"
        if browser.eval("document.getElementById('threads')"
                        ".getAttribute('aria-pressed') === 'true'"):
            browser.click("#threads")
        browser.click("#threads")
        assert browser.wait(f"!{legend}.hidden && {legend}.textContent"
                            f".includes('tsrc:src') && {legend}.textContent"
                            f".includes('tq:src')"), \
            "legend: " + str(browser.eval(
                f"JSON.stringify({{hidden: {legend}.hidden, text: "
                f"{legend}.textContent, pressed: document.getElementById("
                f"'threads').getAttribute('aria-pressed')}})"))
        strokes = ("[...document.querySelectorAll('#graph path.edge')]"
                   ".map(p => p.style.stroke)")
        assert browser.wait(f"(s => s.length === 10 && s.every(Boolean) && "
                            f"new Set(s).size === 10)({strokes})"), \
            "links not in ten thread colours: " + str(browser.eval(strokes))
        # Both halves of every queue look clearly different as pale fills.
        halves = browser.eval(
            "[...document.querySelectorAll('#graph linearGradient')]"
            ".map(g => [...g.querySelectorAll('stop')].map(s => "
            "s.getAttribute('stop-color')))")
        assert len(halves) == 9, f"queues not split: {halves}"
        for left, right in halves:
            assert fill_difference(left, right) >= 9.5, \
                f"a queue's two threads look alike: {left} / {right}"
        # The whole program in the header: CPU and memory.
        perf = "document.getElementById('process-perf')"
        assert browser.wait(f"!{perf}.hidden && /^CPU \\d+ % · [\\d.]+ "
                            f"(MiB|GiB)$/.test({perf}.textContent)"), \
            "no CPU and memory in the header: " + str(browser.eval(
                f"{perf}.textContent"))
        # CPU per thread from the "performance" message, once a second.
        cpu = (f"[...{legend}.querySelectorAll('.cpu')].map(c => "
               "c.textContent)")
        assert browser.wait(f"(c => c.length === 12 && c.every(t => "
                            f"/^\\d+ %$/.test(t)))({cpu})", timeout=10), \
            "no CPU in the legend: " + str(browser.eval(cpu))
        # The program's main thread on its own row.
        assert browser.eval(f"!{legend}.querySelector('.main-thread')"
                            ".hidden"), "no main thread in the legend"
        box = "(n => n?.querySelector(':scope > rect.box').style.fill)"
        assert browser.eval(f"{box}({element_selector('tq')})")\
            .find("thread-split-") >= 0, "the queue is not split"
        fill = browser.eval(f"{box}({element_selector('tsink')})")
        assert fill and "thread-split-" not in fill, \
            f"the sink has no thread colour: {fill!r}"
        # The threads by name: the sink's own tooltip, the queue's.
        assert browser.eval(f"{element_selector('tsink')}.querySelector("
                            "':scope > title').textContent.endsWith("
                            "'thread: tq9:src')"), "no thread in the tooltip"
        tip = "document.querySelector('.tooltip')"
        browser.hover(f"{element_selector('tq')}?.querySelector('rect.box')")
        assert browser.wait(f"!{tip}.hidden && {tip}.textContent.includes("
                            "'tsrc:src → tq:src')"), \
            "no threads in the queue's tooltip: " + str(browser.eval(
                f"{tip}.textContent"))
        browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)
        # The header's buttons keep their whole label in a narrow window;
        # the times line gives way instead.
        size = browser.eval("[innerWidth, innerHeight]")
        browser.call("Emulation.setDeviceMetricsOverride", width=1000,
                     height=700, deviceScaleFactor=1, mobile=False)
        cut = ("['performance-counter', 'recordings-counter', "
               "'problems-counter'].filter(id => { const b = "
               "document.getElementById(id); return b.scrollWidth > "
               "b.clientWidth + 1; })")
        assert browser.wait(f"{cut}.length === 0"), \
            "header buttons cut off: " + str(browser.eval(cut))
        # Back to its own size before the next click lands: set it back by
        # name (clearing alone could be applied late on a busy machine),
        # then clear, which then changes nothing.
        browser.call("Emulation.setDeviceMetricsOverride", width=size[0],
                     height=size[1], deviceScaleFactor=1, mobile=False)
        assert browser.wait(f"innerWidth === {size[0]}"), \
            f"the window kept {browser.eval('innerWidth')} px"
        browser.call("Emulation.clearDeviceMetricsOverride")
        time.sleep(0.3)
        # The Performance panel: the streaming threads with the elements
        # each runs; a click on one selects it; other threads summed, or
        # one by one.
        open_panel(browser, "performance")
        body = "document.getElementById('performance-body')"
        assert browser.wait(f"{body}.textContent.includes('tsrc:src') && "
                            f"{body}.textContent.includes('tq9:src') && "
                            f"{body}.textContent.includes('other threads')"), \
            "performance: " + str(browser.eval(f"{body}.textContent"))
        # The rows of the other threads one by one (live: how many changes
        # from second to second, so their own rows, not a count).
        others = f"{body}.querySelectorAll('tr.perf-other').length"
        toggle = f"{body}.querySelector('.perf-toggle')"
        assert browser.eval(f"{toggle}.textContent") == "+"
        assert browser.eval(others) == 0
        browser.eval(f"{toggle}.click()")
        assert browser.wait(f"{others} > 0 && {toggle}.textContent === "
                            f"'−' && {toggle}.getAttribute('aria-expanded') "
                            "=== 'true'"), \
            "the other threads not listed one by one"
        browser.eval(f"{toggle}.click()")
        assert browser.wait(f"{others} === 0 && {toggle}.textContent === "
                            "'+'"), "the other threads not added up again"
        link = (f"[...{body}.querySelectorAll('.perf-element')].find(b => "
                "b.textContent === 'tsink')")
        browser.eval(f"{link}.click()")
        assert browser.wait("document.querySelector('#details h2')"
                            "?.textContent === 'tsink'"), \
            "a click on an element in the panel did not select it"
        close_details(browser)
        close_panel(browser, "performance")
        # A new element shows by its border, not over its thread's colour.
        assert browser.eval(f"(n => {{ n.classList.add('appeared'); "
                            "return getComputedStyle(n.querySelector(':scope "
                            "> rect.box')).animationName; })("
                            f"{element_selector('tq')})") == \
            "appeared-border", "a new element hides its thread colour"
        browser.click("#threads")
        assert browser.wait(f"{legend}.hidden && ({strokes}).every(s => !s)"), \
            "the threads view did not turn off"
        assert not browser.errors, f"errors in the page: {browser.errors}"
    finally:
        server.terminate()
        server.wait()


def check_format_finding(browser, serve):
    # It fails at once and ends: it waits for the page to be there.
    server, url = start_server(serve, FORMAT_PIPELINE, "--set-caps",
                               "cf=audio/x-raw", wait=True)
    try:
        browser.call("Page.navigate", url=url)
        caps = "document.querySelector('#findings-rows .finding-caps')"
        assert browser.wait(f"!!{caps}", timeout=15), \
            "no format comparison in the finding"
        assert browser.eval(f"{caps}.querySelectorAll('.finding-caps-side')"
                            ".length === 2")
        assert browser.eval(f"!!{caps}.querySelector('.caps-media.differs')"), \
            "the different media types are not marked"
        assert browser.eval("/[0-9]+× · [0-9]+ (s|min) ago/.test(document."
                            "querySelector('#findings-rows .finding-count')"
                            ".textContent)"), "no count and time"
        # It ends right after failing: while it tears its pipeline down,
        # the finding's element is briefly not in the graph and a click on
        # its place does nothing. Once it has ended, the last graph is back.
        assert browser.wait("document.getElementById('connection')"
                            ".textContent === 'program ended'"), \
            "the program did not end"
        open_panel(browser, "problems")
        assert browser.wait("!document.getElementById('findings-panel')"
                            ".hidden")
        browser.click("#findings-rows .finding.error .finding-place")
        # If the click is lost, show what happened: the clicks, the
        # details panel, and the finding's element in the graph.
        assert browser.wait("!!document.querySelector('#details h2')"), \
            "pressing the place did not select the element\n" + \
            browser.history() + "\nplace: " + browser.eval(
                "JSON.stringify([...document.querySelectorAll("
                "'#findings-rows .finding-place')].map(p => [p.textContent, "
                "p.disabled])) + ', graph nodes: ' + "
                "document.querySelectorAll('#graph .node').length")
        close_panel(browser, "problems")
    finally:
        if server.poll() is None:
            server.terminate()
            server.wait()


# Record, stop, snapshot, download and delete from the panel.
# A recording saved around a problem while the Recordings panel is closed
# shows as a count on its button; opening the panel clears it. Those there
# when the page opened count as seen. (The page hears of the new file when
# the list is sent again: here after a delete.)
def check_problem_count(browser, serve):
    def recording(name, kind):
        started = int(time.time() * 1e6)
        header = {"format": "pipeline-monitor-recording", "version": 1,
                  "protocol": 1, "kind": kind, "started": started,
                  "hello": {"version": "0", "program": "t", "pid": 1}}
        if kind == "problem":
            header["reason"] = "p/q has been full for 5 s"
        with open(os.path.join(RECORDINGS, name), "w") as f:
            f.write(json.dumps(header) + "\n" + json.dumps(
                {"type": "end", "protocol": 1, "time": started + 1000000,
                 "reason": kind}) + "\n")

    old = "pipeline-monitor-t-20261209-100000-problem-full.jsonl"
    new = "pipeline-monitor-t-20261209-100100-problem-stalled.jsonl"
    dummy = "pipeline-monitor-t-20261209-100200.jsonl"
    recording(old, "problem")
    server, url = start_server(serve, RESTART_PIPELINE)
    counter = "document.getElementById('recordings-counter')"
    badge = f"{counter}.querySelector('.count')"
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('q-r')}", timeout=10)
        if not browser.eval("document.getElementById('recordings-panel')"
                            ".hidden"):
            browser.click("#recordings-close")
        assert browser.wait("document.getElementById('recordings-panel')"
                            ".hidden")
        time.sleep(1)
        assert browser.eval(f"!{badge}"), "an old one counted as new"
        recording(new, "problem")
        recording(dummy, "recording")
        ws = WebSocket(url.replace("http://", "ws://").rstrip("/") + "/ws")
        ws.send(json.dumps({"type": "record-delete", "name": dummy}))
        assert browser.wait(f"{badge}?.textContent === '1' && "
                            f"{badge}.classList.contains('warning')"), \
            browser.eval(f"{counter}.outerHTML")
        assert "since you last looked" in browser.eval(f"{counter}.title")
        open_panel(browser, "recordings")
        assert browser.wait(f"!{badge}"), browser.eval(f"{counter}.outerHTML")
        ws.close()
    finally:
        server.terminate()
        server.wait()
        for name in (old, new, dummy):
            if os.path.exists(os.path.join(RECORDINGS, name)):
                os.remove(os.path.join(RECORDINGS, name))


def press_space(browser):
    browser.call("Input.dispatchKeyEvent", type="keyDown", key=" ",
                 code="Space", windowsVirtualKeyCode=32, text=" ")
    browser.call("Input.dispatchKeyEvent", type="keyUp", key=" ",
                 code="Space", windowsVirtualKeyCode=32)


# Space: on a live page, recording starts and stops (the list closed); not
# while typing in a field, nor with a button focused (Space presses that);
# in a recording, play and pause.
def check_space(browser, serve):
    server, url = start_server(serve, RESTART_PIPELINE)
    count = "document.querySelector('#recordings-counter .count')"
    play = "document.getElementById('play')"
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('q-r')}", timeout=10)
        assert browser.wait("!document.getElementById('record').disabled")
        assert browser.eval("document.getElementById('recordings-panel')"
                            ".hidden")
        assert browser.eval("document.getElementById('record').title") == \
            "Space"
        browser.eval("document.activeElement?.blur()")
        press_space(browser)
        assert browser.wait(f"{count}?.textContent.startsWith('●')"), \
            "Space did not start recording"
        time.sleep(1.5)
        press_space(browser)
        assert browser.wait(f"!{count}"), "Space did not stop recording"
        # Typing in a field: a space in it, nothing else.
        browser.eval("(i => { i.id = 'space-field'; document.body.append(i);"
                     " i.focus(); })(document.createElement('input'))")
        press_space(browser)
        time.sleep(1)
        assert not browser.eval(f"!!{count}"), "recording from a field"
        assert browser.eval("document.getElementById('space-field').value") \
            == " "
        browser.eval("document.getElementById('space-field').remove()")
        # A button focused: Space presses it (the caps on all links, on and
        # off again), and starts nothing.
        caps = "document.getElementById('caps-labels')"
        before = browser.eval(f"{caps}.getAttribute('aria-pressed')")
        browser.eval(f"{caps}.focus()")
        press_space(browser)
        assert browser.wait(f"{caps}.getAttribute('aria-pressed') !== "
                            f"{json.dumps(before)}"), "Space did not press it"
        time.sleep(1)
        assert not browser.eval(f"!!{count}"), "recording from a button"
        press_space(browser)
        assert browser.wait(f"{caps}.getAttribute('aria-pressed') === "
                            f"{json.dumps(before)}")
        browser.eval(f"{caps}.blur()")
        # The recording just made, opened in the viewer (by its name, as the
        # live page opens it): Space plays and pauses.
        open_panel(browser, "recordings")
        name = ("document.querySelector('#recordings-rows .rec-row"
                "[data-name]')?.dataset.name")
        assert browser.wait(f"!!{name}")
        recording = browser.eval(name)
        # (Only the hash changed would not load the page again.)
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=url + "#viewer=" +
                     urllib.parse.quote(recording, safe=""))
        assert browser.wait("!document.getElementById('viewing').hidden && "
                            "document.getElementById('play-time')"
                            ".textContent !== ''", timeout=10), \
            browser.eval("document.getElementById('play-time').textContent")
        assert browser.wait(f"{play}.title === 'Play (Space)'"), \
            browser.eval(f"{play}.title + ' | ' + {play}.textContent + ' | ' "
                         "+ document.getElementById('play-time').textContent")
        browser.eval("document.activeElement?.blur()")
        press_space(browser)
        assert browser.wait(f"{play}.title === 'Pause (Space)'"), \
            "Space did not play"
        press_space(browser)
        assert browser.wait(f"{play}.title === 'Play (Space)'"), \
            "Space did not pause"
        browser.click("#viewing-close")
    finally:
        server.terminate()
        server.wait()


def check_recordings(browser, serve):
    server, url = start_server(serve, RESTART_PIPELINE)
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('q-r')}", timeout=10)
        counter = "document.getElementById('recordings-counter')"
        rows = "document.querySelectorAll('#recordings-rows .rec-row')"
        open_panel(browser, "recordings")
        assert browser.wait("!document.getElementById('recordings-panel')"
                            ".hidden")
        assert browser.wait("!document.getElementById('record').disabled")
        browser.click("#record")
        count = f"{counter}.querySelector('.count')"
        assert browser.wait(f"{count}?.textContent.startsWith('●')"), \
            "no running recording in the header"
        # Updated about once a second: at least 2 s, not an exact text.
        assert browser.wait(f"(m => m && Number(m[1]) * 60 + Number(m[2]) "
                            f">= 2)(/([0-9]+):([0-9]{{2}}) · [0-9.]+ "
                            f"(B|KB|MB)$/.exec({count}?.textContent))",
                            timeout=10), \
            "the running recording's time and size do not grow"
        browser.click("#record")
        assert browser.wait(f"!{count} && {rows}.length === 1"), \
            "recording did not stop"
        # The panel's top edge resizes it.
        height = browser.eval("document.getElementById('recordings-panel')"
                              ".offsetHeight")
        browser.drag("#recordings-panel .panel-resize", 0, -80)
        assert browser.wait("document.getElementById('recordings-panel')"
                            f".offsetHeight > {height + 40}"), "no resize"
        browser.click("#snapshot")
        assert browser.wait(f"{rows}.length === 2 && {rows}[0].querySelector("
                            "'.rec-kind').textContent === 'snapshot' && "
                            f"!{rows}[0].classList.contains('running')",
                            timeout=8), "no snapshot in the list"
        name = browser.eval(f"{rows}[1].dataset.name")
        text = browser.eval(f"fetch('api/recordings/' + "
                            f"{json.dumps(name)}).then(r => r.text())")
        assert text.startswith('{"format":"pipeline-monitor-recording"'), \
            "download is not a recording"
        assert '"view":{"pins":' in text.split("\n")[0], "no view saved"
        check_viewer(browser, rows, url)
        # Delete asks for a second click.
        for _ in range(2):
            browser.eval(f"{rows}[0].querySelector('.rec-delete').click()")
            browser.eval(f"{rows}[0].querySelector('.rec-delete').click()")
            time.sleep(0.5)
        assert browser.wait(f"{rows}.length === 0"), "recordings not deleted"
        # A header above the rows, as the log's.
        browser.click("#snapshot")
        assert browser.wait("document.querySelector('#recordings-rows "
                            ".rec-columns')?.textContent.includes('started')")
        # Recording when the program goes: stopped, a recording like the
        # others, its buttons greyed out. (Record waits for the snapshot.)
        assert browser.wait(f"{rows}.length === 1 && !{rows}[0].classList"
                            ".contains('running') && !document"
                            ".getElementById('record').disabled")
        browser.click("#record")
        assert browser.wait(f"{count}?.textContent.startsWith('●')")
        server.kill()
        server.wait()
        assert browser.wait(f"!{count}?.textContent.startsWith('●') && "
                            f"{rows}.length === 2 && ![...{rows}].some(r => "
                            f"r.classList.contains('running')) && "
                            f"[...{rows}].every(r => r.querySelector("
                            f"'.rec-open')?.disabled)", timeout=10), \
            browser.eval("document.getElementById('recordings-rows')"
                         ".innerText")
        assert not browser.errors, f"errors in the page: {browser.errors}"
        close_panel(browser, "recordings")
    finally:
        if server.poll() is None:
            server.terminate()
            server.wait()


# The row of a file added from this computer.
def added_row(name):
    return ("[...document.querySelectorAll('#recordings-rows .rec-row.added')]"
            f".find(r => r.dataset.file === {json.dumps(name)})")


# Opens an added file from the list, with the mouse.
def open_added(browser, name):
    open_panel(browser, "recordings")
    assert browser.wait(f"!!{added_row(name)}"), f"{name} not in the list"
    browser.click_point(f"{added_row(name)}.querySelector('.rec-open')")


# Open a recording read-only, from the list and from a file, and close it.
def check_viewer(browser, rows, url):
    banner = "document.getElementById('viewing')"
    status = "document.getElementById('connection')"
    name = browser.eval(f"{rows}[1].dataset.name")
    # In the live page, Open opens a viewer tab; this one keeps monitoring.
    browser.click_point(f"{rows}[1].querySelector('.rec-open')")
    tab = browser.other_tab("#viewer=" + urllib.parse.quote(name, safe=""))
    closed = False
    try:
        assert tab.wait(f"!{banner}.hidden"), "Open: the tab shows nothing"
        assert not tab.errors, f"errors in the viewer tab: {tab.errors}"
        # Close: back to the live page (the tab it opened goes).
        tab.eval("document.getElementById('viewing-close').click()")
        deadline = time.time() + 10
        while time.time() < deadline and not closed:
            targets = json.load(urllib.request.urlopen(
                f"http://127.0.0.1:{browser.port}/json/list"))
            closed = all(t["id"] != tab.target for t in targets)
            time.sleep(0.2)
        assert closed, "Close did not go back to the live page"
    finally:
        if not closed:
            tab.close_tab()
    assert browser.eval(f"{status}.textContent === 'connected'")

    # Add file… puts a file from this computer in the list; its Open opens
    # a viewer tab that shows it (also after a reload).
    path = os.path.join(RECORDINGS, name)
    open_panel(browser, "recordings")
    browser.set_file("#file-input", path)
    row = added_row(name)
    assert browser.wait(f"!!{row} && {row}.querySelector('.rec-source')"
                        ".textContent.includes('file')"), "file not added"
    browser.click_point(f"{row}.querySelector('.rec-open')")
    tab = browser.other_tab("#viewer-file")
    try:
        assert tab.wait(f"!{banner}.hidden && {banner}.textContent"
                        ".includes('Recording of serve')"), \
            "an added file did not open in the viewer tab"
        tab.call("Page.reload")
        assert tab.wait(f"!{banner}.hidden"), \
            "an added file not shown again after a reload of its tab"
        assert not tab.errors, f"errors in the viewer tab: {tab.errors}"
    finally:
        tab.close_tab()
    assert browser.eval(f"{status}.textContent === 'connected'")
    # Remove takes it off the list only.
    browser.click_point(f"{row}.querySelector('.rec-remove')")
    assert browser.wait(f"!{row}"), "Remove did not take the file off"
    assert os.path.exists(path), "Remove deleted the file"
    # A dropped file is added too.
    browser.eval("fetch('api/recordings/' + encodeURIComponent("
                 f"{json.dumps(name)})).then(r => r.text()).then(t => {{ "
                 "const d = new DataTransfer(); "
                 "d.items.add(new File([t], 'dropped.jsonl')); "
                 "window.dispatchEvent(new DragEvent('drop', "
                 "{dataTransfer: d, cancelable: true})); })")
    assert browser.wait(f"!!{added_row('dropped.jsonl')}"), \
        "a dropped file was not added"
    browser.click_point(f"{added_row('dropped.jsonl')}"
                        ".querySelector('.rec-remove')")
    assert not browser.errors, f"errors in the page: {browser.errors}"

    # That tab: a viewer, not connected to the program.
    browser.call("Page.navigate", url="about:blank")
    browser.call("Page.navigate", url=f"{url}#viewer={name}")
    assert browser.wait(f"!{banner}.hidden && "
                        f"{banner}.textContent.includes('Recording of serve')"), \
        "recording not opened"
    assert browser.wait(f"{status}.textContent === 'viewer'")
    # Its row is marked, and its Open reads it again.
    stored = (f"[...{rows}].find(r => r.dataset.name === "
              f"{json.dumps(name)})")
    assert browser.wait(f"{stored}?.classList.contains('shown') && "
                        f"{stored}.querySelector('.rec-open').textContent "
                        "=== 'Reload'"), "the shown recording is not marked"
    assert browser.eval(f"[...{rows}].filter(r => r.classList.contains("
                        "'shown')).length === 1")
    open_panel(browser, "recordings")
    browser.eval("document.getElementById('viewing').hidden = true")
    browser.click_point(f"{stored}.querySelector('.rec-open')")
    assert browser.wait(f"!{banner}.hidden && {stored}.classList.contains("
                        "'shown')"), "Reload did not show it again"
    # Playback: opens at its start; the slider goes anywhere; Play moves on.
    time_label = "document.getElementById('play-time').textContent"
    assert browser.wait(f"!document.getElementById('playback').hidden && "
                        "/^0:00\\.000 \\/ 0:0[0-9]\\.[0-9]{3}$/.test("
                        f"{time_label}) && "
                        "document.getElementById('seek').value === '0'"), \
        "the recording did not open at its start: " + browser.eval(
            f"{time_label} + ' ' + document.getElementById('seek').value")
    browser.eval("(s => { s.value = 1000; s.dispatchEvent(new Event('input'));"
                 " })(document.getElementById('seek'))")
    assert browser.wait(f"(t => t[0] === t[1])({time_label}.split(' / '))"), \
        "the slider did not go to the end"
    browser.eval("(s => { s.value = 0; s.dispatchEvent(new Event('input')); })"
                 "(document.getElementById('seek'))")
    assert browser.wait(f"{time_label}.startsWith('0:00.000 /')"), \
        "the slider did not go to the start"
    browser.click("#play")
    assert browser.wait(f"!{time_label}.startsWith('0:00.000 /')", timeout=4), \
        "playing did not move on"
    browser.click("#play")
    # At 16× it plays to the end and stops; Play again starts over.
    for speed in ("4×", "16×"):
        browser.click("#speed")
        assert browser.wait("document.getElementById('speed').textContent "
                            f"=== {json.dumps(speed)}")
    browser.click("#play")
    assert browser.wait("document.getElementById('play').title === 'Play (Space)' && "
                        f"(t => t[0] === t[1])({time_label}.split(' / '))",
                        timeout=6), "playing did not stop at the end"
    browser.click("#play")
    assert browser.wait("document.getElementById('play').title === 'Play (Space)'",
                        timeout=6), "playing again did not stop at the end"
    browser.click("#speed")
    assert browser.wait(f"!!{element_selector('q-r')}"), "no recorded graph"
    node = browser.eval(f"{element_selector('q-r')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'q-r'",
        tries=5), "could not select q-r in the recording"
    assert browser.wait("[...document.querySelectorAll('#details table.props "
                        "tr')].some(r => r.cells[1]?.textContent === "
                        "'max-size-buffers')"), \
        "no properties from the recording"
    assert browser.eval("!document.querySelector('#details .measure-toggle')"
                        "?.offsetParent"), "Measure shown in a recording"
    assert browser.eval("!document.querySelector('#details .pin-prop')"
                        "?.offsetParent"), "pinning shown in a recording"
    assert browser.eval("!document.getElementById('record').offsetParent"), \
        "Record shown in a viewer"
    browser.click("#viewing-close")
    assert browser.wait(f"{banner}.hidden && location.hash === '#viewer' && "
                        "!document.getElementById('recordings-panel').hidden"), \
        "Close did not go back to the empty viewer"
    assert browser.eval(f"![...{rows}].some(r => r.classList.contains("
                        "'shown'))"), "a row still marked after Close"

    # The same file, added from the disk, opens here; the mark moves to it.
    browser.set_file("#file-input", path)
    open_added(browser, name)
    assert browser.wait(f"!{banner}.hidden"), "file not opened"
    assert browser.wait(f"{added_row(name)}.classList.contains('shown') && "
                        f"[...{rows}].filter(r => r.classList.contains("
                        "'shown')).length === 1"), "the mark did not move"
    assert browser.eval(f"[...{rows}].some(r => !r.classList.contains("
                        "'added'))"), "no stored recording in the list"
    assert browser.wait(KINDS_ALIGNED), "the kind column does not line up"
    browser.click("#viewing-close")
    assert browser.wait(f"{banner}.hidden")
    not_one = os.path.join(RECORDINGS, "not-a-recording.jsonl")
    with open(not_one, "w") as f:
        f.write("hello\n")
    browser.set_file("#file-input", not_one)
    assert browser.wait("document.getElementById('recordings-error')"
                        ".textContent.includes('not a recording')"), \
        "a file that is not a recording was not refused"
    os.remove(not_one)
    check_bad_recordings(browser, os.path.join(RECORDINGS, name))
    check_moments(browser, os.path.join(RECORDINGS, name))
    check_stream_levels(browser, os.path.join(RECORDINGS, name))
    check_unknown_cpu(browser, os.path.join(RECORDINGS, name))
    check_app_details(browser, os.path.join(RECORDINGS, name))
    check_sink_timing(browser, os.path.join(RECORDINGS, name))
    check_av_sync(browser, os.path.join(RECORDINGS, name))
    check_transport(browser, os.path.join(RECORDINGS, name))
    check_bin_pads(browser, os.path.join(RECORDINGS, name))
    check_app_compare(browser, os.path.join(RECORDINGS, name))
    check_dot_viewer(browser)
    check_snapshot(browser, os.path.join(RECORDINGS, name))
    check_problem_recording(browser, os.path.join(RECORDINGS, name))
    check_pad_events(browser, os.path.join(RECORDINGS, name))
    check_recorded_media(browser, os.path.join(RECORDINGS, name))
    check_media_notes(browser, os.path.join(RECORDINGS, name))
    check_finding_age(browser, os.path.join(RECORDINGS, name))
    check_performance_recording(browser, os.path.join(RECORDINGS, name))
    check_switch_recordings(browser, os.path.join(RECORDINGS, name))
    check_charts_recording(browser, os.path.join(RECORDINGS, name))
    check_chart_gaps(browser, os.path.join(RECORDINGS, name))
    check_slider_marks(browser, os.path.join(RECORDINGS, name))
    check_many_channels(browser, os.path.join(RECORDINGS, name))
    check_meter_layouts(browser, os.path.join(RECORDINGS, name))
    check_recorded_view(browser, os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "site", "episodes",
        "srt-never-came-back.jsonl"))

    # Back to the live page for the rest.
    browser.call("Page.navigate", url="about:blank")
    browser.call("Page.navigate", url=url)
    assert browser.wait(f"{status}.textContent === 'connected'")
    assert browser.wait("!document.getElementById('recordings-panel')"
                        ".hidden"), "the open panel not kept in the live tab"
    assert browser.wait(f"{rows}.length === 2")


# Files that are not what pipeline-monitor writes, made from a good one:
# refused, opened without their bad lines, or closed again if damaged.
def check_bad_recordings(browser, good):
    with open(good) as f:
        lines = f.read().splitlines()
    header = json.loads(lines[0])
    started = header["started"]
    error = "document.getElementById('recordings-error')"
    banner = "document.getElementById('viewing')"

    # A new name each time (the same file again is no change), kept until
    # the end: the page reads it after it is chosen.
    made = []

    def open_file(text, opens=True):
        path = os.path.join(RECORDINGS, f"bad-{len(made)}.jsonl")
        made.append(path)
        with open(path, "w") as f:
            f.write(text)
        browser.eval(f"{error}.hidden = true")
        browser.set_file("#file-input", path)
        if opens:
            open_added(browser, os.path.basename(path))

    for change in ({"version": 2}, {"started": "yesterday"}):
        open_file(json.dumps({**header, **change}) + "\n" +
                  "\n".join(lines[1:]), opens=False)
        assert browser.wait(f"!{error}.hidden && "
                            f"{error}.textContent.includes('not a recording')"), \
            f"a header with {change} was not refused"
        assert browser.eval(f"{banner}.hidden")

    # Lines that are not messages, of unknown types or without a time, and
    # a last line cut off: left out.
    junk = ["null", "5", '"text"', '{"type":"constructor","time":1}',
            '{"type":"levels"}', '{"type":"graph","time":"soon"}',
            json.dumps({"type": "future", "time": started})]
    open_file("\n".join([lines[0], *junk, *lines[1:], lines[1][:20]]) + "\n")
    assert browser.wait(f"!{banner}.hidden && "
                        f"!!{element_selector('q-r')}"), \
        "a recording with bad lines was not opened"
    browser.click("#viewing-close")
    assert browser.wait(f"{banner}.hidden")

    # A graph that is not one: the page says so and stays usable.
    open_file("\n".join([json.dumps({**header, "view": {"collapsed": 5}}),
                         json.dumps({"type": "graph", "time": started + 1,
                                     "pipelines": 5})]) + "\n")
    assert browser.wait(f"!{error}.hidden && "
                        f"{error}.textContent.includes('damaged')"), \
        "a damaged recording was not reported"
    assert browser.eval(f"{banner}.hidden && location.hash === '#viewer'")
    open_added(browser, os.path.basename(good))
    assert browser.wait(f"!{banner}.hidden && "
                        f"!!{element_selector('q-r')}"), \
        "a good recording did not open after a damaged one"
    browser.click("#viewing-close")
    assert browser.wait(f"{banner}.hidden")
    assert not browser.errors, f"errors in the page: {browser.errors}"
    for path in made:
        os.remove(path)


def move_slider(browser, value):
    browser.eval(f"(s => {{ s.value = {value}; s.dispatchEvent("
                 "new Event('input')); })(document.getElementById('seek'))")


def open_messages(browser, header, messages, name):
    path = os.path.join(RECORDINGS, name)
    with open(path, "w") as f:
        f.write("\n".join(json.dumps(m) for m in [header, *messages]) + "\n")
    browser.set_file("#file-input", path)
    open_added(browser, name)
    return path


def type_in(browser, label, text):
    """Clicks the time or step label and types text, then Enter."""
    browser.eval(f"document.getElementById('{label}').click()")
    field = "time-input" if label == "play-time" else "step-input"
    browser.eval(f"(i => {{ i.value = {json.dumps(text)}; i.dispatchEvent("
                 "new KeyboardEvent('keydown', {key: 'Enter', bubbles: true}));"
                 f" }})(document.getElementById('{field}'))")


# Each moment of a recording shows what was recorded then, and the bar says
# where: the time, the step, ◂ ▸, typing either. Made from a good
# recording: steps at 0, 0.1 s (the graph), 0.2 s (its levels), 0.4 s (the
# graph again), 3 s (the pipeline gone).
def check_moments(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header, started = lines[0], lines[0]["started"]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    levels = next(m for m in lines if m.get("type") == "levels"
                  and m["queues"])
    empty = {"type": "graph", "protocol": 1, "pipelines": [], "links": []}
    end = {"type": "end", "protocol": 1, "reason": "stopped"}
    path = open_messages(browser, header, [
        {**empty, "time": started},
        {"type": "levels", "protocol": 1, "time": started, "queues": [],
         "pipelines": []},
        {**graph, "time": started + 100000},
        {**levels, "time": started + 200000},
        {**graph, "time": started + 400000},
        {**empty, "time": started + 3000000},
        {**end, "time": started + 3000000},
    ], "moments.jsonl")

    labels = "document.querySelectorAll('#graph .level-text').length"
    moment = "document.getElementById('empty-moment')"
    shown = "document.getElementById('play-time').textContent"
    step = "document.getElementById('play-step').textContent"
    hint = "document.getElementById('play-hint')"
    button = ("[...document.querySelectorAll('#empty-moment button')]"
              ".find(b => b.textContent === {})")

    def at(time, n):
        assert browser.wait(f"{shown} === '{time} / 0:03.000' && "
                            f"{step} === 'step {n} / 5'"), \
            f"not at {time}, step {n}: {browser.eval(shown)}, " \
            f"{browser.eval(step)}"

    # Opens at its start: nothing yet, and the way to the pipeline.
    at("0:00.000", 1)
    assert browser.eval(f"!{moment}.hidden && {moment}.textContent.includes("
                        "'No pipeline yet. The program builds it at "
                        "0:00.100.')"), "no empty moment at the start"
    assert browser.eval("document.getElementById('step-back').disabled")
    assert browser.eval("document.getElementById('play').classList"
                        ".contains('glow')"), "Play does not glow"
    browser.eval("document.dispatchEvent(new KeyboardEvent('keydown', "
                 "{key: 'Shift'}))")
    assert browser.wait("!document.getElementById('play').classList"
                        ".contains('glow')"), "Play still glows after a key"
    browser.eval(f"{button.format(json.dumps('Go to the first pipeline'))}"
                 ".click()")
    at("0:00.100", 2)
    # The graph of 0.1 s, without the levels of 0.2 s.
    assert browser.wait(f"!!{element_selector('q-r')} && {labels} === 0 && "
                        f"{moment}.hidden"), "levels shown before recorded"

    # ◂ ▸ and the arrow keys.
    browser.click("#step-next")
    at("0:00.200", 3)
    assert browser.wait(f"{labels} > 0"), "no levels once they were recorded"
    browser.eval("document.body.dispatchEvent(new KeyboardEvent('keydown', "
                 "{key: 'ArrowLeft', bubbles: true}))")
    at("0:00.100", 2)
    browser.eval("document.body.dispatchEvent(new KeyboardEvent('keydown', "
                 "{key: 'ArrowRight', bubbles: true}))")
    at("0:00.200", 3)

    # A typed time goes to the nearest step; halfway to the later one.
    for typed, time, n in (("0.25", "0:00.200", 3), ("0.3", "0:00.400", 4),
                           ("0:00.35", "0:00.400", 4), ("0.15", "0:00.200", 3),
                           ("2.9", "0:03.000", 5), ("0", "0:00.000", 1)):
        type_in(browser, "play-time", typed)
        at(time, n)
    for wrong in ("abc", "9:59"):
        type_in(browser, "play-time", wrong)
        assert browser.wait(f"!{hint}.hidden && {hint}.textContent === "
                            "'Type a time from 0:00.000 to 0:03.000, for "
                            "example 7.25 or 0:07.250.'"), \
            f"no hint for the time {wrong}"
        at("0:00.000", 1)
    assert browser.eval("!document.getElementById('time-input').hidden"), \
        "the field closed after a wrong time"
    browser.eval("document.getElementById('time-input').dispatchEvent("
                 "new KeyboardEvent('keydown', {key: 'Escape', "
                 "bubbles: true}))")
    assert browser.wait(f"{hint}.hidden && document.getElementById("
                        "'time-input').hidden"), "Esc did not cancel"
    browser.eval("document.getElementById('play-time').click()")
    assert browser.wait("!document.getElementById('time-input').hidden")
    browser.eval("document.getElementById('time-input').blur()")
    assert browser.wait("document.getElementById('time-input').hidden && "
                        "!document.getElementById('play-time').hidden"), \
        "clicking elsewhere did not close the field"

    # A typed step; the end, and back to the pipeline.
    type_in(browser, "play-step", "9")
    assert browser.wait(f"{hint}.textContent === 'Type a step from 1 to 5.'"), \
        "no hint for a wrong step"
    type_in(browser, "play-step", "5")
    at("0:03.000", 5)
    assert browser.wait(f"!{moment}.hidden && {moment}.textContent.includes("
                        "'No pipeline here: the program removed it at "
                        "0:03.000.')"), "no empty moment at the end"
    assert browser.eval("document.getElementById('step-next').disabled")
    browser.eval(f"{button.format(json.dumps('Back to the last pipeline'))}"
                 ".click()")
    assert browser.wait(f"!!{element_selector('q-r')} && {shown} === "
                        "'0:02.999 / 0:03.000'"), "Back did not show it"
    browser.click("#viewing-close")
    assert browser.wait("document.getElementById('viewing').hidden")
    assert browser.wait(f"{moment}.hidden"), "the empty moment kept after Close"
    os.remove(path)

    # From an hour on, the clock has hours.
    path = open_messages(browser, header, [
        {**graph, "time": started},
        {**graph, "time": started + 3700000000},
        {**end, "time": started + 3700000000}], "long.jsonl")
    assert browser.wait(f"{shown} === '0:00.000 / 1:01:40.000'"), \
        "no hours in the clock: " + browser.eval(shown)
    browser.click("#viewing-close")
    os.remove(path)

    # A gap: removed at 1 s, built again at 2 s.
    path = open_messages(browser, header, [
        {**graph, "time": started},
        {**empty, "time": started + 1000000},
        {**graph, "time": started + 2000000},
        {**end, "time": started + 3000000},
    ], "gap.jsonl")
    assert browser.wait(f"{shown}.endsWith('/ 0:02.000')"), "gap not opened"
    move_slider(browser, 500)
    assert browser.wait(f"{moment}.textContent.includes('No pipeline here: "
                        "the program removed it at 0:01.000 and builds the "
                        "next one at 0:02.000.')"), \
        "no message in a gap: " + browser.eval(
            f"{moment}.textContent + ' | ' + {shown}")
    browser.eval(f"{button.format(json.dumps('Go to the next pipeline'))}"
                 ".click()")
    assert browser.wait(f"!!{element_selector('q-r')} && {shown}"
                        ".startsWith('0:02.000')"), "Next did not show it"
    browser.click("#viewing-close")
    os.remove(path)

    # Never a pipeline.
    path = open_messages(browser, header, [
        {**empty, "time": started}, {**end, "time": started + 1000000}],
        "none.jsonl")
    assert browser.wait(f"{moment}.textContent === 'This recording has no "
                        "pipeline: the program did not build one while it "
                        f"was recorded.' && !{moment}.querySelector('button')"), \
        "no message for a recording without a pipeline: " + browser.eval(
            f"{moment}.textContent + ' | ' + {shown} + ' | ' + "
            "document.getElementById('viewing').hidden")
    browser.click("#viewing-close")
    os.remove(path)


# A multiqueue shows a bar and a number per stream, on the stream's row
# between its pad names, and no level for the whole element; a queue keeps
# its one label with the limit.
# Other threads whose CPU is not known yet (the first sample): "–", not
# "0 %"; the + lists them one by one, and the choice is kept.
def check_unknown_cpu(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": []}]}
    perf = {"type": "performance", "protocol": 1, "time": started + 1000,
            "cores": 4, "process": {"cpu": None, "memory": 20000000,
                                    "threads": 2},
            "threads": [{"os": 10, "name": "", "cpu": None, "main": True},
                        {"os": 11, "name": "one", "cpu": None},
                        {"os": 12, "name": "two", "cpu": None}]}
    open_messages(browser, header, [graph, perf, {
        "type": "end", "protocol": 1, "time": started + 2000,
        "reason": "stopped"}], "unknown-cpu.jsonl")
    assert browser.wait("!document.getElementById('viewing').hidden"), \
        "the recording did not open"
    browser.eval("(s => { s.value = s.max; s.dispatchEvent(new Event("
                 "'input')); })(document.getElementById('seek'))")
    open_panel(browser, "performance")
    row = "document.querySelector('#performance-body .perf-others')"
    assert browser.wait(f"!!{row}"), "no other threads row"
    cells = f"[...{row}.cells].map(c => c.textContent)"
    assert browser.eval(f"{cells}[0].includes('other threads (2)') && "
                        f"{cells}[2] === '–'"), \
        "unknown CPU shown as: " + str(browser.eval(cells))
    # The main thread on its own row, not among the other threads.
    main = ("[...document.querySelectorAll('#performance-body tr')].find("
            "r => r.cells[1]?.textContent === 'main thread')")
    assert browser.eval(f"!!{main} && {main}.cells[0].textContent.trim() "
                        "=== 'main'"), "no main thread row: " + str(
        browser.eval("document.getElementById('performance-body')"
                     ".innerText"))
    browser.eval(f"{row}.querySelector('.perf-toggle').click()")
    others = "document.querySelectorAll('#performance-body .perf-other')"
    assert browser.wait(f"{others}.length === 2"), "not listed one by one"
    close_panel(browser, "performance")
    open_panel(browser, "performance")
    assert browser.wait(f"{others}.length === 2"), "the choice was not kept"
    browser.eval(f"{row}.querySelector('.perf-toggle').click()")
    close_panel(browser, "performance")


# A/V sync from the test signal (sync-test=on), from a recording: the
# pinned video sinks' cards say how far the audio is (and from which audio
# sink), "no test signal" where there is none; the sink's details too; the
# offset can be charted.
def check_av_sync(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def sink(element_id, name, caps):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": "fakesink", "type": "GstFakeSink", "bin": False,
                "state": "PLAYING", "children": [], "pads": [{
                    "id": element_id + 10, "name": "sink",
                    "path": f"p/{name}:sink", "direction": "sink",
                    "presence": "always", "caps": caps}]}
    video = "video/x-raw, format=(string)I420, width=(int)160, height=(int)120"
    audio = "audio/x-raw, format=(string)S16LE, rate=(int)48000, channels=(int)2"
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [sink(2, "screen", video),
                                          sink(3, "speakers", audio),
                                          sink(4, "other", video)]}]}
    timing = {"sync": True, "ts_offset": 0, "render_delay": 0,
              "max_lateness": -1, "margin": None, "rendered": 1,
              "dropped": 0}
    messages = [graph]
    for i in range(6):
        at = started + (i + 1) * 1000000
        late = 100000000 + i * 1000000
        messages += [
            {"type": "pads", "protocol": 1, "time": at, "pads": [
                {"pad": 12, "pad_path": "p/screen:sink"},
                {"pad": 14, "pad_path": "p/other:sink"}]},
            {"type": "levels", "protocol": 1, "time": at, "queues": [],
             "pipelines": [], "sinks": [
                 {"element": e, "path": f"p/{n}", **timing}
                 for e, n in ((2, "screen"), (3, "speakers"),
                              (4, "other"))],
             "sync": [
                 {"video": "p/screen", "audio": "p/speakers",
                  "status": "measured", "basis": "played", "offset": late,
                  "stamped": 12000000, "video_late": 48000000,
                  "mean": late - 5000000, "spread": 2000000, "pairs": 10},
                 {"video": "p/other", "audio": "p/speakers",
                  "status": "no-signal", "basis": "played"}]}]
    messages.append({"type": "end", "protocol": 1,
                     "time": started + 7000000, "reason": "stopped"})
    path = open_messages(browser, {**header, "view": {"pins": [
        {"path": "p/screen:sink"}, {"path": "p/other:sink"}]}}, messages,
        "av-sync.jsonl")
    assert browser.wait("!document.getElementById('viewing').hidden && "
                        "!!document.querySelector('[data-port=\"p12\"]')")
    move_slider(browser, 1000)

    def av_cell(name):
        return ("(c => { const d = [...c.querySelectorAll('dt')].find(t => "
                "t.textContent === 'A/V sync' && !t.hidden); return d && "
                "d.nextElementSibling; })([...document.querySelectorAll("
                "'.pin-card')].find(c => c.querySelector('.pin-title')"
                f".textContent === '{name}:sink'))")
    shown = ".replace(/\u00a0/g, ' ')"
    assert browser.wait(f"{av_cell('screen')}?.textContent{shown} === "
                        "'audio 100.0 ms late'"), \
        browser.eval(f"{av_cell('screen')}?.textContent")
    tip = browser.eval(f"{av_cell('screen')}.dataset.tip{shown}")
    assert tip == ("Video at screen, audio at speakers\n"
                   "Average of the last 10: audio 100.0 ms late (spread "
                   "2.0 ms)\nLast: audio 105.0 ms late\nLast, in the "
                   "timestamps: audio 12.0 ms late\n"
                   "Last video drawn 48.0 ms late"), tip
    assert browser.eval(f"{av_cell('screen')}.dataset.chart") == \
        "sync|p/screen+p/speakers|0|mean"
    assert browser.wait(f"{av_cell('other')}?.textContent === "
                        "'no test signal'")
    # The video sink's details: the same.
    node = browser.eval(f"{element_selector('screen')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'screen'")
    details = ("document.getElementById('details').innerText"
               ".replace(/\u00a0/g, ' ')")
    assert browser.wait(f"{details}.includes('A/V sync')"), \
        browser.eval(details)
    assert "audio 100.0 ms late" in browser.eval(details)
    assert "· speakers" not in browser.eval(details)
    browser.click("#details .close")
    # The audio sink, in two pairs: each row names the other sink.
    # (Its box is under a pinned card's picture: the cards hidden meanwhile.)
    node = browser.eval(f"{element_selector('speakers')}?.dataset.id")
    cards = "document.querySelectorAll('.pin-card').forEach(c => c.style"
    browser.eval(f"{cards}.visibility = 'hidden')")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'speakers'"), \
        f"speakers ({node}) not opened: {browser.clicks[-3:]}"
    browser.eval(f"{cards}.visibility = '')")
    assert browser.wait(f"{details}.includes('audio 100.0 ms late · screen') "
                        f"&& {details}.includes('no test signal · other')"), \
        browser.eval(details)
    browser.click("#details .close")
    # Charted: one value a second, in ms (in a chart of its own, closed
    # after).
    open_panel(browser, "charts")
    tabs = browser.eval("document.querySelectorAll('.chart-tab').length")
    browser.eval(f"{av_cell('screen')}.id = 'av-value'")
    browser.click("#chart-add")
    assert browser.wait("document.activeElement?.classList.contains("
                        "'chart-tab-input')")
    browser.eval("document.activeElement.blur()")
    browser.eval("window.drawn = []; (f => CanvasRenderingContext2D.prototype"
                 ".fillText = function (t, ...a) { window.drawn.push(String(t)); "
                 "return f.call(this, t, ...a); })(CanvasRenderingContext2D"
                 ".prototype.fillText)")
    chart_value(browser, "#av-value")
    # Its axis: numbers in ms, nothing else.
    axis = ("window.drawn.filter(t => /^-?[0-9.]+ ms$/.test(t)).length > 2 "
            "&& !window.drawn.some(t => t.includes('late +') && "
            "!t.includes('A/V offset'))")
    assert browser.wait(axis), browser.eval("[...new Set(window.drawn)]")
    csv = chart_download(browser, "#chart-csv")["text"].strip().split("\n")
    assert "screen + speakers: A/V offset" in csv[0], csv[0]
    offsets = [float(r.split(",")[2]) for r in csv[1:] if r.split(",")[2]]
    assert offsets == [95.0, 96.0, 97.0, 98.0, 99.0, 100.0], offsets
    browser.click(".chart-tab[aria-pressed=\"true\"] .chart-tab-close")
    assert browser.wait("document.querySelectorAll('.chart-tab').length "
                        f"=== {tabs}")
    close_panel(browser, "charts")
    browser.click("#viewing-close")
    os.remove(path)


# appsrc and appsink: their settings with what each does, and their own
# queue (an appsrc far past max-bytes that only signals; an appsink from a
# GStreamer that cannot say its level).
# A sink's details: when its buffers arrive against their time, its
# counts and the settings that shift its timing; a sink that does not sync
# is said to be not timed.
def check_sink_timing(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def sink(element_id, name):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": "fakesink", "type": "GstFakeSink", "bin": False,
                "state": "PLAYING", "children": [], "pads": [{
                    "id": element_id + 10, "name": "sink",
                    "path": f"p/{name}:sink", "direction": "sink",
                    "presence": "always", "ghost": False, "mode": "push"}]}
    conv = {**sink(5, "conv"), "factory": "videoconvert",
            "type": "GstVideoConvert", "pads": [{
                "id": 16, "name": "src", "path": "p/conv:src",
                "direction": "src", "presence": "always", "ghost": False,
                "mode": "push"}]}
    graph = {"type": "graph", "protocol": 1, "time": started,
             "links": [{"src": 16, "sink": 12}],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 # conv feeds shown: three rows, none under the
                 # playback bar.
                 "pads": [], "children": [conv, sink(2, "shown"),
                                          sink(3, "free"),
                                          sink(4, "pulled")]}]}
    levels = {"type": "levels", "protocol": 1, "time": started + 1000000,
              "queues": [], "pipelines": [],
              "qos": [{"element": 5, "path": "p/conv", "processed": 300,
                       "dropped": 37}],
              "sinks": [
                  {"element": 2, "path": "p/shown", "sync": True,
                   "ts_offset": 300000000, "render_delay": 0,
                   "max_lateness": 20000000,
                   "margin": {"avg": 35000000, "min": -4000000,
                              "buffers": 30, "late": 1},
                   "rendered": 1500, "dropped": 2},
                  {"element": 3, "path": "p/free", "sync": False,
                   "ts_offset": 0, "render_delay": 0, "max_lateness": -1,
                   "margin": None, "rendered": 90, "dropped": 0},
                  {"element": 4, "path": "p/pulled", "pulls": True,
                   "sync": True, "ts_offset": 0, "render_delay": 0,
                   "max_lateness": -1, "margin": None, "rendered": 5,
                   "dropped": 0}]}
    path = open_messages(browser, header, [graph, levels, {
        "type": "end", "protocol": 1, "time": started + 2000000,
        "reason": "stopped"}], "sink-timing.jsonl")
    assert browser.wait(f"!!{element_selector('shown')}")
    browser.eval("(s => { s.value = s.max; s.dispatchEvent(new Event("
                 "'input')); })(document.getElementById('seek'))")
    # Units are kept with their numbers by no-break spaces.
    details = ("document.getElementById('details').innerText"
               ".replace(/\u00a0/g, ' ')")
    # Each label's tooltip: what the value means, not in the value.
    tips = ("Object.fromEntries([...document.querySelectorAll("
            "'#details .sink-timing dt, #details .element-qos dt')].map(d => "
            "[d.textContent, d.dataset.tip ?? '']))")
    # Text selected in the panel: kept on updates, but a click on another
    # element or on x still changes the panel.
    select_text = ("(h => { if (!h) return; const r = document.createRange();"
                   " r.selectNodeContents(h); const s = document.getSelection();"
                   " s.removeAllRanges(); s.addRange(r); })"
                   "(document.querySelector('#details h2'))")
    for name, texts, tipped in (
            ("shown", ("Timing", "avg 35.0 ms early · max 4.0 ms late",
                       "1 of 30", "rendered\n1500", "dropped\n2",
                       "300.0 ms", "20.0 ms"),
             {"arrives": "against their time on the pipeline clock",
              "late": "In the last second", "dropped": "past max-lateness",
              "ts-offset": "Shown that much later",
              "max-lateness": "Later than this, it drops them"}),
            ("free", ("Timing", "not timed"), {"arrives": "sync is off"}),
            ("pulled", ("Timing", "not timed"),
             {"arrives": "It pulls its data"}),
            ("conv", ("QoS", "37 of 337"),
             {"dropped": "dropped before the sink"})):
        node = browser.eval(f"{element_selector(name)}?.dataset.id")
        browser.eval(select_text)
        assert browser.click_until(
            f'#graph .node[data-id="{node}"] > rect.box',
            f"document.querySelector('#details h2')?.textContent === "
            f"{json.dumps(name)}"), \
            f"{name} not shown with text selected in the panel"
        for text in texts:
            assert browser.wait(f"{details}.includes({json.dumps(text)})"), \
                f"no {text!r} in: {browser.eval(details)}"
        got = browser.eval(tips)
        for label, text in tipped.items():
            assert text in got.get(label, ""), f"{name} {label}: {got}"
    assert "max-lateness" not in browser.eval(details), \
        "no max-lateness row without a limit"
    browser.eval(select_text)
    browser.click("#details .close")
    assert browser.wait("document.getElementById('details').hidden"), \
        "x does not close the panel with text selected"
    browser.click("#viewing-close")
    os.remove(path)


# An SRT element's and a jitter buffer's own counts: a section each, short
# values, what each means in its label's tooltip.
# A bin's pads are drawn above the links: a link arriving at a bin's pad
# does not cover it, so it can be clicked and pinned.
def check_bin_pads(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def pad(pad_id, owner, name, direction, ghost=False):
        return {"id": pad_id, "name": name, "path": f"p/{owner}:{name}",
                "direction": direction, "presence": "always",
                "ghost": ghost, "mode": "push"}
    inner = {"id": 4, "name": "inner", "path": "p/outer/inner",
             "factory": "fakesink", "type": "GstFakeSink", "bin": False,
             "state": "PLAYING", "children": [],
             "pads": [{**pad(41, "outer/inner", "sink", "sink")}]}
    graph = {"type": "graph", "protocol": 1, "time": started, "threads": [],
             "links": [{"src": 21, "sink": 31}, {"src": 31, "sink": 41}],
             "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [
                     {"id": 2, "name": "src", "path": "p/src",
                      "factory": "videotestsrc", "type": "GstVideoTestSrc",
                      "bin": False, "state": "PLAYING", "children": [],
                      "pads": [pad(21, "src", "src", "src")]},
                     {"id": 3, "name": "outer", "path": "p/outer",
                      "factory": "bin", "type": "GstBin", "bin": True,
                      "state": "PLAYING", "children": [inner],
                      "pads": [pad(31, "outer", "sink", "sink", True)]}]}]}
    path = open_messages(browser, header, [graph, {
        "type": "end", "protocol": 1, "time": started + 1000000,
        "reason": "stopped"}], "bin-pads.jsonl")
    port = "#graph [data-port=\"p31\"]"
    assert browser.wait(f"!!document.querySelector('{port}')"), \
        "the bin's pad is not drawn"
    hit = browser.eval(
        f"(p => {{ const r = p.getBoundingClientRect(); const e = "
        "document.elementFromPoint(r.x + r.width / 2, r.y + r.height / 2); "
        "return e?.closest('[data-port]')?.dataset.port ?? "
        "e?.getAttribute('class'); })"
        f"(document.querySelector('{port}'))")
    assert hit == "p31", f"the bin's pad is covered by: {hit}"
    browser.click("#viewing-close")
    os.remove(path)


def check_transport(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def element(element_id, name, factory, kind):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": factory, "type": kind, "bin": False,
                "state": "PLAYING", "children": [], "pads": []}
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [
                     element(2, "in", "srtsrc", "GstSRTSrc"),
                     element(3, "jb", "rtpjitterbuffer",
                             "GstRtpJitterBuffer"),
                     element(4, "rtc", "webrtcbin", "GstWebRTCBin")]}]}

    def link(packets):
        return {"packets": packets, "lost": 4, "retransmitted": 4,
                "dropped": 0, "rtt_ms": 12.5, "rate_mbps": 2.4,
                "latency_ms": 125}
    levels = {"type": "levels", "protocol": 1, "time": started + 1000000,
              "queues": [], "pipelines": [], "sinks": [], "qos": [],
              "transport": [
                  {"element": 2, "path": "p/in", "kind": "srt-receive",
                   "links": [link(9000), link(800)]},
                  {"element": 3, "path": "p/jb", "kind": "rtp",
                   "pushed": 5000, "lost": 52, "late": 3, "duplicates": 0,
                   "jitter": 1500000, "rtx_requests": 40,
                   "rtx_success": 37, "rtx_rtt": 20000000},
                  {"element": 4, "path": "p/rtc", "kind": "webrtc",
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
                        "jitter_ms": 12.25, "rtt_ms": None, "nack": 0,
                        "pli": 0, "fir": 0, "discarded": 2,
                        "duplicated": 1}]}]}
    # Recorded with jb selected: its section is there once the levels are,
    # though the panel was built before them.
    path = open_messages(browser, {**header, "view": {"selected": "p/jb"}},
                         [graph, levels, {
                             "type": "end", "protocol": 1,
                             "time": started + 2000000,
                             "reason": "stopped"}], "transport.jsonl")
    assert browser.wait(f"!!{element_selector('in')}")
    browser.eval("(s => { s.value = s.max; s.dispatchEvent(new Event("
                 "'input')); })(document.getElementById('seek'))")
    details = ("document.getElementById('details').innerText"
               ".replace(/\u00a0/g, ' ')")
    assert browser.wait("!!document.querySelector('#details "
                        ".element-transport')"), \
        "no RTP section for the element selected in the recording: " + \
        str(browser.eval(details))
    tips = ("Object.fromEntries([...document.querySelectorAll("
            "'#details .element-transport dt')].map(d => "
            "[d.textContent, d.dataset.tip ?? '']))")
    for name, texts, tipped in (
            ("in", ("SRT", "caller 1 packets\n9000", "caller 2 packets\n800",
                    "caller 1 RTT\n12.5 ms", "caller 1 latency\n125 ms",
                    "caller 1 rate\n2.4 Mbit/s"),
             {"caller 1 lost": "asked for again",
              "caller 1 dropped": "Not through within the latency"}),
            ("jb", ("RTP", "lost\n52", "late\n3", "jitter\n1.5 ms",
                    "37 of 40 · RTT 20.0 ms"),
             {"lost": "Never arrived", "late": "Arrived after their time"}),
            ("rtc", ("WebRTC",
                     "state\nconnected · ICE connected · DTLS connected",
                     "route\nsrflx ↔ relay, UDP", "round trip\n42 ms",
                     "video sent\nVP8 · 1200 packets · 2400 kbit/s · "
                     "lost 3.1 % · jitter 2.5 ms · NACK 12 · keyframe "
                     "requests 4",
                     "audio received\naudio · 800 packets · lost 4 · "
                     "jitter 12 ms · discarded 2 · duplicated 1"),
             {"route": "relay: through a TURN server",
              "video sent": "as the far end reports them",
              "audio received": "as they arrive"})):
        node = browser.eval(f"{element_selector(name)}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{node}"] > rect.box',
            f"document.querySelector('#details h2')?.textContent === "
            f"{json.dumps(name)}")
        for text in texts:
            assert browser.wait(f"{details}.includes({json.dumps(text)})"), \
                f"no {text!r} in: {browser.eval(details)}"
        got = browser.eval(tips)
        for label, text in tipped.items():
            assert text in got.get(label, ""), f"{name} {label}: {got}"
    browser.click("#viewing-close")
    os.remove(path)


def check_app_details(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def element(element_id, name, factory, kind, pads):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": factory, "type": kind, "bin": False,
                "state": "PLAYING", "pads": pads, "children": []}

    def pad(pad_id, owner, name, direction):
        return {"id": pad_id, "name": name, "path": f"p/{owner}:{name}",
                "direction": direction, "presence": "always",
                "ghost": False, "mode": "push"}

    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [
                     element(2, "src", "appsrc", "GstAppSrc",
                             [pad(3, "src", "src", "src")]),
                     element(4, "sink", "appsink", "GstAppSink",
                             [pad(5, "sink", "sink", "sink")]),
                     # The same buffers go into it too (a tee).
                     element(6, "tap", "appsink", "GstAppSink",
                             [pad(7, "tap", "sink", "sink")])]}]}
    def segment(start):
        return {"format": "time", "start": start, "base": 0, "rate": 1}
    levels = {"type": "levels", "protocol": 1, "time": started + 1000000,
              "pipelines": [{"element": 1, "path": "p", "state": "PLAYING",
                             "clock": "GstSystemClock",
                             "clock_type": "GstSystemClock",
                             "clock_provider": None, "clock_time": 0,
                             "base_time": 7000000000, "running_time": 0,
                             "position": 0, "duration": None,
                             "latency": {"live": True, "min": 0,
                                         "max": None}}],
              "queues": [
                  {"element": 2, "path": "p/src", "kind": "appsrc",
                   "at_limit": "signals", "leaky": "none",
                   "limits": {"buffers": 0, "bytes": 200000, "time": 0},
                   "counts": {"in": 105, "out": 1, "dropped": 0},
                   "levels": [{"buffers": 104, "bytes": 11980800,
                               "time": 3466666667}],
                   "segment": segment(0),
                   # Found from the data a second before.
                   "fed_by": [{"element": 4, "path": "p/sink", "samples": 7,
                               "last": started, "shared": True,
                               "in_pts": 5000000000, "out_pts": 5000000000,
                               "delay": 2000000,
                               "in_segment": segment(5000000000),
                               "out_segment": segment(0)},
                              # Matched 0.1 s earlier, on an older buffer:
                              # still one table with the newest.
                              {"element": 6, "path": "p/tap", "samples": 7,
                               "last": started - 100000, "shared": True,
                               "in_pts": 4900000000, "out_pts": 4900000000,
                               "delay": 3000000,
                               "in_segment": segment(5000000000),
                               "out_segment": segment(0)}]},
                  {"element": 4, "path": "p/sink", "kind": "appsink",
                   "at_limit": "blocks",
                   "limits": {"buffers": 3, "bytes": None, "time": None},
                   "counts": {"in": None, "out": None, "dropped": None},
                   "levels": [], "segment": segment(5000000000),
                   "last_pts": 9000000000}]}

    def prop(name, value, changed=False, default=True):
        p = {"name": name, "type": "", "writable": True, "value": value,
             "changed": changed}
        if default:
            p["default"] = value
        return p
    properties = {"type": "properties", "protocol": 1, "time": started + 1000000,
                  "elements": [{"element": 2, "path": "p/src",
                                "properties": [
                                    prop("format", {"nick": "time",
                                                    "value": 3}, True),
                                    prop("handle-segment-change", False),
                                    prop("min-latency", -1),
                                    # Hidden, as recordings keep it.
                                    prop("uri", "rtsp://(hidden)@cam/1",
                                         True, default=False),
                                    prop("caps", {"caps": "video/x-raw"},
                                         default=False)]}]}
    open_messages(browser, header, [graph, levels, properties, {
        "type": "end", "protocol": 1, "time": started + 2000000,
        "reason": "stopped"}], "app-details.jsonl")
    # This recording shown (the one before may still be open), then its
    # end: the levels are a second in.
    assert browser.wait(f"!!{element_selector('src')}")
    browser.eval("(s => { s.value = s.max; s.dispatchEvent(new Event("
                 "'input')); })(document.getElementById('seek'))")
    # On the graph: the level against the limit it is nearest, in red.
    label = (f"{element_selector('src')}.closest('svg').querySelector("
             "'.level-text.full')?.textContent")
    assert browser.wait(f"/^5990 % bytes/.test({label})"), \
        browser.eval("JSON.stringify({texts: [...document.querySelectorAll("
                     "'#graph .level-text')].map(t => t.textContent), "
                     "banner: document.getElementById('viewing-text')"
                     ".textContent, seek: (s => [s.value, s.max])("
                     "document.getElementById('seek')), time: document"
                     ".getElementById('play-time').textContent, levelled: "
                     "[...document.querySelectorAll('#graph .node')].map(n "
                     "=> [n.querySelector(':scope > .name')?.textContent, "
                     "n.dataset.level ?? null, n.getBBox().width | 0])})")
    details = "document.getElementById('details').innerText"
    node = browser.eval(f"{element_selector('src')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'src'")
    for text in ("segment sent\ntime, from 0:00:00.000, base 0:00:00.000",
                 "appsrc queue",
                 "only signals enough-data, and keeps queueing",
                 "105 / 1 / 0"):
        assert browser.wait(f"{details}.includes({json.dumps(text)})"), \
            f"no {text!r} in: {browser.eval(details)}"
    # No section of its own: what a setting's value does is in the
    # tooltip of its row in Properties, not shown on the page.
    assert not browser.eval("document.querySelector('.app-settings')")
    for name, text in (("format", "segments in time"),
                       ("handle-segment-change",
                        "ignores the segment of samples pushed"),
                       ("min-latency", "not set: it reports a latency of 0")):
        title = ("[...document.querySelectorAll('#details .props tr')].find("
                 f"r => r.children[1]?.textContent === {json.dumps(name)})"
                 "?.children[1].dataset.tip ?? ''")
        assert browser.wait(f"({title}).includes({json.dumps(text)})"), \
            f"{name}: {browser.eval(title)!r}"
        assert not browser.eval(f"{details}.includes({json.dumps(text)})"), \
            f"{text!r} shown on the page"
    # A hidden value says how to see it.
    hidden = ("[...document.querySelectorAll('#details .props tr')].find("
              "r => r.children[1]?.textContent === 'uri')"
              "?.children[2].dataset.tip ?? ''")
    assert browser.wait(f"({hidden}).includes('secrets=show')"), \
        f"hidden value: {browser.eval(hidden)!r}"
    assert_no_value_titles(browser)
    # caps have no known default: not called one.
    assert browser.eval(f"!/caps\\s+video\\/x-raw \\(default\\)/"
                        f".test({details})"), browser.eval(details)
    # The appsink it is fed by, found from the data: the segment lost on the
    # way marked, no manual choice offered.
    link = "document.querySelector('.app-link')"
    assert browser.wait(f"{link}.querySelectorAll('.app-pair').length === 1"),\
        "shared links not in one table: " + browser.eval(f"{link}.innerText")
    for text in ("p/sink, p/tap · detected from the data, seen 1.0 s ago · "
                 "shared",
                 "in between\t\t2.0 ms"):
        assert browser.wait(f"{link}.innerText.includes({json.dumps(text)})"),\
            browser.eval(f"{link}?.innerText")
    # Explanations: underlined, their text shown on hover or a tap.
    shared = f"{link}.querySelector('[data-tip^=\"The same buffers\"]')"
    assert browser.eval(f"{shared}?.textContent") == "shared"
    assert not browser.eval(f"{link}.querySelector('.info-toggle')")
    browser.eval(f"{shared}.scrollIntoView({{block: 'center'}})")
    pop = "document.querySelector('.tip-pop')"
    assert browser.click_until(
        f"#details [data-tip^='The same buffers']",
        f"!{pop}.hidden && {pop}.textContent.startsWith('The same buffers')"),\
        "a tap on 'shared' did not show its explanation"
    browser.call("Input.dispatchKeyEvent", type="keyDown", key="Escape")
    assert browser.wait(f"{pop}.hidden"), "Escape did not hide it"
    differs = (f"[...{link}.querySelectorAll('tr.differs')].map(r => "
               "r.firstChild.textContent).join()")
    assert browser.eval(differs) == "segment start", browser.eval(differs)
    # Each end's pipeline, clock and base time: one pipeline here, so the
    # same (the PTS carried over, but nothing to mark).
    rows = (f"[...{link}.querySelectorAll('tr')].map(r => (r.firstChild"
            ".firstChild?.textContent ?? '') + '=' + [...r.children].slice(1)"
            ".map(c => c.textContent).join('/')).join(';')")
    for row in ("pipeline=p/p", "clock=GstSystemClock/GstSystemClock",
                "base time=0:00:07.000/0:00:07.000",
                # PTS 5 s in a segment from 5 s, out in one from 0.
                "running time=0:00:00.000/0:00:05.000",
                "plays at=0:00:00.000/0:00:05.000 (+5.000 s)"):
        assert row in browser.eval(rows), browser.eval(rows)
    plays = (f"[...{link}.querySelectorAll('tr')].find(r => r.firstChild"
             ".textContent === 'plays at')?.firstChild.dataset.tip ?? ''")
    assert "base time + the buffer's running time" in browser.eval(plays), \
        browser.eval(plays)
    heads = (f"[...{link}.querySelectorAll('th')].map(h => h.dataset.tip)"
             ".join('|')")
    assert "As the buffer went into p/sink" in browser.eval(heads), \
        browser.eval(heads)
    assert browser.eval(f"{link}.querySelector('.app-compare').hidden")
    # Its name goes to it.
    browser.eval("document.querySelector('.app-link-place')"
                 ".scrollIntoView({block: 'center'})")
    assert browser.click_until(
        ".app-link-place",
        "document.querySelector('#details h2')?.textContent === 'sink'")
    assert browser.wait(f"{link}.innerText.includes('p/src · detected from "
                        "the data')"), browser.eval(f"{link}?.innerText")
    close_details(browser)
    node = browser.eval(f"{element_selector('sink')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'sink'")
    # Its last buffer's PTS is not repeated here (its pad, pinned, shows it).
    assert browser.eval(f"!{details}.includes('last PTS')")
    for text in ("segment received\ntime, from 0:00:05.000",
                 "level\nnot available before GStreamer 1.28",
                 "waits for the program to pull, holding up the pipeline",
                 "in / out / dropped\nnot available before GStreamer 1.28"):
        assert browser.wait(f"{details}.includes({json.dumps(text)})"), \
            f"no {text!r} in: {browser.eval(details)}"
    close_details(browser)
    browser.click("#viewing-close")


# No appsink found from the data (the program copies it): "Compare with"
# right under the heading; an appsink chosen, both ends' newest buffer side
# by side, nothing marked as they are not shown to be the same.
def check_app_compare(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def element(element_id, name, factory, kind, pads):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": factory, "type": kind, "bin": False,
                "state": "PLAYING", "pads": pads, "children": []}

    def pad(pad_id, owner, name, direction):
        return {"id": pad_id, "name": name, "path": f"p/{owner}:{name}",
                "direction": direction, "presence": "always",
                "ghost": False, "mode": "push"}

    def segment(start):
        return {"format": "time", "start": start, "base": 0, "rate": 1}

    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [
                     element(2, "src", "appsrc", "GstAppSrc",
                             [pad(3, "src", "src", "src")]),
                     element(4, "sink", "appsink", "GstAppSink",
                             [pad(5, "sink", "sink", "sink")])]}]}
    levels = {"type": "levels", "protocol": 1, "time": started + 1000000,
              "pipelines": [{"element": 1, "path": "p", "state": "PLAYING",
                             "clock": "GstSystemClock",
                             "base_time": 7000000000}],
              "queues": [
                  {"element": 2, "path": "p/src", "kind": "appsrc",
                   "at_limit": "signals", "leaky": "none",
                   "limits": {"buffers": 0, "bytes": 200000, "time": 0},
                   "counts": {"in": 5, "out": 5, "dropped": 0},
                   "levels": [{"buffers": 0, "bytes": 0, "time": 0}],
                   "segment": segment(0), "last_out_pts": 3020000000},
                  {"element": 4, "path": "p/sink", "kind": "appsink",
                   "at_limit": "drops",
                   "limits": {"buffers": 4, "bytes": 0, "time": 0},
                   "counts": {"in": 5, "out": 5, "dropped": 0},
                   "levels": [{"buffers": 0, "bytes": 0, "time": 0}],
                   "segment": segment(0), "last_pts": 3000000000}]}
    open_messages(browser, header, [graph, levels, {
        "type": "end", "protocol": 1, "time": started + 2000000,
        "reason": "stopped"}], "app-compare.jsonl")
    assert browser.wait(f"!!{element_selector('src')}")
    browser.eval("(s => { s.value = s.max; s.dispatchEvent(new Event("
                 "'input')); })(document.getElementById('seek'))")
    node = browser.eval(f"{element_selector('src')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'src'")
    link = "document.querySelector('.app-link')"
    assert browser.wait(f"{link}?.innerText.includes('none found')"), \
        browser.eval(f"{link}?.innerText")
    # The list first, right under the heading.
    assert browser.eval(f"{link}.firstElementChild.classList.contains("
                        "'app-compare') && !"
                        f"{link}.firstElementChild.hidden")
    browser.eval(f"(s => {{ s.value = '4'; s.dispatchEvent(new Event("
                 f"'change', {{bubbles: true}})); }})({link}"
                 ".querySelector('.app-compare select'))")
    rows = (f"[...{link}.querySelectorAll('tr')].map(r => (r.firstChild"
            ".firstChild?.textContent ?? '') + '=' + [...r.children].slice(1)"
            ".map(c => c.textContent).join('/')).join(';')")
    assert browser.wait(f"{rows}.includes('PTS=')"), \
        browser.eval(f"{link}.innerText")
    for row in ("PTS=0:00:03.000/0:00:03.020",
                "running time=0:00:03.000/0:00:03.020",
                "plays at=0:00:03.000/0:00:03.020 (+0.020 s)"):
        assert row in browser.eval(rows), browser.eval(rows)
    assert browser.eval(f"{link}.querySelectorAll('tr.differs').length") \
        == 0, "a chosen comparison marks differences"
    assert browser.eval(f"{link}.innerText.includes('p/sink · chosen by "
                        "you')")
    close_details(browser)
    browser.click("#viewing-close")


def check_stream_levels(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def pad(pad_id, name, direction, presence):
        caps = ("video/x-h264, stream-format=(string)avc, alignment=(string)au,"
                " width=(int)1280, height=(int)720")
        return {"id": pad_id, "name": name, "path": f"p/multiqueue0:{name}",
                "direction": direction, "presence": presence, "ghost": False,
                "mode": "push", "caps": caps}

    def element(element_id, name, factory, kind, pads):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": factory, "type": kind, "bin": False,
                "state": "PLAYING", "pads": pads, "children": []}

    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [
                     element(2, "multiqueue0", "multiqueue", "GstMultiQueue", [
                         pad(3, "sink_0", "sink", "request"),
                         pad(4, "src_0", "src", "sometimes"),
                         pad(5, "sink_1", "sink", "request"),
                         pad(6, "src_1", "src", "sometimes")]),
                     element(7, "q", "queue", "GstQueue", [
                         pad(8, "sink", "sink", "always"),
                         pad(9, "src", "src", "always")])]}]}
    levels = {"type": "levels", "protocol": 1, "time": started,
              "pipelines": [], "queues": [
                  {"element": 2, "path": "p/multiqueue0", "kind": "multiqueue",
                   "limits": {"buffers": 0, "bytes": 10485760,
                              "time": 1000000000},
                   "levels": [{"pad": 3, "buffers": 1, "bytes": 10,
                               "time": 0},
                              {"pad": 5, "buffers": 30, "bytes": 100,
                               "time": 1020000000}],
                   "overruns": 0, "underruns": 0, "buffering": None},
                  {"element": 7, "path": "p/q", "kind": "queue",
                   "leaky": "no", "limits": {"buffers": 200, "bytes": 0,
                                             "time": 0},
                   "levels": [{"buffers": 100, "bytes": 0, "time": 0}],
                   "overruns": 0, "underruns": 0, "buffering": None}]}
    path = open_messages(browser, header, [
        graph, levels, {"type": "end", "protocol": 1, "time": started + 1000,
                        "reason": "stopped"}], "streams.jsonl")
    assert browser.wait(f"!!{element_selector('multiqueue0')} && document.querySelectorAll("
                        "'#graph .level-text').length === 3"), \
        "no level texts for the streams and the queue"
    # For each level text: its text, class, whether it sits on a sink row of
    # its box between that row's pad names, and the bar under it. A queue
    # and a multiqueue look alike, and the short names ("q") leave room.
    rows = json.loads(browser.eval("""JSON.stringify((() => {
      const box = (name) => [...document.querySelectorAll('#graph .node')]
        .find(n => n.querySelector(':scope > .name')?.textContent === name)
        .getBoundingClientRect();
      const names = [...document.querySelectorAll('#graph .padlabel')]
        .map(t => [t.textContent, t.getBoundingClientRect()]);
      return [...document.querySelectorAll('#graph .level-text')].map(t => {
        const r = t.getBoundingClientRect();
        const mid = (r.top + r.bottom) / 2;
        const row = names.filter(([, b]) => mid > b.top && mid < b.bottom);
        const sink = row.find(([n]) => n.startsWith('sink'));
        const src = row.find(([n]) => n.startsWith('src'));
        const under = (sel) => [...document.querySelectorAll(sel)]
          .filter(b => { const q = b.getBoundingClientRect();
                         return q.top >= r.bottom - 3 && q.top < r.bottom + 6
                           && q.left < r.right && q.right > r.left; });
        const track = under('#graph .level-track')[0]?.getBoundingClientRect();
        return {text: t.textContent, cls: t.getAttribute('class'),
                sink: sink?.[0] ?? null,
                between: !!sink && !!src && r.left > sink[1].right &&
                  r.right < src[1].left,
                bars: under('#graph .level-track').length,
                barWidth: track ? Math.round(track.width) : 0,
                barBetween: !!track && !!sink && !!src &&
                  track.left > sink[1].right && track.right < src[1].left,
                inMq: (m => r.left > m.left && r.right < m.right &&
                  r.top > m.top && r.bottom < m.bottom)(box('multiqueue0'))};
      });
    })())"""))
    mq = sorted((r for r in rows if r["inMq"]), key=lambda r: str(r["sink"]))
    assert [(r["text"], r["sink"], r["between"], r["bars"]) for r in mq] == [
        ("0 %", "sink_0", True, 1), ("102 % time", "sink_1", True, 1)], \
        f"multiqueue rows: {rows}"
    assert "ok" in mq[0]["cls"] and "full" in mq[1]["cls"], \
        f"multiqueue colours: {rows}"
    # The limit in the number's colour ("102 % time" all red).
    colours = browser.eval(
        "[...document.querySelectorAll('#graph .level-text.full')].map(t => "
        "[getComputedStyle(t).fill, getComputedStyle(t.querySelector("
        "'.level-limit')).fill])")
    assert colours and all(a == b for a, b in colours), \
        f"the limit is not in the number's colour: {colours}"
    queue = [r for r in rows if not r["inMq"]]
    assert [(r["text"], r["sink"], r["between"], r["bars"]) for r in queue] \
        == [("50 % buffers", "sink", True, 1)], f"the queue's row: {rows}"
    # The zoom changes pixel sizes: compare with the bar's 48 px at scale.
    scale = browser.eval("(m => m ? Number(m[1]) : 1)(document.querySelector("
                         "'#graph > g')?.getAttribute('transform')"
                         "?.match(/scale\\(([\\d.]+)\\)/))")
    assert all(r["barBetween"] and r["barWidth"] >= 48 * scale - 1
               for r in rows), f"bars too short or over the names: {rows}"

    # The pad table: "sometimes" and the other short cells on one line,
    # the headers apart.
    node = browser.eval(f"{element_selector('multiqueue0')}?.dataset.id")
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        "document.querySelector('#details h2')?.textContent === 'multiqueue0'"), \
        "could not select the multiqueue"
    table = json.loads(browser.eval("""JSON.stringify((() => {
      const lines = (cell) => { const r = document.createRange();
        r.selectNodeContents(cell);
        return new Set([...r.getClientRects()].map(q => Math.round(q.top))).size; };
      const table = [...document.querySelectorAll('#details table')]
        .find(t => t.rows[0]?.cells[2]?.textContent === 'presence');
      const heads = [...table.rows[0].cells].map(c => { const r =
        document.createRange(); r.selectNodeContents(c);
        return r.getBoundingClientRect(); });
      return {wrapped: [...table.rows].slice(1).flatMap(row =>
          [...row.cells].slice(0, 3).filter(c => lines(c) > 1)
            .map(c => c.textContent)),
        touching: heads.slice(1).filter((h, i) => h.left - heads[i].right < 4)
          .length,
        heads: [...table.rows[0].cells].map(c => c.textContent).join(),
        named: [...table.rows].slice(1).map(r => r.cells[0].textContent)
          .filter(n => n.includes('('))};
    })())"""))
    # No direction column: the names say it (src_0, sink_0).
    assert table == {"wrapped": [], "touching": 0,
                     "heads": "pad,mode,presence,linked to,caps",
                     "named": []}, f"the pad table: {table}"
    close_details(browser)

    # Open and Reload as wide: the next buttons line up.
    open_panel(browser, "recordings")
    lefts = browser.eval("JSON.stringify([...document.querySelectorAll("
                         "'.rec-row .rec-open')].filter(b => b.offsetParent)"
                         ".map(b => [b.textContent, b.nextElementSibling"
                         ".getBoundingClientRect().left]))")
    lefts = json.loads(lefts)
    assert {t for t, _ in lefts} == {"Open", "Reload"} and \
        len({round(x) for _, x in lefts}) == 1, f"buttons not lined up: {lefts}"
    close_panel(browser, "recordings")
    browser.click("#viewing-close")
    os.remove(path)

    # A card dragged away from its pad goes with the pad: hidden before the
    # pad exists, back where it was dragged to after.
    empty = {"type": "graph", "protocol": 1, "time": started,
             "pipelines": [], "links": []}
    later = {**graph, "time": started + 100000}
    path = open_messages(browser, {**header, "view": {
        "pins": [{"path": "p/multiqueue0:src_0"}]}}, [
        empty, later, {"type": "end", "protocol": 1,
                       "time": started + 1000000, "reason": "stopped"}],
        "dragged.jsonl")
    card = "document.querySelector('.pin-card')"
    assert browser.wait(f"!!{card} && {card}.hidden"), \
        "the card shown before its pad exists"
    browser.click("#step-next")
    assert browser.wait(f"!{card}.hidden"), "no card once the pad exists"
    browser.drag(".pin-card .pin-head", 200, 150)
    assert browser.wait(f"{card}.classList.contains('detached')"), \
        "the card was not dragged away"
    where = browser.eval(f"{card}.style.left + ' ' + {card}.style.top")
    browser.click("#step-back")
    assert browser.wait(f"{card}.hidden"), \
        "a dragged card stays before its pad exists"
    browser.click("#step-next")
    assert browser.wait(f"!{card}.hidden && {card}.style.left + ' ' + "
                        f"{card}.style.top === {json.dumps(where)}"), \
        "the dragged card did not come back where it was"
    # Back at its pad, then dragged off in one move and let go at once: it
    # is where it was dragged to, not in the corner or its old place.
    browser.eval(f"{card}.querySelector('.pin-anchor').click()")
    assert browser.wait(f"!{card}.classList.contains('detached')")
    before = json.loads(browser.eval(
        f"JSON.stringify([{card}.offsetLeft, {card}.offsetTop])"))
    browser.drag(".pin-card .pin-head", 160, 40, steps=1)
    after = json.loads(browser.eval(
        f"JSON.stringify([{card}.offsetLeft, {card}.offsetTop, "
        f"{card}.classList.contains('detached')])"))
    assert after[2] and abs(after[0] - before[0] - 160) < 25 and \
        abs(after[1] - before[1] - 40) < 25, \
        f"the card jumped when let go off its pad: {before} -> {after}"
    browser.click("#viewing-close")
    os.remove(path)


# A pinned pad's events tab: newest first, a seek and its flush as one
# entry, repeats counted, a refused query in red; filters; an entry opened
# whole; the live tab without the old events row; earlier moments of the
# recording without later entries.
def check_pad_events(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header, started = lines[0], lines[0]["started"]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    path, element = element_path_id(graph, "q-r")

    def find(e):
        if e["id"] == element:
            return e
        for c in e["children"]:
            found = find(c)
            if found:
                return found
    queue = next(filter(None, (find(p) for p in graph["pipelines"])))
    pad = next(p for p in queue["pads"] if p["name"] == "src")

    def entry(i, what, type, dir, t, **extra):
        return {"id": i, "what": what, "type": type, "dir": dir,
                "first": started + t, "last": started + t,
                "running": t * 1000, "count": 1, **extra}
    caps = "video/x-raw, format=(string)I420, width=(int)320, " \
        "height=(int)240, framerate=(fraction)30/1"
    first = [
        entry(1, "event", "caps", "down", 0, sticky=True, running=None,
              info={"caps": caps}, text=caps),
        entry(2, "event", "seek", "up", 100000,
              info={"rate": 1, "format": "time", "flags": ["flush"],
                    "start": 2000000000, "stop": None}),
        entry(3, "event", "flush-start", "down", 100100),
        entry(4, "event", "flush-stop", "down", 100200,
              info={"reset_time": True}),
        entry(5, "event", "segment", "down", 100300,
              info={"format": "time", "rate": 1, "start": 2000000000,
                    "stop": None, "base": 0}),
        entry(6, "event", "qos", "up", 200000, count=12,
              info={"type": "underflow", "proportion": 1.1,
                    "diff": 18000000}),
        entry(7, "query", "accept-caps", "down", 300000, ok=False,
              info={"caps": "video/x-raw, format=(string)RGB"},
              text="video/x-raw, format=(string)RGB, width=(int)320"),
    ]
    later = [entry(8, "query", "latency", "up", 1500000, ok=True,
                   info={"live": True, "min": 33000000, "max": None})]
    two = caps + "; video/x-raw, format=(string)NV12"
    last = [
        # Agreeing on a format: one entry.
        entry(9, "query", "caps", "up", 1700000, ok=True,
              info={"filter": None, "caps": two}, text=two),
        entry(10, "query", "accept-caps", "down", 1700100, ok=True,
              info={"caps": caps, "result": True}, text=caps),
        entry(11, "event", "caps", "down", 1700200, info={"caps": caps},
              text=caps),
        entry(12, "query", "allocation", "down", 1700300, ok=True,
              info={"caps": caps, "need_pool": True,
                    "pools": [{"size": 4096, "min": 2, "max": 6,
                               "pool": "GstBufferPool"}],
                    "metas": ["GstVideoMetaAPI"]}),
        entry(13, "event", "gap", "down", 1800000,
              info={"timestamp": 1000000000, "duration": 40000000}),
        entry(14, "event", "latency", "up", 1800100,
              info={"latency": 30000000}),
        entry(15, "query", "position", "up", 1800200, ok=True,
              info={"format": "time", "value": 5000000000}),
        entry(16, "query", "duration", "up", 1800300, ok=True,
              info={"format": "bytes", "value": 1234}),
        entry(17, "query", "seeking", "up", 1800400, ok=True,
              info={"format": "time", "seekable": False}),
        entry(18, "query", "buffering", "up", 1800500, ok=True,
              info={"busy": True, "percent": 40}),
        entry(19, "event", "eos", "down", 1800600, text="eos"),
    ]
    message = lambda t, entries: {
        "type": "pad-events", "protocol": 1, "time": started + t,
        "pads": [{"pad": pad["id"], "pad_path": f"{path}:src",
                  "entries": entries}]}
    file = open_messages(browser, {**header, "view": {
        "pins": [{"path": f"{path}:src", "tab": "events"}]}}, [
        {**graph, "time": started}, message(500000, first),
        message(1600000, later), message(1900000, last),
        {"type": "end", "protocol": 1, "time": started + 2000000,
         "reason": "stopped"}], "pad-events.jsonl")
    card = "document.querySelector('.pin-card')"
    titles = (f"[...{card}.querySelectorAll('.pin-list > .pin-entry')]"
              ".map(e => e.querySelector('.pin-entry-title').textContent)")
    browser.click("#step-next")
    browser.click("#step-next")
    assert browser.wait(f"!!{card} && {titles}.includes('latency query')"), \
        browser.eval(f"JSON.stringify({titles})")
    assert browser.eval(f"[...{card}.querySelectorAll('.pin-tabs button')]"
                        ".filter(b => !b.hidden).map(b => b.textContent)"
                        ".join() === 'live,events'")
    assert json.loads(browser.eval(f"JSON.stringify({titles})")) == [
        "latency query", "accept-caps query refused", "qos", "seek to 2 s",
        "caps"], browser.eval(f"JSON.stringify({titles})")
    rows = f"[...{card}.querySelectorAll('.pin-list > .pin-entry')]"
    assert browser.eval(f"{rows}[1].classList.contains('refused')")
    assert browser.eval(f"{rows}[2].querySelector('.pin-entry-count')"
                        ".textContent === '×12'")
    assert browser.eval(f"{rows}[3].textContent.includes('flushed')")
    assert browser.eval(f"{rows}[4].textContent.includes('before') && "
                        f"{rows}[4].textContent.includes('I420 320×240 30/1')"), \
        browser.eval(f"{rows}[4].textContent")

    # The seek opened shows its four parts; the refused query its caps.
    browser.eval("document.querySelector('.pin-list > .pin-entry:nth-child(4) .pin-entry-line').click()")
    assert browser.wait(f"{card}.querySelectorAll('.pin-entry-members > "
                        ".pin-entry').length === 4")
    browser.eval("document.querySelector('.pin-list > .pin-entry:nth-child(2) .pin-entry-line').click()")
    full = f"{card}.querySelector('.pin-entry-full pre')?.textContent ?? ''"
    assert browser.wait(f"{full}.includes('format=(string)RGB,\\n')"), \
        browser.eval(full)
    assert browser.eval(f"!!{card}.querySelector('.pin-copy')")

    browser.eval("document.querySelector('.pin-filters button:nth-child(4)').click()")
    assert browser.wait(f"{titles}.join() === 'accept-caps query refused'"), \
        browser.eval(f"JSON.stringify({titles})")
    browser.eval("document.querySelector('.pin-filters button:nth-child(5)').click()")
    assert browser.wait(f"!{titles}.includes('qos') && "
                        f"{titles}.length === 4")
    browser.eval("document.querySelector('.pin-filters button:nth-child(1)').click()")

    # An earlier moment: the later entry is not there yet.
    browser.click("#step-back")
    assert browser.wait(f"!{titles}.includes('latency query') && "
                        f"{titles}.includes('qos')"), \
        browser.eval(f"JSON.stringify({titles})")

    # Later: the format agreed on as one entry, the other kinds summed up.
    for _ in range(3):
        browser.click("#step-next")
    assert browser.wait(f"{titles}.includes('negotiated')"), \
        browser.eval(f"JSON.stringify({titles})")
    texts = (f"[...{card}.querySelectorAll('.pin-list > .pin-entry')]"
             ".map(e => e.textContent).join(' | ')")
    for text in ("negotiated", "I420 320×240 30/1 · pool 2–6 × 4.0 KiB", "metas: Video",
                 "1 caps, 1 accept-caps queries", "at 1 s, 40.0 ms",
                 "latency30.0 ms", "position query5 s",
                 "duration query1234 (bytes)", "not seekable", "40 %, busy",
                 "eos"):
        assert browser.eval(f"{texts}.includes({json.dumps(text)})"), \
            f"{text!r} not in {browser.eval(texts)}"
    browser.eval("[...document.querySelectorAll('.pin-list > .pin-entry')]"
                 ".find(e => e.textContent.startsWith(e.querySelector("
                 "'.pin-entry-time').textContent) && e.classList.contains("
                 "'group') && e.textContent.includes('negotiated'))"
                 ".querySelector('.pin-entry-line').click()")
    members = (f"[...{card}.querySelectorAll('.pin-entry-members > "
               ".pin-entry')].map(e => e.textContent).join(' | ')")
    assert browser.wait(f"{members}.includes('(2 structures)')"), \
        browser.eval(members)
    browser.eval("[...document.querySelectorAll('.pin-entry-members "
                 ".pin-entry-line')].at(-1).click()")
    assert browser.wait(f"!!{card}.querySelector('.pin-copy')")
    browser.eval(f"{card}.querySelector('.pin-copy').click()")
    assert browser.wait(f"{card}.querySelector('.pin-copy').textContent "
                        "!== 'copy'"), "copy did nothing"

    # The live tab has no events row any more.
    browser.eval("document.querySelector('.pin-tabs button:nth-child(1)').click()")
    assert browser.wait(f"{card}.querySelector('.pin-events').hidden")
    assert browser.eval(f"![...{card}.querySelectorAll('.pin-rows dt')]"
                        ".some(d => d.textContent === 'events')")
    assert not browser.errors, f"errors in the page: {browser.errors}"
    browser.click("#viewing-close")
    os.remove(file)


# A pinned pad's meter, picture and metadata as recorded at a moment.
def check_recorded_media(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header, started = lines[0], lines[0]["started"]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    path, element = element_path_id(graph, "q-r")

    def find(e):
        if e["id"] == element:
            return e
        for c in e["children"]:
            found = find(c)
            if found:
                return found
    queue = next(filter(None, (find(p) for p in graph["pipelines"])))
    pad = next(p for p in queue["pads"] if p["name"] == "src")["id"]
    where = {"pad": pad, "pad_path": f"{path}:src"}
    at = started + 1000000
    file = open_messages(browser, {**header, "view": {
        "pins": [{"path": f"{path}:src"}]}}, [
        {**graph, "time": started},
        {"type": "pads", "protocol": 1, "time": at, "pads": [where]},
        {"type": "audio", "protocol": 1, "time": at, "audio": [{
            **where, "format": "S16LE", "rate": 48000, "channels": 1,
            "interleaved": True, "positions": ["mono"], "shown": 1,
            "levels": [{"peak": [-3.5], "rms": [-12.25], "clipped": 0,
                        "clipped_total": 0, "silent_for": None,
                        "digital_silence": False}]}]},
        {"type": "video", "protocol": 1, "time": at, "video": [{
            **where, "format": "I420", "width": 320, "height": 240,
            "picture": {"width": 2, "height": 2, "pts": 0,
                        "brightness_avg": 1, "brightness_max": 1,
                        "black": False, "unchanged_for": 0,
                        "rgb": base64.b64encode(bytes([255] * 12)).decode()}}]},
        {"type": "metadata", "protocol": 1, "time": at, "metadata": [{
            **where, "items": [{"kind": "timecode", "count": 25,
                                "recent": 0, "recent_of": 25,
                                "seen_ago": 3000000000,
                                "fields": {"timecode": "10:00:01:00",
                                           "rate": "25",
                                           "drop_frame": "no"}},
                               {"kind": "sei-unregistered", "count": 1,
                                "recent": 0, "recent_of": 25,
                                "seen_ago": 3000000000,
                                "fields": {"uuid": "dc45e9bd", "bytes": "400",
                                           "text": "x264 " + "opt=1 " * 66}}]}]},
        # Half a second later a picture of another pad only: this one's
        # stays the one from before.
        {"type": "video", "protocol": 1, "time": at + 500000, "video": [{
            "pad": 99999, "pad_path": "other:src", "format": "I420",
            "width": 320, "height": 240,
            "picture": {"width": 2, "height": 2, "pts": 0,
                        "brightness_avg": 0, "brightness_max": 0,
                        "black": True, "unchanged_for": 0,
                        "rgb": base64.b64encode(bytes(12)).decode()}}]},
        {"type": "end", "protocol": 1, "time": at + 1000000,
         "reason": "stopped"}], "recorded-media.jsonl")
    card = "document.querySelector('.pin-card')"
    browser.click("#step-next")
    assert browser.wait(f"!!{card} && /−3.5 \\/ −12.3 dBFS/.test("
                        f"{card}.innerText)"), browser.eval(
        f"{card}?.className + ' | ' + {card}?.innerText + ' | ' + "
        "document.getElementById('play-time').textContent")
    canvas = f"{card}.querySelector('.pin-picture')"
    assert browser.wait(f"!{canvas}.hidden"), "no recorded picture"
    tab = (f"[...{card}.querySelectorAll('.pin-tabs button')]"
           ".find(b => b.textContent === 'metadata')")
    assert browser.wait(f"!{tab}.hidden"), "no metadata tab"
    browser.eval(f"{tab}.click()")
    text = f"{card}.querySelector('.pin-meta').innerText"
    assert browser.wait(f"/timecode\\s+seen\\s+last 3.0 s ago, in 25 \\w+\\s+"
                        f"value\\s+10:00:01:00\\s+fps\\s+25/.test({text})"), \
        browser.eval(text)
    # Paused: the age stays.
    time.sleep(1.2)
    assert "last 3.0 s ago" in browser.eval(text)
    # A long value: one line; opened whole, closed with "less".
    long_value = f"{card}.querySelector('.pin-meta dd.long')"
    assert browser.eval(f"!!{long_value}"), "no long value"
    # (The log panel is docked over the card here: no real click.)
    browser.eval(f"{long_value}.dispatchEvent(new PointerEvent('pointerdown', "
                 "{button: 0, bubbles: true}))")
    assert browser.wait(f"{long_value}.classList.contains('open') && "
                        f"{long_value}.querySelector('.pin-meta-value')"
                        ".textContent.length === 401"), "did not open whole"
    browser.eval(f"[...{long_value}.querySelectorAll('button')]"
                 ".find(b => b.textContent === 'less').click()")
    assert browser.wait(f"!{long_value}.classList.contains('open')")
    play_time = "document.getElementById('play-time').textContent"
    shown = browser.eval(play_time)
    browser.click("#step-next")
    assert browser.wait(f"{play_time} !== {json.dumps(shown)}")
    assert browser.wait(f"!{canvas}.hidden"), \
        "the picture went when another pad's came"
    assert not browser.errors, f"errors in the page: {browser.errors}"
    browser.click("#viewing-close")
    os.remove(file)


# A pinned raw pad with nothing of its kind in the recording says why: no
# levels kept; pictures only with record-pictures=on; pictures kept, but
# none of this pad at this moment.
def check_media_notes(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]

    def pad(pad_id, owner, caps):
        return {"id": pad_id, "name": "src", "path": f"p/{owner}:src",
                "direction": "src", "presence": "always", "ghost": False,
                "mode": "push", "caps": caps}

    def element(element_id, name, factory, pads):
        return {"id": element_id, "name": name, "path": f"p/{name}",
                "factory": factory, "type": "GstElement", "bin": False,
                "state": "PLAYING", "children": [], "pads": pads}
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [
                     element(2, "mic", "audiotestsrc", [pad(
                         12, "mic", "audio/x-raw, format=(string)S16LE")]),
                     element(3, "cam", "videotestsrc", [pad(
                         13, "cam", "video/x-raw, format=(string)I420")]),
                     element(4, "cam2", "videotestsrc", [pad(
                         14, "cam2", "video/x-raw, format=(string)I420")])]}]}
    at = started + 1000000
    pads = {"type": "pads", "protocol": 1, "time": at, "pads": [
        {"pad": i, "pad_path": f"p/{name}:src"}
        for i, name in ((12, "mic"), (13, "cam"), (14, "cam2"))]}
    end = {"type": "end", "protocol": 1, "time": at + 1000000,
           "reason": "stopped"}
    view = {"view": {"pins": [{"path": f"p/{n}:src"}
                              for n in ("mic", "cam", "cam2")]}}

    def card(name):
        return ("[...document.querySelectorAll('.pin-card')].find(c => "
                f"c.querySelector('.pin-title')?.textContent === '{name}:src')")

    cards = ("[...document.querySelectorAll('.pin-card')].map(c => "
             "c.querySelector('.pin-title')?.textContent + ': ' + "
             "c.innerText.slice(0, 80)).join(' | ')")

    step = "document.getElementById('play-step').textContent"

    def shows(name, text):
        assert browser.wait(f"{card(name)}?.innerText.includes("
                            f"{json.dumps(text)})"), \
            f"{name}: no {text!r} in {browser.eval(card(name) + '?.innerText')}" \
            f" (cards: {browser.eval(cards)}, at " \
            f"{browser.eval(step)})"

    picture = {"format": "I420", "width": 2, "height": 2, "picture": {
        "width": 1, "height": 1, "pts": 0, "brightness_avg": 1,
        "brightness_max": 1, "black": False, "unchanged_for": 0,
        "rgb": base64.b64encode(bytes([255] * 3)).decode()}}
    for n, (messages, texts) in enumerate((
            ([graph, pads, end],
             (("mic", "Audio levels are not kept in this recording."),
              ("cam", "Pictures are kept with record-pictures=on."))),
            ([graph, pads, {"type": "video", "protocol": 1, "time": at,
                            "video": [{"pad": 13, "pad_path": "p/cam:src",
                                       **picture}]}, end],
             (("cam2", "No picture at this moment."),)))):
        path = open_messages(browser, {**header, **view}, messages,
                             f"media-notes-{n}.jsonl")
        browser.click("#step-next")
        for name, text in texts:
            shows(name, text)
        browser.click("#viewing-close")
        os.remove(path)
    assert not browser.errors, f"errors in the page: {browser.errors}"


# A recording saved around a problem names it in its title.
def check_problem_recording(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header, started = lines[0], lines[0]["started"]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    open_messages(browser, {**header, "kind": "problem",
                            "reason": "p/q1 has been full for 5 s"}, [
        {**graph, "time": started},
        {"type": "end", "protocol": 1, "time": started + 2000000,
         "reason": "problem"}], "problem.jsonl")
    title = "document.getElementById('viewing-text').textContent"
    assert browser.wait(f"{title}.endsWith('around: p/q1 has been full "
                        "for 5 s')"), browser.eval(title)
    browser.click("#viewing-close")


# A snapshot is one moment: its properties, written a few ms after its
# graph, are shown; a pad without caps says so, without "yet" (it may be a
# pipeline stopping).
def check_snapshot(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header, started = lines[0], lines[0]["started"]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    queue = element_path_id(graph, "q-r")
    path = open_messages(browser, {**header, "kind": "snapshot"}, [
        {**graph, "time": started},
        {"type": "properties", "protocol": 1, "time": started + 3000,
         "elements": [{"element": queue[1], "path": queue[0],
                       "properties": [{"name": "max-size-buffers",
                                       "type": "guint", "blurb": "",
                                       "writable": True, "value": 77}]}]},
        {"type": "end", "protocol": 1, "time": started + 7000,
         "reason": "snapshot"}], "snapshot.jsonl")
    assert browser.wait(f"!!{element_selector('q-r')}"), \
        "the snapshot's graph is not shown"
    node = browser.eval(f"{element_selector('q-r')}?.dataset.id")
    rows = "[...document.querySelectorAll('#details table.props tr')]"
    assert browser.click_until(
        f'#graph .node[data-id="{node}"] > rect.box',
        f"{rows}.some(r => r.cells[1]?.textContent === 'max-size-buffers' "
        "&& r.cells[2]?.textContent === '77')", tries=5), \
        "the snapshot's properties are not shown"
    close_details(browser)
    browser.click("#viewing-close")
    os.remove(path)

    # A pad without caps: the queue of the stream levels check.
    tip = "document.querySelector('.tooltip')"
    caps = graph_without_caps(graph)
    path = open_messages(browser, header, [
        {**caps, "time": started},
        {"type": "end", "protocol": 1, "time": started + 1000,
         "reason": "stopped"}], "no-caps.jsonl")
    assert browser.wait(f"!!{element_selector('q-r')}")
    browser.hover(f"{element_selector('q-r')}?.querySelector('.pad[data-port]')")
    assert browser.wait(f"!{tip}.hidden && {tip}.querySelector('.caps-list')"
                        "?.textContent === 'no caps'"), \
        "a pad without caps: " + browser.eval(f"{tip}.textContent")
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)
    browser.click("#viewing-close")
    os.remove(path)


# A graph message as recorded before 0.12: no threads, no pad threads.
def without_threads(value):
    if isinstance(value, dict):
        return {k: without_threads(v) for k, v in value.items()
                if k not in ("threads", "thread")}
    if isinstance(value, list):
        return [without_threads(v) for v in value]
    return value


# In a recording, a problem's "ago" counts from the moment shown, not from
# now: a recording made two days ago says "0 s ago" at its problem.
def check_finding_age(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header = lines[0]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    then = header["started"] - 2 * 86400 * 1000000
    finding = {"id": "flow:x", "severity": "warning", "element": 0,
               "path": "pipeline0", "text": "Data stopped here",
               "count": 1, "first": then + 100000, "last": then + 100000}
    path = open_messages(browser, {**header, "started": then}, [
        {**without_threads(graph), "time": then},
        {"type": "findings", "protocol": 1, "time": then + 100000,
         "findings": [finding]},
        {"type": "end", "protocol": 1, "time": then + 200000,
         "reason": "stopped"}], "old.jsonl")
    # Made before 0.12: the Performance panel says it has no data.
    body = "document.getElementById('performance-body')"
    assert browser.wait("document.getElementById('play-time').textContent"
                        ".endsWith('/ 0:00.100')"), "old recording not opened"
    open_panel(browser, "performance")
    assert browser.wait(f"{body}.textContent.includes('No performance data "
                        "in this recording')"), \
        "performance in an old recording: " + str(browser.eval(
            f"{body}.textContent"))
    close_panel(browser, "performance")
    count = "document.querySelector('#findings-rows .finding-count')"
    assert browser.wait("document.getElementById('play-time').textContent"
                        ".endsWith('/ 0:00.100')"), "old recording not opened"
    move_slider(browser, 1000)
    # A recording made before 0.12 has no threads: the legend says so.
    browser.click("#threads")
    assert browser.wait("document.getElementById('threads-legend')"
                        ".textContent.includes('No thread data in this "
                        "recording')"), "no note for a recording without threads"
    browser.click("#threads")
    # Live pages only: a recording has no .dot, nor the program's CPU.
    assert browser.eval("document.getElementById('process-perf').hidden"), \
        "the program's CPU shown in a recording"
    assert browser.eval("document.getElementById('save-dot')"
                        ".offsetParent === null"), ".dot shown in a recording"
    open_panel(browser, "problems")
    # A recording: nothing to mute.
    assert not browser.eval("document.querySelector('#findings-rows "
                            ".log-mute')"), "mute in a recording"
    assert browser.wait(f"{count}?.textContent === '1× · 0 s ago'"), \
        "a recording's problem age: " + str(browser.eval(
            "document.getElementById('findings-rows').innerText"))
    close_panel(browser, "problems")
    browser.click("#viewing-close")
    os.remove(path)


# In a recording, the Performance panel shows the moment on the slider and
# the minute before it; before the first sample, it says so.
def check_performance_recording(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header = lines[0]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    then = graph["time"]
    thread = graph["threads"][0] if graph.get("threads") else None

    def sample(at, cpu, memory):
        threads = [{"os": 7, "name": "", "cpu": 0.1}]
        if thread:
            threads.insert(0, {"os": thread["os"], "id": thread["id"],
                               "task": thread["task"], "name": thread["name"],
                               "cpu": cpu})
        return {"type": "performance", "protocol": 1, "time": at, "cores": 4,
                "process": {"cpu": cpu + 0.1, "memory": memory,
                            "threads": len(threads)}, "threads": threads}
    path = open_messages(browser, header, [
        {**graph, "time": then},
        sample(then + 100000, 0.4, 100 * 1024 * 1024),
        sample(then + 200000, 0.9, 120 * 1024 * 1024),
        {"type": "end", "protocol": 1, "time": then + 300000,
         "reason": "stopped"}], "perf.jsonl")
    body = "document.getElementById('performance-body')"
    assert browser.wait("document.getElementById('play-time').textContent"
                        ".endsWith('/ 0:00.200')"), "recording not opened"
    open_panel(browser, "performance")
    move_slider(browser, 0)
    assert browser.wait(f"{body}.textContent.includes('No performance data "
                        "at this moment')"), "before the first sample: " + \
        str(browser.eval(f"{body}.textContent"))
    move_slider(browser, 1000)
    assert browser.wait(f"{body}.textContent.includes('100 %') && "
                        f"{body}.textContent.includes('120.0 MiB')"), \
        "the last sample: " + str(browser.eval(f"{body}.textContent"))
    if thread:
        assert browser.eval(f"{body}.textContent.includes('90 %')"), \
            "the thread's CPU: " + str(browser.eval(f"{body}.textContent"))
    close_panel(browser, "performance")
    browser.click("#viewing-close")
    os.remove(path)


# Opening a second recording over the first starts afresh: nothing of the
# first is left (its elements are not taken as the second's earlier ones),
# and closing leaves the page empty.
def check_switch_recordings(browser, good):
    with open(good) as f:
        lines = [json.loads(line) for line in f.read().splitlines()]
    header = lines[0]
    graph = next(m for m in lines if m.get("type") == "graph"
                 and m["pipelines"])
    first = graph["pipelines"][0]
    # The same pipeline with one element more, at the same ids otherwise.
    extra = {**first["children"][0], "id": 999999, "name": "extra",
             "path": first["path"] + "/extra", "pads": [], "children": []}
    more = {**graph, "pipelines": [{**first, "children": [
        *first["children"], extra]}, *graph["pipelines"][1:]]}
    end = {"type": "end", "protocol": 1, "time": graph["time"] + 100000,
           "reason": "stopped"}
    nodes = "document.querySelectorAll('#graph .node').length"
    a = open_messages(browser, header, [graph, end], "first.jsonl")
    assert browser.wait(f"{nodes} > 0"), "first recording not shown"
    count = browser.eval(nodes)
    b = open_messages(browser, header, [more, end], "second.jsonl")
    assert browser.wait(f"{nodes} > {count}"), "second recording not shown"
    appeared = browser.eval("[...document.querySelectorAll('.node.appeared')]"
                            ".map(n => n.textContent)")
    assert appeared == [], f"marked as new in the second: {appeared}"
    browser.click("#viewing-close")
    assert browser.wait(f"{nodes} === 0 && document.getElementById("
                        "'viewing').hidden"), "the page is not empty"
    os.remove(a)
    os.remove(b)


# Charts from a recording's values: two units in two lanes, counters per
# second, the cursor at the slider, a click to move it, PNG and CSV.
def check_charts_recording(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [{
                     "id": 2, "name": "in", "path": "p/in",
                     "factory": "srtsrc", "type": "GstSRTSrc", "bin": False,
                     "state": "PLAYING", "children": [], "pads": []}]}]}
    # 21 s: the round trip 10, 11… 30 ms; 5 packets lost a second.
    levels = [{"type": "levels", "protocol": 1,
               "time": started + i * 1000000, "queues": [], "pipelines": [],
               "sinks": [], "qos": [], "transport": [{
                   "element": 2, "path": "p/in", "kind": "srt-receive",
                   "links": [{"packets": 100 * i, "lost": 5 * i,
                              "retransmitted": 5 * i, "dropped": 0,
                              "rtt_ms": 10 + i, "rate_mbps": 2.0,
                              "latency_ms": 120}]}]} for i in range(21)]
    # A pad's sound and picture, once a second, as recordings keep them.
    media = []
    for i in range(21):
        media.append({"type": "audio", "protocol": 1,
                      "time": started + i * 1000000, "audio": [{
                          "pad": 9, "pad_path": "p/in:src", "levels": [{
                              "peak": [-20.0, -10.0 - i], "rms": [-30.0],
                              "clipped": 0, "clipped_total": 0,
                              "silent_for": None,
                              "digital_silence": False}]}]})
        media.append({"type": "video", "protocol": 1,
                      "time": started + i * 1000000, "video": [{
                          "pad": 9, "pad_path": "p/in:src",
                          "picture": {"brightness_avg": i / 20,
                                      "brightness_max": 1.0}}]})
    end = {"type": "end", "protocol": 1, "time": started + 20000000,
           "reason": "stopped"}
    browser.eval("localStorage.removeItem('pipeline-monitor.charts')")
    path = open_messages(browser, {**header, "view": {"selected": "p/in"}},
                         [graph, *levels, *media, end], "charts.jsonl")
    move_slider(browser, 1000)
    assert browser.wait("!!document.querySelector('#details "
                        ".element-transport dd[data-chart$=\"|rtt_ms\"]')"), \
        "no chartable RTT"
    chart_value(browser, "#details dd[data-chart$='|rtt_ms']")
    chart_value(browser, "#details dd[data-chart$='|latency_ms']")
    chart_value(browser, "#details dd[data-chart$='|lost']")
    assert browser.wait(f"{LEGEND}.length === 3"), browser.eval(LEGEND)
    assert browser.eval(LEGEND) == ["in RTT (ms)", "in latency (ms)",
                                    "in lost (/s)"]
    # ms and /s: two lanes; the whole recording; no live window.
    assert browser.wait(f"{CHART}.lanes === '2'"), \
        browser.eval(f"JSON.stringify({CHART})")
    assert browser.eval(f"Number({CHART}.to) - Number({CHART}.from)") == \
        20000000
    assert browser.eval("document.getElementById('chart-live').hidden && "
                        "document.getElementById('chart-clear').hidden && "
                        "document.getElementById('chart-span').textContent "
                        "=== 'whole recording'")
    # Elapsed in a recording: from its start.
    browser.click("#chart-time")
    assert browser.wait(f"Number({CHART}.zero) === {started}")
    browser.click("#chart-time")
    # The cursor follows the slider.
    move_slider(browser, 500)
    assert browser.wait(f"Number({CHART}.at) === {started + 10000000}"), \
        browser.eval(f"{CHART}.at")
    # Hovering: each value near there.
    box = browser.eval("(r => [r.x, r.y, r.width, r.height])(document."
                       "getElementById('chart-canvas').getBoundingClientRect())")
    left = 64
    width = box[2] - 12 - left
    x = box[0] + left + width * 0.25
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=x,
                 y=box[1] + 20)
    assert browser.wait(f"{CHART}.readout.includes('in RTT')")
    readout = dict(json.loads(browser.eval(f"{CHART}.readout")))
    assert readout["in RTT"] == 15 and readout["in lost"] == 5, readout
    # A click there moves the slider.
    browser.call("Input.dispatchMouseEvent", type="mousePressed", x=x,
                 y=box[1] + 20, button="left", clickCount=1)
    browser.call("Input.dispatchMouseEvent", type="mouseReleased", x=x,
                 y=box[1] + 20, button="left", clickCount=1)
    assert browser.wait("Math.abs(document.getElementById('seek').value - "
                        "250) <= 2"), browser.eval(
                            "document.getElementById('seek').value")
    csv = chart_download(browser, "#chart-csv")
    assert csv["name"].endswith("-chart-1.csv"), csv["name"]
    lines = csv["text"].strip().split("\n")
    assert lines[0] == ('"seconds","time","in RTT (ms)","in latency (ms)",'
                        '"in lost (/s)"'), lines[0]
    assert len(lines) == 22, len(lines)
    assert lines[1].split(",")[0] == "0.000" and \
        lines[1].split(",")[2:] == ["10", "120", ""], lines[1]
    assert lines[-1].split(",")[0] == "20.000" and \
        lines[-1].split(",")[2:] == ["30", "120", "5"], lines[-1]
    png = chart_download(browser, "#chart-png")
    assert png["type"] == "image/png" and png["size"] > 2000 and \
        png["name"].endswith(".png"), png
    # Few points across the chart: each a dot (21 + 21 + 20).
    assert browser.eval(f"{CHART}.dots") == "62", \
        browser.eval(f"JSON.stringify({CHART})")
    # SVG: the same drawing as a vector picture, with its legend.
    svg = chart_download(browser, "#chart-svg")
    assert svg["type"] == "image/svg+xml" and \
        svg["name"].endswith("-chart-1.svg"), svg["name"]
    tree = ElementTree.fromstring(svg["text"])
    texts = [t.text for t in tree.iter("{http://www.w3.org/2000/svg}text")]
    assert "in RTT (ms)" in texts and "in lost (/s)" in texts, texts
    paths = list(tree.iter("{http://www.w3.org/2000/svg}path"))
    assert len([p for p in paths if "A2.5" in p.get("d", "")]) == 3, \
        "no dots in the SVG"
    # Zoomed in a recording: a drag picks a stretch (a quarter of 20 s),
    # double click: the whole again.
    chart_drag(browser, 0.25, 0.5)
    assert browser.wait(f"Math.abs({CHART}.to - {CHART}.from - 5e6) < 4e5"), \
        browser.eval(f"JSON.stringify({CHART})")
    assert re.match(r"^0:0[45]–0:1[01]$", browser.eval(
        "document.getElementById('chart-span').textContent")), \
        browser.eval("document.getElementById('chart-span').textContent")
    # Zoomed in, a drag moves along: right to left, a fifth of the 5 s
    # later; the same length.
    start = browser.eval(f"Number({CHART}.from)")
    chart_drag(browser, 0.6, 0.4)
    assert browser.wait(f"Math.abs(Number({CHART}.from) - {start} - 1e6) < "
                        f"2e5 && Math.abs({CHART}.to - {CHART}.from - 5e6) < "
                        "4e5"), browser.eval(f"JSON.stringify({CHART})")
    # Shift+drag: a stretch again (zooming further in).
    chart_drag(browser, 0.2, 0.6, shift=True)
    assert browser.wait(f"Math.abs({CHART}.to - {CHART}.from - 2e6) < "
                        "3e5"), browser.eval(f"JSON.stringify({CHART})")
    browser.eval(f"{CANVAS}.dispatchEvent(new MouseEvent('dblclick', "
                 "{bubbles: true}))")
    assert browser.wait("document.getElementById('chart-span').textContent "
                        "=== 'whole recording'")
    # Another chart, its own values; the first one kept.
    browser.click("#chart-add")
    assert browser.wait("!document.getElementById('chart-empty').hidden")
    browser.click(".chart-tab:first-child")
    assert browser.wait(f"{LEGEND}.length === 3")
    # Sound and picture: the loudest of each second, brightness in %.
    browser.eval("(d => { d.id = 'media-value'; d.dataset.chart = "
                 "'audio|p/in:src|0|peak\\nvideo|p/in:src|0|brightness_avg'; "
                 "d.textContent = 'x'; document.body.append(d); })"
                 "(document.createElement('span'))")
    browser.click("#chart-add")
    assert browser.wait("document.activeElement?.classList.contains("
                        "'chart-tab-input')")
    browser.eval("document.activeElement.blur()")
    chart_value(browser, "#media-value", "all of them")
    assert browser.wait(f"{LEGEND}.length === 2"), browser.eval(LEGEND)
    assert browser.eval("document.querySelectorAll('#chart-legend "
                        ".no-data').length") == 0
    csv = chart_download(browser, "#chart-csv")["text"].strip().split("\n")
    assert csv[0].endswith('"in 1 peak (dBFS)","in:src brightness '
                           'avg (%)"'), csv[0]
    rows = [line.split(",") for line in csv[1:]]
    peaks = [float(r[2]) for r in rows if r[2]]
    bright = [float(r[3]) for r in rows if r[3]]
    assert peaks[:3] == [-10.0, -11.0, -12.0] and len(peaks) == 21, peaks
    assert bright[:3] == [0.0, 5.0, 10.0] and len(bright) == 21, bright
    browser.eval("document.getElementById('media-value').remove()")
    # A value the recording does not have: no data, at once.
    browser.eval("(d => { d.id = 'none-value'; d.dataset.chart = "
                 "'queue|p/missing|0|time'; d.textContent = 'x'; "
                 "document.body.append(d); })(document.createElement('span'))")
    chart_value(browser, "#none-value")
    assert browser.wait("(n => n?.dataset.tip === 'Not in this recording')("
                        "document.querySelector('#chart-legend .no-data "
                        ".chart-no-data'))"), browser.eval(LEGEND)
    browser.eval("document.getElementById('none-value').remove()")
    browser.click("#viewing-close")
    browser.eval("localStorage.removeItem('pipeline-monitor.charts')")
    close_panel(browser, "charts")
    os.remove(path)


# Values that stop for a while (a link cut): the lines break there, and
# a counter's rate does not span the gap.
def check_chart_gaps(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [{
                     "id": 2, "name": "in", "path": "p/in",
                     "factory": "srtsrc", "type": "GstSRTSrc", "bin": False,
                     "state": "PLAYING", "children": [], "pads": []}]}]}

    def link(i):
        return {"packets": 100 * i, "lost": 5 * i, "retransmitted": 0,
                "dropped": 0, "rtt_ms": 10 + i, "rate_mbps": 2.0,
                "latency_ms": 120}
    # Values from 0 to 8 s and from 15 to 20 s; none in between.
    levels = [{"type": "levels", "protocol": 1,
               "time": started + i * 1000000, "queues": [], "pipelines": [],
               "sinks": [], "qos": [], "transport": [{
                   "element": 2, "path": "p/in", "kind": "srt-receive",
                   "links": [link(i)]}]}
              for i in [*range(9), *range(15, 21)]]
    end = {"type": "end", "protocol": 1, "time": started + 20000000,
           "reason": "stopped"}
    browser.eval("localStorage.removeItem('pipeline-monitor.charts')")
    path = open_messages(browser, header, [graph, *levels, end], "gaps.jsonl")
    assert browser.wait(f"!!{element_selector('in')}")
    open_panel(browser, "charts")
    browser.click("#chart-add")
    assert browser.wait("document.activeElement?.classList.contains("
                        "'chart-tab-input')")
    browser.eval("document.activeElement.blur()")
    browser.eval("(d => { d.id = 'gap-value'; d.dataset.chart = "
                 "'srt|p/in|0|rtt_ms\\nsrt|p/in|0|lost'; d.textContent = 'x'; "
                 "document.body.append(d); })(document.createElement('span'))")
    chart_value(browser, "#gap-value", "all of them")
    assert browser.wait(f"{LEGEND}.length === 2"), browser.eval(LEGEND)
    # Two lines, each in two pieces.
    assert browser.wait(f"{CHART}.segments === '4'"), \
        browser.eval(f"JSON.stringify({CHART})")
    csv = chart_download(browser, "#chart-csv")["text"].strip().split("\n")
    rows = {line.split(",")[0]: line.split(",")[2:] for line in csv[1:]}
    # The rate right after the gap would span it: none there.
    assert rows["15.000"] == ["25", ""], rows["15.000"]
    assert rows["16.000"] == ["26", "5"], rows["16.000"]
    browser.eval("document.getElementById('gap-value').remove()")
    browser.click("#viewing-close")
    browser.eval("localStorage.removeItem('pipeline-monitor.charts')")
    close_panel(browser, "charts")
    os.remove(path)


# Where problems start in a recording: marks under the slider, by
# severity; again when a problem comes back; a click goes there.
def check_slider_marks(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": []}]}
    full = {"id": "full:p/q", "severity": "warning", "element": 1,
            "path": "p/q", "text": "p/q has been full for 5 s"}
    link = {"id": "link:p/a", "severity": "error", "element": 1,
            "path": "p/a", "text": "p/a could not link"}

    def findings(at, *found):
        return {"type": "findings", "protocol": 1,
                "time": started + at * 1000000, "findings": list(found)}
    messages = [graph, findings(0), findings(2, full), findings(3, full),
                findings(5), findings(6, link), findings(8, full, link),
                {"type": "end", "protocol": 1, "time": started + 10000000,
                 "reason": "stopped"}]
    path = open_messages(browser, header, messages, "marks.jsonl")
    marks = "[...document.querySelectorAll('#seek-marks .seek-mark')]"
    assert browser.wait(f"{marks}.length === 3"), \
        browser.eval(f"{marks}.length")
    got = browser.eval(f"{marks}.map(m => [Math.round(parseFloat("
                       "m.style.left)), m.classList.contains('error'), "
                       "m.dataset.tip])")
    # The recording ends at its last state (8 s), not at "end".
    assert [g[:2] for g in got] == [[25, False], [75, True], [100, False]], got
    assert got[1][2] == "0:06.000 p/a could not link", got[1][2]
    browser.eval(f"{marks}[1].click()")
    assert browser.wait("Number(document.getElementById('seek').value) "
                        "=== 750"), browser.eval(
                            "document.getElementById('seek').value")
    browser.click("#viewing-close")
    assert browser.wait(f"{marks}.length === 0"), "marks left after closing"
    os.remove(path)


# A recording the tracer made for a problem names no pins and no charts:
# its pads with pictures are pinned (with the picture). One with charts in
# its view shows them while open, and this browser's own charts come back
# after; the episode recordings on the site have both.
def check_recorded_view(browser, episode):
    with open(episode) as f:
        lines = [json.loads(l) for l in f if l.strip()]
    header, messages = lines[0], lines[1:]
    cards = "[...document.querySelectorAll('.pin-card')]"
    tabs = ("[...document.querySelectorAll('.chart-tab-name')]"
            ".map(t => t.textContent)")
    stored = "localStorage.getItem('pipeline-monitor.charts')"
    own, own_stored = None, browser.eval(stored)
    for view, name in ((None, "no-view.jsonl"), (header["view"], "view.jsonl")):
        path = open_messages(browser, {**header, "view": view}, messages, name)
        assert browser.wait(f"{cards}.length === 2 && {cards}.every((c, i) "
                            "=> c.textContent.startsWith(['avdec_h264-0:src', "
                            "'videoconvert0:src'][i]))"), \
            browser.eval(f"{cards}.map(c => c.textContent.slice(0, 60))")
        # Halfway: a moment with a picture.
        browser.eval("(s => { s.value = s.max / 2; s.dispatchEvent("
                     "new Event('input', {bubbles: true})); })"
                     "(document.getElementById('seek'))")
        assert browser.wait("[...document.querySelectorAll('.pin-picture')]"
                            ".some(c => !c.closest('[hidden]'))"), \
            "no picture on the pinned pad"
        if view:
            assert browser.wait(f"JSON.stringify({tabs}) === '[\"SRT\"]' && "
                                "!document.getElementById('charts-panel')"
                                ".hidden"), browser.eval(tabs)
        else:
            # This browser's own charts.
            own = browser.eval(tabs)
            assert "SRT" not in own, own
        browser.click("#viewing-close")
        own_json = json.dumps(own, separators=(",", ":"))
        assert browser.wait(f"JSON.stringify({tabs}) === "
                            f"{json.dumps(own_json)}"), browser.eval(tabs)
        os.remove(path)
    assert browser.eval(stored) == own_stored, "the browser's charts changed"


# Every layout, from a recording: 1 and 2 channels horizontal bars with a
# row each and no channels tab; 3 to 16 vertical bars in groups (pairs, the
# rest together), with the channels tab; 17 dots. Folded: two small bars.
def check_meter_layouts(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]
    layouts = [  # name, positions, layout, bars or dots, groups
        ("m1", ["mono"], "h", 1, None),
        ("m2", ["FL", "FR"], "h", 2, None),
        ("m3", ["FL", "FR", "LFE"], "v", 3, ["FL FR", "LFE"]),
        ("m8", ["FL", "FR", "C", "LFE", "RL", "RR", "SL", "SR"], "v", 8,
         ["FL FR", "C LFE", "RL RR", "SL SR"]),
        ("m12", ["FL", "FR", "C", "LFE", "RL", "RR", "SL", "SR", "TFL",
                 "TFR", "TRL", "TRR"], "v", 12,
         ["FL FR", "C LFE", "RL RR", "SL SR", "TFL TFR", "TRL TRR"]),
        ("m16", [str(c + 1) for c in range(16)], "v", 16,
         [f"{c} {c + 1}" for c in range(1, 17, 2)]),
        ("m17", [str(c + 1) for c in range(17)], "dots", 17, None),
        ("m31", ["FL", "FR", "C", "LFE"], "v", 4, ["FL FR", "C LFE"]),
        ("m51s", ["FL", "FR", "C", "LFE", "SL", "SR"], "v", 6,
         ["FL FR", "C LFE", "SL SR"]),
        ("m61", ["FL", "FR", "C", "LFE", "RC", "SL", "SR"], "v", 7,
         ["FL FR", "C LFE RC", "SL SR"]),
        ("m71w", ["FL", "FR", "C", "LFE", "RL", "RR", "FLC", "FRC"], "v", 8,
         ["FL FR", "C LFE", "RL RR", "FLC FRC"]),
        ("m916", ["FL", "FR", "C", "LFE", "RL", "RR", "SL", "SR", "TFL",
                  "TFR", "TRL", "TRR", "TSL", "TSR", "WL", "WR"], "v", 16,
         ["FL FR", "C LFE", "RL RR", "SL SR", "TFL TFR", "TRL TRR",
          "TSL TSR", "WL WR"]),
        ("m222", ["FL", "FR", "C", "LFE", "RL", "RR", "FLC", "FRC", "RC",
                  "LFE2", "SL", "SR", "TFL", "TFR", "TFC", "TC", "TRL", "TRR",
                  "TSL", "TSR", "TRC", "BFC", "BFL", "BFR"], "dots", 24,
         None),
    ]
    children = []
    for k, (name, positions, *_rest) in enumerate(layouts):
        children.append({
            "id": 10 + k, "name": name, "path": f"p/{name}",
            "factory": "fakesink", "type": "GstFakeSink", "bin": False,
            "state": "PLAYING", "children": [], "pads": [{
                "id": 100 + k, "name": "sink", "path": f"p/{name}:sink",
                "direction": "sink", "presence": "always",
                "caps": "audio/x-raw, format=(string)S16LE, "
                        f"channels=(int){len(positions)}"}]})
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": children}]}
    messages = [graph]
    for i in range(3):
        at = started + (i + 1) * 1000000
        pads, audio = [], []
        for k, (name, positions, *_rest) in enumerate(layouts):
            where = {"pad": 100 + k, "pad_path": f"p/{name}:sink"}
            pads.append(where)
            audio.append({**where, "format": "S16LE", "rate": 48000,
                          "channels": len(positions), "interleaved": True,
                          "positions": positions, "shown": len(positions),
                          "levels": [{"peak": [-12.0], "rms": [-15.0],
                                      "clipped": 0,
                                      # A long count: the bars keep their
                                      # width.
                                      "clipped_total": 456000
                                      if name == "m8" and c == 0 else 0,
                                      "silent_for": None,
                                      "digital_silence": False}
                                     for c in range(len(positions))]})
        messages += [{"type": "pads", "protocol": 1, "time": at,
                      "pads": pads},
                     {"type": "audio", "protocol": 1, "time": at,
                      "audio": audio}]
    messages.append({"type": "end", "protocol": 1,
                     "time": started + 4000000, "reason": "stopped"})
    path = open_messages(browser, {**header, "view": {"pins": [
        {"path": f"p/{name}:sink", "detached": True, "x": 10 + 270 * (k % 5),
         "y": 10 + 260 * (k // 5)}
        for k, (name, *_rest) in enumerate(layouts)]}}, messages,
        "layouts.jsonl")
    assert browser.wait("!document.getElementById('viewing').hidden && "
                        "!!document.querySelector('[data-port=\"p106\"]')")
    move_slider(browser, 900)

    def card(name):
        return ("[...document.querySelectorAll('.pin-card')].find(c => "
                "c.querySelector('.pin-title').textContent === "
                f"{json.dumps(name + ':sink')})")
    for name, positions, layout, count, groups in layouts:
        c = card(name)
        assert browser.wait(f"{c}?.querySelector('.meter-bars')?.classList"
                            f".contains({json.dumps(layout)})"), (name,
            browser.eval(f"{c}?.querySelector('.meter-bars')?.className"))
        shown = {"h": "'.meter'", "v": "'.meter-bar.vertical'",
                 "dots": "'.meter-dot'"}[layout]
        assert browser.eval(f"{c}.querySelectorAll({shown}).length") == \
            count, name
        tab = (f"[...{c}.querySelectorAll('.pin-tabs button')].find(b => "
               "b.textContent === 'channels')")
        assert browser.eval(f"{tab}.hidden") == (layout == "h"), name
        if groups:
            got = browser.eval(f"[...{c}.querySelectorAll('.meter-group')]"
                               ".map(g => [...g.querySelectorAll("
                               "'.meter-label')].map(l => l.textContent)"
                               ".join(' '))")
            assert got == groups, (name, got)
        if layout != "h":
            assert browser.eval(f"{c}.querySelectorAll('.channel-table tr')"
                                ".length") == count + 1, name
            # Named with a channel mask, numbered without: in the table too.
            first = browser.eval(f"{c}.querySelector('.channel-table "
                                 "td.col-ch').textContent")
            assert first == (positions[0] if positions[0].isdigit()
                             else f"1 {positions[0]}"), (name, first)
            # A bar in every row, as wide as its column.
            browser.eval(f"{tab}.click()")
            assert browser.wait(f"!{c}.querySelector('.pin-channels')"
                                ".hidden")
            widths = browser.eval(f"[...{c}.querySelectorAll('.channel-table "
                                  "td.col-level .meter-bar')].map(b => "
                                  "b.getBoundingClientRect().width)")
            # Room left for a scrollbar that stays (about 15 px).
            assert len(widths) == count and min(widths) > 40 and \
                max(widths) - min(widths) < 1, (name, widths)
            assert browser.eval(f"(() => {{ const l = {c}.querySelector("
                                "'.pin-channels .pin-list'); return "
                                "l.scrollWidth <= l.clientWidth; })()"), name
            # Its labels changed while the channels are open (folded and
            # unfolded), then back to live: shown again, not measured as 0.
            browser.eval(f"{c}.querySelector('.pin-fold').click()")
            browser.eval(f"{c}.querySelector('.pin-fold').click()")
            time.sleep(1.5)
            browser.eval(f"[...{c}.querySelectorAll('.pin-tabs button')]"
                         ".find(b => b.textContent === 'live').click()")
            assert browser.wait(f"[...{c}.querySelectorAll(':scope > "
                                ".pin-rows > dt')].filter(d => !d.hidden)"
                                ".every(d => d.getBoundingClientRect().width "
                                "> 10)"), (name, browser.eval(
                f"{c}.style.getPropertyValue('--label-w')"))
            browser.eval(f"{tab}.click()")
            # The header above the rows (a bar does not show through it),
            # a name over every column, the values from the left.
            head = f"{c}.querySelector('.channel-table th.col-level')"
            assert browser.eval(f"{head}.textContent") == "level", name
            assert not browser.eval(
                f"(() => {{ const l = {c}.querySelector('.pin-channels "
                ".pin-list'); l.scrollTop = 12; const r = "
                f"{head}.getBoundingClientRect(); const e = document"
                ".elementFromPoint(r.x + r.width / 2, r.y + r.height / 2); "
                "l.scrollTop = 0; return !!e?.closest('td') && "
                f"{c}.contains(e); }})()"), name
            assert browser.eval(f"[...{c}.querySelectorAll('.channel-table "
                                "td')].every(t => getComputedStyle(t)"
                                ".textAlign === 'left')"), name
            if name == "m8":
                state = f"{c}.querySelector('.channel-table td.col-state')"
                assert browser.eval(f"{state}.textContent") == "clip"
                assert browser.eval(f"{state}.dataset.tip") == \
                    "456,000 samples clipped since pinned"
            # The values and the column names fit (not cut).
            cut = browser.eval(f"[...{c}.querySelectorAll('.channel-table "
                               "td:not(.col-level), .channel-table th')]"
                               ".filter(t => "
                               "t.scrollWidth > t.clientWidth).length")
            assert cut == 0, (name, cut)
            browser.eval(f"[...{c}.querySelectorAll('.pin-tabs button')]"
                         ".find(b => b.textContent === 'live').click()")
        if layout == "v":
            # The bars fill the card's width; no two names overlap.
            gap = browser.eval(f"(() => {{ const box = {c}.querySelector("
                               "'.meter-bars').getBoundingClientRect(); "
                               f"const cells = {c}.querySelectorAll("
                               "'.meter-vcell'); return Math.round(box.right "
                               "- cells[cells.length - 1]"
                               ".getBoundingClientRect().right); })()")
            assert 0 <= gap <= 4, (name, gap)
            overlaps = browser.eval(
                f"(() => {{ const r = [...{c}.querySelectorAll("
                "'.meter-vcell .meter-label')].map(l => "
                "l.getBoundingClientRect()); return r.filter((a, i) => "
                "r.some((b, j) => j > i && a.left < b.right - 0.5 && "
                "b.left < a.right - 0.5 && a.top < b.bottom - 0.5 && "
                "b.top < a.bottom - 0.5)).length; })()")
            assert overlaps == 0, (name, overlaps)
    # Folded: two small bars (each of two channels, or the loudest and the
    # quietest).
    for name in ("m2", "m8"):
        c = card(name)
        browser.eval(f"{c}.querySelector('.pin-fold').click()")
        assert browser.wait(f"!{c}.querySelector('.meter-mini').hidden && "
                            f"{c}.querySelectorAll('.meter-mini "
                            ".meter-bar').length === 2"), name
    browser.click("#viewing-close")
    os.remove(path)


# 256 channels (the most), from a recording: one dot each, 24 to a row; the
# silent channel 100 (its problem names it) has a border; clicking its dot
# opens its row in the channels tab; sorting keeps the order while values
# change; "problems only" leaves its row.
def check_many_channels(browser, good):
    with open(good) as f:
        header = json.loads(f.readline())
    started = header["started"]
    caps = ("audio/x-raw, format=(string)S16LE, rate=(int)48000, "
            "channels=(int)256, layout=(string)interleaved")
    graph = {"type": "graph", "protocol": 1, "time": started, "links": [],
             "threads": [], "pipelines": [{
                 "id": 1, "name": "p", "path": "p", "factory": "pipeline",
                 "type": "GstPipeline", "bin": True, "state": "PLAYING",
                 "pads": [], "children": [{
                     "id": 2, "name": "big", "path": "p/big",
                     "factory": "fakesink", "type": "GstFakeSink",
                     "bin": False, "state": "PLAYING", "children": [],
                     "pads": [{"id": 9, "name": "sink", "path": "p/big:sink",
                               "direction": "sink", "presence": "always",
                               "caps": caps}]}]}]}
    where = {"pad": 9, "pad_path": "p/big:sink"}
    messages = [graph]
    for i in range(6):
        at = started + (i + 1) * 1000000
        levels = [{"peak": [None if c == 99 else -12.0 - (c % 10)],
                   "rms": [None if c == 99 else -15.0 - (c % 10)],
                   "clipped": 0, "clipped_total": 0,
                   "silent_for": (i + 1) * 10**9 if c == 99 else None,
                   "digital_silence": c == 99} for c in range(256)]
        messages += [
            {"type": "pads", "protocol": 1, "time": at, "pads": [where]},
            {"type": "audio", "protocol": 1, "time": at, "audio": [{
                **where, "format": "S16LE", "rate": 48000, "channels": 256,
                "interleaved": True,
                "positions": [str(c + 1) for c in range(256)], "shown": 256,
                "levels": levels}]},
            {"type": "findings", "protocol": 1, "time": at, "findings": [{
                "id": "channel-silent:p/big", "severity": "warning",
                "element": 2, "path": "p/big", "channels": [99],
                "text": "Channel 100 is silent at p/big for 30 s while its "
                        "pair has sound (every sample is 0)",
                "hint": "One side of a channel pair has no sound."}]}]
    messages.append({"type": "end", "protocol": 1,
                     "time": started + 7000000, "reason": "stopped"})
    path = open_messages(browser, {**header, "view": {
        "pins": [{"path": "p/big:sink"}]}}, messages, "many.jsonl")
    # Once it is shown: a move before that is lost.
    assert browser.wait("!document.getElementById('viewing').hidden && "
                        "!!document.querySelector('[data-port=\"p9\"]')")
    move_slider(browser, 800)
    card = ("[...document.querySelectorAll('.pin-card')].find(c => "
            "c.querySelector('.pin-title').textContent === 'big:sink')")
    assert browser.wait(f"{card}?.querySelectorAll('.meter-dot').length "
                        "=== 256"), "no 256 dots"
    assert browser.eval(f"[...{card}.querySelectorAll('.meter-dots-label')]"
                        ".map(l => l.textContent).join()") == \
        ",".join(str(r + 1) for r in range(0, 256, 24))
    # Every dot the same size, in whole pixels.
    assert browser.eval(f"[...new Set([...{card}.querySelectorAll("
                        "'.meter-dot')].map(d => { const r = "
                        "d.getBoundingClientRect(); return r.width + 'x' + "
                        "r.height; }))].join()") == "8x8"
    # Its tip shown, then the dot clicked: the channels tab opens and no tip
    # is left over it.
    browser.eval(f"{card}.querySelectorAll('.meter-dot')[3].dispatchEvent("
                 "new PointerEvent('pointerover', {bubbles: true, "
                 "pointerType: 'mouse'}))")
    assert browser.wait("!document.querySelector('.tip-pop').hidden")
    dot = browser.eval(f"(() => {{ const r = {card}.querySelectorAll("
                       "'.meter-dot')[3].getBoundingClientRect(); return "
                       "[r.x + r.width / 2, r.y + r.height / 2]; })()")
    for kind in ("mousePressed", "mouseReleased"):
        browser.call("Input.dispatchMouseEvent", type=kind, x=dot[0], y=dot[1],
                     button="left", clickCount=1)
    assert browser.wait(f"!{card}.querySelector('.pin-channels').hidden && "
                        "document.querySelector('.tip-pop').hidden"), \
        browser.eval("document.querySelector('.tip-pop').textContent")
    browser.eval(f"[...{card}.querySelectorAll('.pin-tabs button')].find(b => "
                 "b.textContent === 'live').click()")
    marked = (f"[...{card}.querySelectorAll('.meter-dot')].map((d, i) => "
              "d.classList.contains('problem-silent') ? i + 1 : 0)"
              ".filter(Boolean).join()")
    assert browser.wait(f"{marked} === '100'"), browser.eval(marked)
    # Its dot clicked: its row, in the channels tab.
    browser.eval(f"{card}.querySelectorAll('.meter-dot')[99].click()")
    picked = f"{card}.querySelector('.channel-table tr.picked')"
    assert browser.wait(f"{picked}?.querySelector('.col-ch').textContent "
                        f"=== '100' && !{card}.querySelector('.pin-channels')"
                        ".hidden"), browser.eval(f"{picked}?.textContent")
    assert browser.eval(f"{picked}.classList.contains('bad')")
    assert browser.eval(f"{card}.querySelectorAll('.channel-table tr')"
                        ".length") == 257
    # Sorted by peak: the silent one first, and kept as the values change.
    first = (f"[...{card}.querySelectorAll('.channel-table td.col-ch')]"
             ".slice(0, 3).map(t => t.textContent).join()")
    browser.eval(f"{card}.querySelector('.channel-table th[data-col=peak]')"
                 ".click()")
    order = browser.eval(first)
    assert order.startswith("100,"), order
    move_slider(browser, 950)
    time.sleep(0.5)
    assert browser.eval(first) == order, (order, browser.eval(first))
    # Problems only: its row alone.
    browser.eval(f"{card}.querySelector('.pin-channels-only input').click()")
    shown = (f"[...{card}.querySelectorAll('.channel-table tr')].slice(1)"
             ".filter(r => !r.hidden).map(r => r.querySelector('.col-ch')"
             ".textContent).join()")
    assert browser.eval(shown) == "100", browser.eval(shown)
    browser.click("#viewing-close")
    os.remove(path)
    # Opened on the channels tab (a saved pin): the table scrolls inside a
    # card of the usual height, not 256 rows tall.
    path = open_messages(browser, {**header, "view": {
        "pins": [{"path": "p/big:sink", "tab": "channels"}]}}, messages,
        "many-tab.jsonl")
    assert browser.wait("!document.getElementById('viewing').hidden && "
                        "!!document.querySelector('[data-port=\"p9\"]')")
    move_slider(browser, 800)
    assert browser.wait(f"!{card}?.querySelector('.pin-channels').hidden && "
                        f"{card}.querySelectorAll('.channel-table tr')"
                        ".length === 257")
    assert browser.wait(f"{card}.offsetHeight < 600"), \
        browser.eval(f"{card}.offsetHeight")
    browser.click("#viewing-close")
    os.remove(path)


def element_path_id(graph, name):
    """(path, id) of the element called name in a graph message."""
    def walk(element):
        if element["name"] == name:
            return element["path"], element["id"]
        for child in element["children"]:
            found = walk(child)
            if found:
                return found
        return None
    for pipeline in graph["pipelines"]:
        found = walk(pipeline)
        if found:
            return found
    raise AssertionError(f"no {name} in the graph")


def graph_without_caps(graph):
    """The graph with no caps on any pad."""
    def strip(element):
        return {**element, "pads": [{k: v for k, v in p.items() if k != "caps"}
                                    for p in element["pads"]],
                "children": [strip(c) for c in element["children"]]}
    return {**graph, "pipelines": [strip(p) for p in graph["pipelines"]]}


# A folder that cannot be made: Record says why, and nothing runs.
def check_record_fails(browser, serve):
    blocker = os.path.join(RECORDINGS, "not-a-folder")
    with open(blocker, "w"):
        pass
    folder = os.path.join(blocker, "recordings").replace("\\", "/")
    server, url = start_server(serve, RESTART_PIPELINE,
                               extra=f'recordings="{folder}"')
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('q-r')}", timeout=10)
        open_panel(browser, "recordings")
        assert browser.wait("!document.getElementById('record').disabled")
        browser.click("#record")
        error = "document.getElementById('recordings-error')"
        assert browser.wait(f"!{error}.hidden && "
                            f"{error}.textContent.startsWith('Cannot create')"), \
            "a failed Record was not reported"
        assert browser.eval("!document.querySelector("
                            "'#recordings-counter .count')"), \
            "a failed Record shows as running"

        # Without the program the live page adds and opens nothing: its
        # last state stays on screen.
        added = os.path.join(RECORDINGS, "added.jsonl")
        with open(added, "w") as f:
            f.write(json.dumps({"format": "pipeline-monitor-recording",
                                "version": 1, "kind": "snapshot",
                                "started": 1794139542123456}) + "\n")
        browser.set_file("#file-input", added)
        assert browser.wait(f"!!{added_row('added.jsonl')}")
        # One saved around a problem names it in its tooltip.
        problem = os.path.join(RECORDINGS, "problem.jsonl")
        with open(problem, "w") as f:
            f.write(json.dumps({"format": "pipeline-monitor-recording",
                                "version": 1, "kind": "problem",
                                "started": 1794139542123456,
                                "reason": "p/q1 has been full for 5 s"})
                    + "\n")
        browser.set_file("#file-input", problem)
        kind = f"{added_row('problem.jsonl')}?.querySelector('.rec-kind')"
        assert browser.wait(f"({kind}?.dataset.tip ?? '').includes("
                            "'p/q1 has been full')"), browser.eval(
            f"{kind}?.outerHTML")
        assert browser.eval(f"!{added_row('added.jsonl')}"
                            "?.querySelector('.rec-kind').dataset.tip")
        os.remove(problem)
        server.terminate()
        server.wait()
        assert browser.wait("document.getElementById('connection')"
                            ".textContent !== 'connected'", timeout=10)
        assert browser.wait(
            "document.getElementById('add-file').disabled && [...document"
            ".querySelectorAll('#recordings-rows button')].every(b => "
            "b.disabled)"), "buttons still on without the program"
        assert browser.eval("document.querySelector('.rec-offline')"
                            ".textContent.includes('pipeline-monitor command')")
        browser.eval("(() => { const d = new DataTransfer(); "
                     "d.items.add(new File(['{}'], 'late.jsonl')); "
                     "window.dispatchEvent(new DragEvent('drop', "
                     "{dataTransfer: d, cancelable: true})); })()")
        assert browser.wait(f"{error}.textContent.includes("
                            "'when the program runs')"), \
            "a file dropped without the program was not refused"
        assert browser.eval(f"!{added_row('late.jsonl')}")
        assert browser.eval(f"!!{element_selector('q-r')}"), \
            "the last state is gone"
        assert not browser.errors, f"errors in the page: {browser.errors}"
        close_panel(browser, "recordings")
        os.remove(added)
    finally:
        if server.poll() is None:
            server.terminate()
            server.wait()
        os.remove(blocker)


# The kind column starts at the same place in every row of the list
# (stored, added, demo rows alike).
KINDS_ALIGNED = ("(xs => xs.length > 1 && xs.every(x => Math.abs(x - xs[0]) < 1))"
                 "([...document.querySelectorAll('#recordings-rows .rec-row "
                 ".rec-kind')].map(k => k.getBoundingClientRect().left))")


# Damaged versions of a recording (fixed seed: repeatable): lines lost,
# doubled, swapped or cut; values of the wrong type, null, huge, negative;
# unknown types; deep nesting; garbage.
def damaged_recordings(text, count, seed=11):
    rnd = random.Random(seed)
    lines = text.splitlines()
    odd = [None, "", "x", -1, 2 ** 63, -(2 ** 63), 1e308, [], {}, [1, "a"],
           {"a": {"b": [None]}}, True]

    def shake(value, depth=0):
        if isinstance(value, dict) and value and depth < 6:
            key = rnd.choice(list(value))
            if rnd.random() < 0.6:
                value[key] = shake(value[key], depth + 1)
            elif rnd.random() < 0.5:
                del value[key]
            else:
                value[key] = rnd.choice(odd)
            return value
        if isinstance(value, list) and value and depth < 6:
            i = rnd.randrange(len(value))
            value[i] = shake(value[i], depth + 1)
            return value
        return rnd.choice(odd)

    for _ in range(count):
        out = list(lines)
        for _ in range(rnd.randint(1, 4)):
            # The header (line 0) now and then too.
            i = rnd.randrange(0 if rnd.random() < 0.15 else 1, len(out))
            kind = rnd.randrange(8)
            if kind == 0:
                del out[i]
            elif kind == 1:
                out.insert(i, out[i])
            elif kind == 2:
                j = rnd.randrange(1, len(out))
                out[i], out[j] = out[j], out[i]
            elif kind == 3:
                out[i] = out[i][:rnd.randrange(len(out[i]) + 1)]
            elif kind == 4:
                out.insert(i, rnd.choice(["null", "5", "[]", "{}", "\x00",
                                          "{" * 200, "garbage"]))
            else:
                try:
                    message = json.loads(out[i])
                except ValueError:
                    continue
                if kind == 5 and isinstance(message, dict):
                    message["type"] = rnd.choice(["graph", "levels", "pads",
                                                  "properties", "latency",
                                                  "zzz", 7])
                message = shake(message)
                out[i] = json.dumps(message)
        yield "\n".join(out) + "\n"


def check_guide(browser, site):
    browser.call("Page.navigate", url="about:blank")
    browser.call("Page.navigate", url=site)
    link = "document.getElementById('guide-link')"
    assert browser.wait(f"!!{link}?.offsetParent"), "no Guide link on the site"
    assert browser.eval("[...document.querySelectorAll('#empty a')].some(a => "
                        "a.getAttribute('href') === 'guide/')")
    for page, heading in (("", "Get started"), ("tour.html", "Tour"),
                          ("options.html", "Options"),
                          ("troubleshooting.html", "Troubleshooting")):
        browser.call("Page.navigate", url=f"{site}guide/{page}")
        assert browser.wait("document.querySelector('main h1')?.textContent"
                            f" === {json.dumps(heading)}"), f"guide {page}"
        assert browser.wait("[...document.images].every(i => i.complete && "
                            "i.naturalWidth > 0)"), f"a picture missing: {page}"
        assert browser.eval("document.querySelectorAll('header a').length "
                            ">= 6"), f"no page links: {page}"
    browser.click("header a.viewer")
    assert browser.wait("!!document.querySelector('#recordings-rows "
                        ".rec-row.demo')"), "Open the viewer did not lead back"


# A recording made from a live page with a pinned pad and a pinned
# property, as a user makes one; returns its file.
def record_with_pins(browser, serve):
    server, url = start_server(serve, RESTART_PIPELINE)
    try:
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('fakesink0')}", timeout=10)
        cards = "document.querySelectorAll('.pin-card').length"
        pad = (f"{element_selector('fakesink0')}"
               "?.querySelector('.pad[data-port]')")
        for _ in range(5):
            browser.try_click_point(pad)
            if browser.wait(f"{cards} === 1", timeout=3):
                break
        assert browser.eval(f"{cards} === 1"), "could not pin the pad"
        sink = browser.eval(f"{element_selector('fakesink0')}?.dataset.id")
        rows = "[...document.querySelectorAll('#details table.props tr')]"
        stats = f"{rows}.find(r => r.cells[1]?.textContent === 'stats')"
        assert browser.click_until(f'#graph .node[data-id="{sink}"] > rect.box',
                                   f"!!{stats}", tries=5), "no properties"
        browser.eval(f"{stats}.querySelector('.pin-prop').click()")
        assert browser.wait(f"{cards} === 2"), "could not pin the property"
        close_details(browser)
        open_panel(browser, "recordings")
        assert browser.wait("!document.getElementById('record').disabled")
        before = set(os.listdir(RECORDINGS))
        browser.click("#record")
        time.sleep(3)
        browser.click("#record")
        assert browser.wait("!document.querySelector("
                            "'#recordings-counter .count')"), "did not stop"
        close_panel(browser, "recordings")
        # Unpinned again, so later checks start without them.
        for _ in range(2):
            browser.eval("document.querySelector('.pin-card .pin-close')"
                         ".click()")
        assert browser.wait(f"{cards} === 0")
    finally:
        server.terminate()
        server.wait()
    made = [n for n in set(os.listdir(RECORDINGS)) - before
            if n.endswith(".jsonl")]
    assert len(made) == 1, f"recordings made: {made}"
    return os.path.join(RECORDINGS, made[0])


# The published site: the page with no pipeline-monitor server behind it,
# served as static files with the site's <meta> line and demo recordings.
def record_briefly(serve):
    """A program with record=on, stopped once its pipeline is built (a slow
    machine takes longer) and 2 s more: a recording with its pipeline."""
    server, url = start_server(serve, RESTART_PIPELINE, extra="record=on")
    base = url.split("#")[0].split("?")[0]
    for _ in range(60):
        try:
            with urllib.request.urlopen(base + "api/graph", timeout=2) as r:
                if json.load(r)["pipelines"]:
                    break
        except OSError:
            pass
        time.sleep(0.5)
    time.sleep(2)
    server.terminate()
    server.wait()


def check_site(browser, serve):
    # The site's visit counter is not loaded here: no visits from tests.
    browser.call("Network.setBlockedURLs", urls=["*gc.zgo.at*"])
    record_briefly(serve)
    recorded = max((os.path.join(RECORDINGS, n) for n in os.listdir(RECORDINGS)
                    if n.endswith(".jsonl")), key=os.path.getmtime)
    pinned = record_with_pins(browser, serve)

    # Built as the published site is (packaging/build-site.py), served
    # under /pipeline-monitor/ as it will be. The first demo is a real
    # recording made with 0.10.0 (format version 1): every later version
    # must still show it.
    here = os.path.dirname(os.path.abspath(__file__))
    site = tempfile.mkdtemp(prefix="pm-site-")
    demos = os.path.join(site, "demo-sources")
    os.makedirs(demos)
    shutil.copy(os.path.join(here, "data", "recording-0.10.0.jsonl"),
                os.path.join(demos, "example.jsonl"))
    shutil.copy(pinned, os.path.join(demos, "pins.jsonl"))
    with open(os.path.join(demos, "demos.json"), "w", encoding="utf-8") as f:
        json.dump([{"title": "Example pipeline", "file": "example.jsonl"},
                   {"title": "Pinned", "file": "pins.jsonl"}], f)
    built = subprocess.run([sys.executable, os.path.join(
        here, "..", "packaging", "build-site.py"),
        os.path.join(site, "pipeline-monitor"), "--demos", demos],
        capture_output=True, text=True)
    assert built.returncode == 0, f"build-site.py failed: {built.stderr}"
    guide = os.path.isdir(os.path.join(site, "pipeline-monitor", "guide"))
    shutil.copy(recorded, os.path.join(site, "shared.jsonl"))
    # For search engines and link previews: tags on the viewer, the sitemap
    # (the guide's pages too, when built), llms.txt and the preview image.
    out = os.path.join(site, "pipeline-monitor")
    with open(os.path.join(out, "index.html"), encoding="utf-8") as f:
        head = f.read().split("</head>")[0]
    for tag in ('<meta name="description" content="A GStreamer tracer',
                '<link rel="canonical" href="https://imaginarybit.com/'
                'pipeline-monitor/">',
                '<meta property="og:image" content="https://imaginarybit.com/'
                'pipeline-monitor/social.png">',
                "<title>pipeline-monitor: see a running GStreamer pipeline "
                "live</title>"):
        assert tag in head, f"the site's viewer has no {tag}"
    assert os.path.getsize(os.path.join(out, "social.png")) > 10000
    with open(os.path.join(out, "sitemap.xml"), encoding="utf-8") as f:
        sitemap = f.read()
    assert "<loc>https://imaginarybit.com/pipeline-monitor/</loc>" in sitemap
    assert ("guide/tour.html</loc>" in sitemap) == guide, sitemap
    assert ("guide/tee-without-queues.html</loc>" in sitemap) == guide
    if guide:
        # A problem page: in the guide's menu as "Problems", listed there,
        # with a link that opens its demo recording.
        with open(os.path.join(out, "guide", "problems.html"),
                  encoding="utf-8") as f:
            listing = f.read()
        assert 'href="tee-without-queues.html"' in listing, listing
        with open(os.path.join(out, "guide", "tee-without-queues.html"),
                  encoding="utf-8") as f:
            page = f.read()
        assert 'aria-current="page">Problems</a>' in page
        assert 'href="../#file=demos/tee-without-queues.jsonl"' in page
    with open(os.path.join(out, "llms.txt"), encoding="utf-8") as f:
        assert f.readline() == "# pipeline-monitor\n"
    # Visits counted, without cookies, and said so in the About box.
    assert "imaginarybit.goatcounter.com/count" in head, "no visit counter"
    with open(os.path.join(out, "index.html"), encoding="utf-8") as f:
        assert "counted without cookies (GoatCounter)" in \
            f.read().split('id="about"')[1].split("</div>")[1], \
            "no privacy note in the About box"
    if guide:
        with open(os.path.join(out, "guide", "tour.html"),
                  encoding="utf-8") as f:
            page = f.read()
        # Counted there too; the note is on the main page only.
        assert "goatcounter" in page and "without cookies" not in page
    # The package's own page stays as it is: no site tags, no counter.
    with open(os.path.join(here, "..", "web", "index.html"),
              encoding="utf-8") as f:
        packaged = f.read()
    assert "og:image" not in packaged, "site tags in the package's page"
    assert "goatcounter" not in packaged, "a visit counter in the package"

    handler = functools.partial(http.server.SimpleHTTPRequestHandler,
                                directory=site)
    handler.log_message = lambda *args: None
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{httpd.server_address[1]}"
    banner = "document.getElementById('viewing')"
    error = "document.getElementById('recordings-error')"
    demo = ("document.querySelector('#recordings-rows .rec-row.demo')")
    pins_demo = ("[...document.querySelectorAll('#recordings-rows "
                 ".rec-row.demo')].find(r => r.textContent.includes("
                 "'Pinned'))")
    try:
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/")
        # The welcome: what this is, a card per demo, the ways on; no list
        # and no graph toolbar over it.
        welcome = "document.getElementById('welcome')"
        cards = "document.querySelectorAll('.welcome-demo')"
        assert browser.wait(f"!{welcome}.hidden && {cards}.length === 2"), \
            "no welcome with the demos"
        assert browser.eval(f"[...{cards}].map(c => c.querySelector('h2')"
                            ".textContent).join('|') === "
                            "'Example pipeline|Pinned'")
        assert browser.eval("document.getElementById('recordings-panel')"
                            ".hidden && !document.querySelector('.toolbar')"
                            ".offsetParent"), "the list or toolbar over it"
        assert browser.eval(f"[...{welcome}.querySelectorAll('a.button')]"
                            ".map(a => a.getAttribute('href')).join(' ') === "
                            "'guide/ https://github.com/imgbit/"
                            "pipeline-monitor/releases/latest https://github"
                            ".com/imgbit/pipeline-monitor/discussions'")
        assert browser.eval("document.getElementById('connection')"
                            ".textContent === 'viewer'")
        assert browser.wait(f"!!{demo}"), "no demo recording listed"
        assert browser.eval("document.querySelector('.rec-offline')"
                            ".textContent.includes('never uploaded')")
        # Open, with the mouse: shown here, marked, no server needed.
        browser.click_point(f"{cards}[0].querySelector('button')")
        # Its pipeline was built after the start: it opens there, empty,
        # with the way to the pipeline.
        go = ("[...document.querySelectorAll('#empty-moment button')].find("
              "b => b.textContent === 'Go to the first pipeline')")
        assert browser.wait(f"!{banner}.hidden && !!{go} && "
                            f"{demo}.classList.contains('shown')"), \
            "the 0.10.0 recording did not open at its start"
        # A demo's bar says what it is, not the program and the date.
        assert browser.eval("document.getElementById('viewing-text')"
                            ".textContent === 'Example pipeline'"), \
            "the demo's title is not in the bar"
        assert browser.wait("!document.getElementById('playback').hidden && "
                            "/^0:00\\.000 \\/ 0:0[0-9]\\.[0-9]{3}$/.test("
                            "document.getElementById('play-time')"
                            ".textContent)"), \
            "no playback for the 0.10.0 recording"
        browser.eval(f"{go}.click()")
        assert browser.wait(f"!!{element_selector('q-r')}"), \
            "Go to the first pipeline did not show it"
        # A recording's state is just its state, not "last known".
        state = "document.getElementById('pipeline-state').textContent"
        assert browser.wait(f"!!{state} && !{state}.includes('last known')"), \
            "a recording's state says 'last known'"
        # Removed before the end: both ends are empty.
        for end in (0, 1000):
            move_slider(browser, end)
            assert browser.wait(f"!{element_selector('q-r')} && "
                                "!document.getElementById('empty-moment')"
                                ".hidden"), \
                f"slider at {end}: not an empty moment"
        move_slider(browser, 500)
        assert browser.wait(f"!!{element_selector('q-r')}"), \
            "no pipeline in the middle of the 0.10.0 recording"
        # The row: one title, a Download button, marked by its colour.
        assert browser.eval(f"{demo}.querySelector('.rec-title')"
                            ".textContent === 'Example pipeline'")
        assert browser.eval(f"{demo}.querySelector('.rec-download')"
                            ".tagName === 'BUTTON'"), "Download is not a button"
        assert browser.eval(f"{demo}.getAttribute('aria-current') === 'true'"
                            f" && !{demo}.textContent.includes('shown')")
        node = browser.eval(f"{element_selector('q-r')}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{node}"] > rect.box',
            "[...document.querySelectorAll('#details table.props tr')]"
            ".some(r => r.cells[1]?.textContent === 'max-size-buffers')",
            tries=5), "no recorded properties from the 0.10.0 recording"
        close_details(browser)
        # A recording's pads cannot be pinned: the tooltip does not offer it.
        tip = "document.querySelector('.tooltip')"
        browser.hover(f"{element_selector('q-r')}?.querySelector("
                      "'.pad[data-port]')")
        assert browser.wait(f"!{tip}.hidden && "
                            f"{tip}.textContent.includes('q-r:')"), \
            "no pad tooltip in a recording"
        assert browser.eval(f"!{tip}.textContent.includes('pin')"), \
            "a recording's pad tooltip offers pinning"
        # A panel open when the recording is closed goes with it: no
        # problems, log or performance left from it over the welcome.
        open_panel(browser, "performance")
        browser.click("#viewing-close")
        assert browser.wait(f"{banner}.hidden && !{welcome}.hidden"), \
            "the welcome not back after Close"
        assert browser.wait("[...document.querySelectorAll('.log-panel')]"
                            ".every(p => p.hidden)"), \
            "a panel stayed open after the recording was closed"
        # Open your own recording…: a recording opens at once; a file that
        # is not one is refused in the list, opened to say so.
        browser.set_file("#welcome-file", recorded)
        assert browser.wait(f"!{banner}.hidden && {welcome}.hidden"), \
            "the welcome's own file did not open"
        browser.click("#viewing-close")
        assert browser.wait(f"!{welcome}.hidden")
        not_one = os.path.join(site, "not-one.jsonl")
        with open(not_one, "w") as f:
            f.write("hello\n")
        browser.set_file("#welcome-file", not_one)
        assert browser.wait("!document.getElementById('recordings-panel')"
                            f".hidden && {error}.textContent.includes("
                            "'not a recording')"), \
            "the welcome's wrong file was not reported"
        assert browser.eval(f"{banner}.hidden")
        close_panel(browser, "recordings")
        # The page's pins when it recorded: read-only cards, their values
        # following the slider (blank before the first recorded values).
        cards = "document.querySelectorAll('.pin-card')"
        open_panel(browser, "recordings")
        browser.click_point(f"{pins_demo}.querySelector('.rec-open')")
        assert browser.wait(f"!{banner}.hidden && {cards}.length === 2"), \
            "no pin cards in a recording made with pins"
        seek = ("(s => {{ s.value = {}; s.dispatchEvent(new Event('input'));"
                " }})(document.getElementById('seek'))")
        browser.eval(seek.format(1000))
        assert browser.wait(f"/^[1-9]/.test({pin_row('buffers/s')}) && "
                            f"/^[0-9]+/.test({pin_row('rendered')})"), \
            "a recording's pin cards have no values"
        browser.eval(seek.format(0))
        pad_card = ("[...document.querySelectorAll('.pin-card')].find(c => "
                    "c.querySelector('.pin-title').textContent.includes(':'))")
        assert browser.wait(f"{pad_card}.querySelector(':scope > .pin-rows').hidden && "
                            f"{pad_card}.textContent.includes('waiting')"), \
            "a pad card shows values before the first were recorded"
        assert browser.eval("!document.querySelector('.pin-card .pin-from')"
                            "?.offsetParent"), "path measuring in a recording"
        # A recording's cards fold but are not removed: they could not be
        # pinned again there.
        assert browser.eval("![...document.querySelectorAll('.pin-card "
                            ".pin-close, .pin-card .pin-prop-close')].some("
                            "b => b.offsetParent) && !!document.querySelector("
                            "'.pin-card .pin-fold')?.offsetParent"), \
            "a recording's card or property can be removed, or not folded"
        browser.click("#viewing-close")
        assert browser.wait(f"{banner}.hidden && {cards}.length === 0"), \
            "pin cards stayed after Close"
        # Added files work as anywhere else.
        browser.set_file("#file-input", recorded)
        open_added(browser, os.path.basename(recorded))
        assert browser.wait(f"!{banner}.hidden"), "an added file did not open"
        browser.click("#viewing-close")
        assert browser.eval(f"{added_row(os.path.basename(recorded))}"
                            ".querySelector('.rec-remove').title === 'Remove "
                            "from the list (the file stays on your computer)'"), \
            "a file from this computer: wrong Remove tooltip"
        assert browser.wait(KINDS_ALIGNED), "the kind column does not line up"

        # Several files at once: the recordings added in the chosen order
        # (the first on top), the others named in one message.
        with open(recorded, encoding="utf-8") as f:
            text = f.read()
        several = []
        for name, content in (("several-a.jsonl", text),
                              ("several-b.jsonl", text),
                              ("several-c.txt", "not a recording\n")):
            several.append(os.path.join(site, name))
            with open(several[-1], "w", encoding="utf-8") as f:
                f.write(content)
        browser.eval(f"{error}.hidden = true")
        browser.set_file("#file-input", several)
        assert browser.wait(f"!!{added_row('several-a.jsonl')} && "
                            f"!!{added_row('several-b.jsonl')}"), \
            "not every recording chosen together was added"
        assert browser.eval(
            "(r => r.indexOf('several-a.jsonl') < r.indexOf('several-b.jsonl'))"
            "([...document.querySelectorAll('#recordings-rows .rec-row.added')]"
            ".map(x => x.dataset.file))"), "not in the chosen order"
        assert browser.wait(f"!{error}.hidden && {error}.textContent === "
                            "'Not recordings this page can open: "
                            "several-c.txt.'"), \
            "the file that is not a recording was not named"
        # Dropped together: both added.
        browser.eval("(() => { const d = new DataTransfer(); "
                     f"for (const n of ['drop-a.jsonl', 'drop-b.jsonl']) "
                     f"d.items.add(new File([{json.dumps(text)}], n)); "
                     "window.dispatchEvent(new DragEvent('drop', "
                     "{dataTransfer: d, cancelable: true})); })()")
        assert browser.wait(f"!!{added_row('drop-a.jsonl')} && "
                            f"!!{added_row('drop-b.jsonl')}"), \
            "not every dropped file was added"

        # A link to a recording: added and shown.
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/#file="
                     + urllib.parse.quote(f"{base}/shared.jsonl", safe=""))
        assert browser.wait(f"!{banner}.hidden && "
                            f"!!{added_row('shared.jsonl')}"), \
            "a recording from a link did not open"
        assert browser.eval(f"{added_row('shared.jsonl')}"
                            ".querySelector('.rec-remove').title === "
                            "'Remove from the list'"), \
            "a file from a link says it stays on your computer"
        # The recordings shown in the videos: on the site by a link, not in
        # the demo list.
        for name in sorted(os.listdir(os.path.join(here, "..", "site",
                                                   "episodes"))):
            browser.call("Page.navigate", url="about:blank")
            browser.call("Page.navigate", url=f"{base}/pipeline-monitor/"
                         "#file=" + urllib.parse.quote(
                             f"{base}/pipeline-monitor/episodes/{name}",
                             safe=""))
            assert browser.wait(f"!{banner}.hidden && "
                                f"!!{added_row(name)}"), \
                f"the episode recording {name} did not open from its link"
            assert browser.eval(f"![...document.querySelectorAll('.rec-row."
                                f"demo')].some(r => r.textContent.includes("
                                f"{json.dumps(name)}))"), \
                f"the episode recording {name} is in the demo list"
        # A GStreamer .dot from a link: opened like a snapshot.
        shutil.copy(os.path.join(DOT_DIR, "tee.all.dot"),
                    os.path.join(site, "pipeline-monitor", "graph.dot"))
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/#file="
                     "graph.dot")
        assert browser.wait(f"!{banner}.hidden && document.getElementById("
                            "'viewing-text').textContent.startsWith("
                            "'graph.dot') && !!" + element_selector("t")), \
            "a .dot from a link did not open"
        # A link that cannot be read: said so.
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/#file="
                     + urllib.parse.quote(f"{base}/missing.jsonl", safe=""))
        assert browser.wait(f"!{error}.hidden && "
                            f"{error}.textContent.includes('drop it')"), \
            "an unreadable link said nothing"
        assert browser.eval(f"{banner}.hidden")

        # Damaged recordings: each opens (and plays) or is reported; the
        # page never fails and stays usable.
        fixture = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                               "data", "recording-0.10.0.jsonl")
        with open(fixture, encoding="utf-8") as f:
            good = f.read()
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/")
        assert browser.wait(f"!!{demo}")
        for n, text in enumerate(damaged_recordings(good, 40)):
            name = f"damaged-{n}.jsonl"
            browser.eval(f"{error}.hidden = true")
            browser.eval("(() => { const d = new DataTransfer(); "
                         f"d.items.add(new File([{json.dumps(text)}], "
                         f"{json.dumps(name)})); window.dispatchEvent("
                         "new DragEvent('drop', {dataTransfer: d, "
                         "cancelable: true})); })()")
            assert browser.wait(f"!!{added_row(name)} || !{error}.hidden"), \
                f"{name}: neither added nor refused"
            if browser.eval(f"!{added_row(name)}"):
                continue
            open_panel(browser, "recordings")
            browser.click_point(f"{added_row(name)}.querySelector('.rec-open')")
            assert browser.wait(f"!{banner}.hidden || !{error}.hidden"), \
                f"{name}: neither shown nor reported"
            for at in (0, 500, 1000):
                if browser.eval(f"{banner}.hidden"):
                    break
                browser.eval(seek.format(at))
            if not browser.eval(f"{banner}.hidden"):
                browser.click("#viewing-close")
            assert not browser.errors, \
                f"{name}: errors in the page: {browser.errors}\n{text[:2000]}"
        # Performance data of the wrong kind: the panel and the legend
        # show what they can and never fail.
        with open(recorded, encoding="utf-8") as f:
            lines = f.read().splitlines()
        assert any('"type":"performance"' in l for l in lines), \
            "no performance data recorded"
        odd = {"threads": [{}, "x", 5, [1, None, {"os": "x"}], None],
               "process": ["x", [], {"cpu": "x", "memory": {}}],
               "cores": ["x", -1]}
        n = 0
        for key, values in odd.items():
            for value in values:
                out = []
                for line in lines:
                    m = json.loads(line)
                    if m.get("type") == "performance":
                        m[key] = value
                    out.append(json.dumps(m))
                name = f"odd-performance-{n}.jsonl"
                n += 1
                browser.eval(f"{error}.hidden = true")
                browser.eval("(() => { const d = new DataTransfer(); "
                             f"d.items.add(new File([{json.dumps(chr(10).join(out))}],"
                             f" {json.dumps(name)})); window.dispatchEvent("
                             "new DragEvent('drop', {dataTransfer: d, "
                             "cancelable: true})); })()")
                assert browser.wait(f"!!{added_row(name)}"), f"{name}: refused"
                open_panel(browser, "recordings")
                browser.click_point(f"{added_row(name)}.querySelector("
                                    "'.rec-open')")
                assert browser.wait(f"!{banner}.hidden"), f"{name}: not shown"
                open_panel(browser, "performance")
                if browser.eval("document.getElementById('threads')"
                                ".getAttribute('aria-pressed') !== 'true'"):
                    browser.click("#threads")
                browser.eval("document.querySelector('#performance-body "
                             ".perf-toggle')?.click()")
                browser.eval(seek.format(1000))
                body = ("document.getElementById('performance-body')"
                        ".innerText")
                assert browser.wait(f"{body}.includes('Threads') && "
                                    f"!{body}.includes('NaN')"), \
                    f"{name} ({key}={value!r}): the panel shows " + \
                    repr(browser.eval(body))
                browser.click("#viewing-close")
                assert not browser.errors, \
                    f"{name} ({key}={value!r}): errors in the page: " \
                    f"{browser.errors}"
        # Still usable: the good recording opens (its row is below the 40
        # added ones: scrolled to first).
        open_panel(browser, "recordings")
        browser.eval(f"{demo}.scrollIntoView({{block: 'center'}})")
        browser.click_point(f"{demo}.querySelector('.rec-open')")
        assert browser.wait(f"!{banner}.hidden"), \
            "the page did not recover from damaged recordings"
        browser.eval("document.querySelector('#empty-moment:not([hidden]) "
                     "button')?.click()")
        assert browser.wait(f"!!{element_selector('q-r')}"), \
            "no pipeline after the damaged recordings"
        browser.click("#viewing-close")

        check_site_links(browser, base, recorded, pinned)

        # The guide (built where the markdown package is installed): linked
        # from the site's viewer, its pages and pictures there, and a way
        # back.
        if guide:
            check_guide(browser, f"{base}/pipeline-monitor/")

        # The site never tries to connect to a server.
        assert browser.eval("(window.socketLog || []).length === 0"), \
            f"the site tried to connect: {browser.history()}"
        assert not browser.errors, f"errors in the page: {browser.errors}"
    finally:
        httpd.shutdown()
        httpd.server_close()
        shutil.rmtree(site)
        os.remove(recorded)
        os.remove(pinned)


# Recordings from other sites (#file=URL): from one that lets other pages
# read its files, also compressed (.gz), opened and shared (its link, to the
# published viewer); from one that does not, a clear error. A file from
# this computer shared by where it was put: refused where pages cannot read
# it, or where another recording is; its link once it is the same one. A
# .gz file added: opened.
def check_site_links(browser, base, recorded, pinned):
    import gzip

    class Open(http.server.SimpleHTTPRequestHandler):
        def end_headers(self):
            self.send_header("Access-Control-Allow-Origin", "*")
            super().end_headers()

        def log_message(self, *args):
            pass

    folders = {name: tempfile.mkdtemp(prefix=f"pm-{name}-")
               for name in ("open", "closed")}
    servers = []
    for name, handler in (("open", Open),
                          ("closed", http.server.SimpleHTTPRequestHandler)):
        shutil.copy(recorded, os.path.join(folders[name], "run.jsonl"))
        shutil.copy(pinned, os.path.join(folders[name], "pinned.jsonl"))
        with open(recorded, "rb") as f, gzip.open(
                os.path.join(folders[name], "run.jsonl.gz"), "wb") as g:
            g.write(f.read())
        h = functools.partial(handler, directory=folders[name])
        httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), h)
        httpd.RequestHandlerClass.log_message = lambda *args: None
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        servers.append(httpd)
    there = {name: f"http://127.0.0.1:{s.server_address[1]}"
             for name, s in zip(("open", "closed"), servers)}
    banner = "document.getElementById('viewing')"
    error = "document.getElementById('recordings-error')"

    def row(name):
        return ("document.querySelector('#recordings-rows .rec-row.added"
                f"[data-file=\"{name}\"]')")

    def share_area():
        return "document.querySelector('#recordings-rows .rec-share')"

    # In view, then clicked (the list scrolls).
    def press(button):
        assert browser.wait(f"!!{button} && !{button}.disabled"), button
        browser.eval(f"(b => {{ b.scrollIntoView({{block: 'center'}}); "
                     f"b.click(); }})({button})")
    try:
        # Compressed, from a site that lets pages read it: opened, listed
        # by its name inside.
        url = f"{there['open']}/run.jsonl.gz"
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/#file="
                     f"{urllib.parse.quote(url, safe='')}")
        assert browser.wait(f"!{banner}.hidden && !!{row('run.jsonl')}"), \
            browser.eval(f"{error}.textContent")
        browser.click("#viewing-close")
        open_panel(browser, "recordings")
        # Its Share: the published viewer's link to it.
        press(f"{row('run.jsonl')}.querySelector('.rec-share-button')")
        assert browser.wait(f"{share_area()}?.querySelector("
                            "'.rec-share-link')?.value === "
                            f"{json.dumps('https://imaginarybit.com/pipeline-monitor/#file=' + urllib.parse.quote(url, safe=''))}"), \
            browser.eval(f"{share_area()}?.outerHTML")
        # From a site that does not: said so.
        browser.call("Page.navigate", url=f"{base}/pipeline-monitor/#file="
                     f"{urllib.parse.quote(there['closed'] + '/run.jsonl', safe='')}")
        assert browser.wait(f"{error}.textContent.includes('does not let "
                            "other pages read it')"), \
            browser.eval(f"{error}.textContent")

        # A file from this computer: where it was put, checked.
        browser.set_file("#file-input", pinned)
        name = os.path.basename(pinned)
        assert browser.wait(f"!!{row(name)}")
        browser.click("#viewing-close")
        open_panel(browser, "recordings")
        press(f"{row(name)}.querySelector('.rec-share-button')")
        assert browser.wait(f"!!{share_area()}?.querySelector("
                            "'.rec-share-where')")

        def where(link):
            browser.eval(f"(i => {{ i.value = {json.dumps(link)}; i.dispatch"
                         "Event(new Event('input')); })(" + share_area() +
                         ".querySelector('.rec-share-where'))")
            press(f"{share_area()}.querySelector('.rec-share-check')")
        where(f"{there['closed']}/pinned.jsonl")
        assert browser.wait(f"{share_area()}?.textContent.includes('does "
                            "not let other pages read it')"), \
            browser.eval(f"{share_area()}?.textContent")
        where(f"{there['open']}/run.jsonl")
        assert browser.wait(f"{share_area()}?.textContent.includes("
                            "'another recording')"), \
            browser.eval(f"{share_area()}?.textContent")
        where(f"{there['open']}/pinned.jsonl")
        link = ("https://imaginarybit.com/pipeline-monitor/#file=" +
                urllib.parse.quote(f"{there['open']}/pinned.jsonl", safe=""))
        assert browser.wait(f"{share_area()}?.querySelector("
                            f"'.rec-share-link')?.value === {json.dumps(link)}"), \
            browser.eval(f"{share_area()}?.textContent")

        # A compressed file added: listed by the name inside, opened.
        rows = ("document.querySelectorAll('#recordings-rows .rec-row.added"
                "[data-file=\"run.jsonl\"]').length")
        before = browser.eval(rows)
        browser.set_file("#file-input", os.path.join(folders["open"],
                                                     "run.jsonl.gz"))
        assert browser.wait(f"{rows} === {before + 1}"), \
            browser.eval(f"{error}.textContent")
        if not browser.eval(f"!{banner}.hidden"):
            press("document.querySelector('#recordings-rows .rec-row.added"
                  "[data-file=\"run.jsonl\"] .rec-open')")
        assert browser.wait(f"!{banner}.hidden"), \
            browser.eval(f"{error}.textContent")
        browser.click("#viewing-close")
    finally:
        for s in servers:
            s.shutdown()
            s.server_close()
        for f in folders.values():
            shutil.rmtree(f)


# The pipeline-monitor command: recordings without a program.
def check_command(browser, serve, tool):
    record_briefly(serve)
    # This recording, by name: other tests may record into the same folder
    # meanwhile. (On Windows the program is serve.exe: "serve_exe".)
    own = max((f for f in os.listdir(RECORDINGS)
               if re.fullmatch(r"pipeline-monitor-serve(_exe)?-[0-9-]+\.jsonl",
                               f)),
              key=lambda f: os.path.getmtime(os.path.join(RECORDINGS, f)))

    def run(*args):
        proc = subprocess.Popen([tool, "--no-browser", "--port", "0",
                                 "--recordings", RECORDINGS, *args],
                                stdout=subprocess.PIPE, text=True)
        line = proc.stdout.readline()
        m = re.match(r"pipeline-monitor: (http://\S+)", line)
        assert m, f"no address from the command: {line!r}"
        return proc, m.group(1)

    def fails(code, *args):
        done = subprocess.run([tool, *args], capture_output=True, text=True,
                              timeout=10)
        assert done.returncode == code, f"{args}: exit {done.returncode}"

    out = subprocess.run([tool, "--version"], capture_output=True, text=True,
                         timeout=10).stdout
    assert re.match(r"pipeline-monitor \d+\.\d+", out), out
    fails(2, "--port")
    fails(2, "play")
    fails(2, "open", "a", "b")
    fails(1, "open", os.path.join(RECORDINGS, "missing.jsonl"))

    status = "document.getElementById('connection')"
    banner = "document.getElementById('viewing')"
    rows = "document.querySelectorAll('#recordings-rows .rec-row')"
    tool_proc, url = run()
    try:
        # Without "#viewer" the page finds out and shows the viewer.
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=url.split("#")[0])
        assert browser.wait(f"{status}.textContent === 'viewer' && "
                            "location.hash === '#viewer'", timeout=10), \
            "the command's page is not a viewer"
        row = f"[...{rows}].find(r => r.dataset.name === {json.dumps(own)})"
        assert browser.wait(f"!!{row}"), "this recording is not listed"
        path = os.path.join(RECORDINGS, own)
        browser.eval(f"{row}.querySelector('.rec-open').click()")
        assert browser.wait(f"!{banner}.hidden"), \
            "recording not opened in the command's viewer"
        # It may start before its pipeline: go there, once the button shows.
        assert browser.wait("(document.querySelector('#empty-moment:not("
                            "[hidden]) button')?.click(), "
                            f"!!{element_selector('q-r')})", timeout=25), \
            "no pipeline in the command's viewer"

        # Delete, with the mouse (a second click within 3 s).
        browser.click("#viewing-close")
        assert browser.wait(f"{banner}.hidden")
        spare = os.path.join(RECORDINGS, os.path.basename(path).replace(
            ".jsonl", "-copy.jsonl"))
        shutil.copy(path, spare)
        browser.call("Page.reload")
        delete = (f"[...{rows}].find(r => r.dataset.name === "
                  f"{json.dumps(os.path.basename(spare))})"
                  "?.querySelector('.rec-delete')")
        assert browser.wait(f"{delete} && !{delete}.disabled"), \
            "no Delete for the copy"
        browser.click_point(delete)
        assert browser.wait(f"{delete}?.textContent === 'Delete?'")
        browser.click_point(delete)
        assert browser.wait(f"!{delete}"), "Delete did not remove the row"
        assert not os.path.exists(spare), "Delete did not remove the file"
    finally:
        tool_proc.terminate()
        tool_proc.wait()
    # Without the command the list's buttons are off.
    assert browser.wait(f"[...{rows}].every(r => [...r.querySelectorAll("
                        "'button')].every(b => b.disabled))", timeout=10), \
        "the list's buttons still work without the command"
    # And they look it: dimmed, no pointer, no hover colour.
    delete = f"{rows}[0].querySelector('.rec-delete')"
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", **dict(zip(
        ("x", "y"), browser.eval(f"(r => [r.x + r.width / 2, r.y + "
                                 f"r.height / 2])({delete}"
                                 ".getBoundingClientRect())"))))
    assert browser.eval(
        f"(s => Number(s.opacity) < 1 && s.cursor === 'default' && "
        f"s.borderTopColor === getComputedStyle(document.getElementById("
        f"'add-file')).borderTopColor)(getComputedStyle({delete}))"), \
        "a disabled button does not look disabled"

    tool_proc, url = run("open", path)
    try:
        assert url.endswith("#viewer=opened")
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!{banner}.hidden", timeout=10), \
            "open FILE did not show it"
        browser.eval("document.querySelector('#empty-moment:not([hidden]) "
                     "button')?.click()")
        assert browser.wait(f"!!{element_selector('q-r')}"), \
            "no pipeline in the file opened by the command"
    finally:
        tool_proc.terminate()
        tool_proc.wait()
    # A GStreamer .dot, shown by its name.
    tool_proc, url = run("open", os.path.join(DOT_DIR, "tee.all.dot"))
    try:
        browser.call("Page.navigate", url="about:blank")
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!{banner}.hidden && document.getElementById("
                            "'viewing-text').textContent.startsWith("
                            "'tee.all.dot')", timeout=10), \
            "open FILE.dot did not show it"
        assert browser.wait(f"!!{element_selector('t')}"), "no tee"
    finally:
        tool_proc.terminate()
        tool_proc.wait()
    os.remove(path)
    assert not browser.errors, f"errors in the page: {browser.errors}"


# Measurements are kept by element path: they come back with a new run,
# also when turned on while no program is connected.
RESTART_PIPELINE = ("audiotestsrc is-live=true ! queue name=q-r ! "
                    "identity name=i-r ! fakesink sync=true")


# A pinned pad's values belong to the program that sent them: after the
# program ends and another starts on the same address, the card waits for
# data instead of showing the old values.
def check_pins_restart(browser, serve):
    port = free_port()
    card = "document.querySelector('.pin-card')"
    server, url = start_server(serve, RESTART_PIPELINE, port=port)
    programs = [server]
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('q-r')}", timeout=10)
        pad = browser.eval(pad_id_expression("q-r", "src"))
        assert browser.click_until(f'#graph [data-port="p{pad}"]',
                                   f"!!{card}"), "could not pin q-r:src"
        assert browser.wait(f"/buffers\\/s/.test({card}.innerText)")
        server.kill()
        server.wait()
        server, url = start_server(serve, "videotestsrc is-live=true ! "
                                   "fakesink name=other", port=port)
        programs.append(server)
        assert browser.wait("document.getElementById('connection')"
                            ".textContent === 'connected'", timeout=15), \
            "page did not reconnect"
        assert browser.wait(f"!!{element_selector('other')}", timeout=10)
        text = browser.eval(f"{card}.innerText")
        assert "waiting for data" in text and "last values" not in text, text
        browser.eval(f"{card}.querySelector('.pin-close').click()")
    finally:
        for p in programs:
            p.terminate()
            p.wait()


def check_measure_restart(browser, serve):
    port = free_port()
    section = "document.querySelector('#details .latency-section')"
    measured = f"/[0-9.]+ (ns|µs|ms) avg/.test({section}?.textContent)"

    def select(name):
        node = browser.eval(f"{element_selector(name)}?.dataset.id")
        assert browser.click_until(
            f'#graph .node[data-id="{node}"] > rect.box',
            "document.querySelector('#details h2')?.textContent === "
            f"{json.dumps(name)}", tries=5), f"could not select {name}"

    server, url = start_server(serve, RESTART_PIPELINE, port=port)
    programs = [server]
    try:
        browser.call("Page.navigate", url=url)
        assert browser.wait(f"!!{element_selector('q-r')}", timeout=10)
        select("q-r")
        browser.eval(f"{section}.querySelector('.measure-toggle').click()")
        assert browser.wait(measured, timeout=8), "queue not measured"

        # Killed: no goodbye. The last state stays, marked as such.
        server.kill()
        server.wait()
        assert browser.wait("!document.getElementById('lost').hidden"), \
            "no connection-lost banner"
        assert browser.wait("document.getElementById('pipeline-state')"
                            ".textContent.includes('(last known)')")
        assert browser.wait(f"{section}.textContent.includes("
                            "'starts when the program runs')")
        # Turned on while nothing is connected.
        close_details(browser)
        select("i-r")
        browser.eval(f"{section}.querySelector('.measure-toggle').click()")
        assert browser.wait(f"{section}.textContent.includes("
                            "'starts when the program runs')")

        # A new run on the same address: both are measured again, by path.
        server, url = start_server(serve, RESTART_PIPELINE, port=port)
        programs.append(server)
        assert browser.wait("document.getElementById('connection')"
                            ".textContent === 'connected'", timeout=15), \
            "page did not reconnect"
        assert browser.wait("document.getElementById('lost').hidden")
        # The selection is found again by its path, as measurements are.
        assert browser.wait("document.querySelector('#details h2')"
                            "?.textContent === 'i-r'"), \
            "selection not kept across the restart"
        assert browser.wait(measured, timeout=8), "identity not measured " \
            "after the restart"
        close_details(browser)
        select("q-r")
        assert browser.wait(measured, timeout=8), "queue not measured " \
            "after the restart"
        for name in ("q-r", "i-r"):
            close_details(browser)
            select(name)
            browser.eval(f"{section}.querySelector('.measure-toggle')"
                         ".click()")
        assert not browser.errors, f"errors in the page: {browser.errors}"
    except (AssertionError, RuntimeError):
        # Why the page lost its selection: its connection and the programs.
        print(browser.history(), file=sys.stderr)
        for n, proc in enumerate(programs):
            print(f"program {n + 1}: exit {proc.poll()}; last output:",
                  file=sys.stderr)
            for line in proc.lines[-25:]:
                print("  " + line, file=sys.stderr)
        raise
    finally:
        if server.poll() is None:
            server.terminate()
            server.wait()


def pin_row(name):
    return ("[...document.querySelectorAll('.pin-card dt')].find(d => "
            f"d.textContent === {json.dumps(name)})?.nextElementSibling"
            ".textContent")


def watched():
    return ("fetch('/api/pads').then(r => r.json())"
            ".then(j => j.pads.length)")


# Explanations of names and values are the page's own (underlined, on
# hover or a tap); the browser's tooltips are left to controls: buttons,
# fields, a pinned card's title (click or drag) and resize handles.
def assert_no_value_titles(browser):
    found = browser.eval(
        "JSON.stringify([...document.querySelectorAll('[title]')].filter(n "
        "=> n.getAttribute('title') && !n.closest('button, select, input, "
        "a, label, summary, .pin-title, .panel-resize')).map(n => n.tagName "
        "+ '.' + n.className + ': ' + n.getAttribute('title').slice(0, 40)))")
    assert found == "[]", f"browser tooltips on names or values: {found}"


def check_pins(browser):
    cards = "document.querySelectorAll('.pin-card').length"
    card = "document.querySelector('.pin-card')"
    # The page may just have been reloaded.
    assert browser.wait(f"!!{element_selector('videotestsrc0')}")
    src = browser.eval(f"{element_selector('videotestsrc0')}?.dataset.id")
    pad = f'#graph .node[data-id="{src}"] .pad[data-port]'

    assert browser.click_until(pad, f"{cards} === 1"), "click did not pin"
    assert browser.eval(f"{card}.querySelector('.pin-title').textContent") \
        == "videotestsrc0:src"
    assert browser.wait(f"!!document.querySelector('{pad}.pinned')"), \
        "pad not marked as pinned"
    assert browser.wait(f"/^[1-9][0-9.]* ≈ fps$/.test({pin_row('buffers/s')})"), \
        "no live rate"
    assert browser.wait(f"{watched()}.then(n => n === 1)"), "no probe"
    # The pipeline is live: its PTS is how long the test has run.
    assert browser.wait(
        f"/^[0-9]+:[0-9][0-9]:[0-9][0-9]\\.[0-9]{{3}}$/.test({pin_row('PTS')})"), \
        f"PTS: {browser.eval(pin_row('PTS'))}"
    tip = "document.querySelector('.tooltip')"
    assert browser.hover_until(f"document.querySelector('{pad}')",
                               f"!{tip}.hidden && "
                               f"{tip}.textContent.includes('buffers/s')"), \
        "no rate in the tooltip of a pinned pad\n" + browser.history()
    assert_no_value_titles(browser)
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=2, y=2)

    times_tip = "document.getElementById('pipeline-times').dataset.tip"
    assert browser.wait(f"/running time: [0-9]+:[0-9]{{2}}:[0-9]{{2}}\\./"
                        f".test({times_tip})"), browser.eval(times_tip)
    browser.click("#time-unit")
    assert browser.wait(f"{pin_row('duration')}?.endsWith(' ns')"), \
        "time unit did not change"
    # The header's explanation follows the unit too.
    assert browser.wait(f"/running time: [0-9]+ ns/.test({times_tip})"), \
        "the header's times ignore the unit: " + browser.eval(times_tip)
    for _ in range(3):
        browser.click("#time-unit")
    assert browser.wait(f"{pin_row('duration')} === '33.3 ms'"), \
        "time unit did not return to auto"

    # Text selected in the header stays selected while it updates (once it
    # is shown: the CPU comes with the first performance message).
    for node in ("process-perf", "pipeline-times"):
        assert browser.wait(f"!document.getElementById('{node}').hidden")
        browser.eval(f"(d => {{ const r = document.createRange(); "
                     f"r.selectNodeContents(d); const s = getSelection(); "
                     f"s.removeAllRanges(); s.addRange(r); }})("
                     f"document.getElementById('{node}'))")
        time.sleep(1.5)
        assert browser.eval("getSelection().toString().length > 0"), \
            f"an update cleared the selection in {node}"
    browser.eval("getSelection().removeAllRanges()")

    browser.hover(f"{card}.querySelector('.pin-head')")
    assert browser.wait("!!document.querySelector('#graph .pad.highlight')"), \
        "hovering a card did not highlight its pad"

    # A click on the card's title, its pad on screen: the pad flashes and
    # the graph stays.
    before = browser.eval(f"JSON.stringify(document.querySelector('{pad}')"
                          ".getBoundingClientRect())")
    browser.click(".pin-card .pin-title")
    assert browser.wait(f"document.querySelector('{pad}').classList"
                        ".contains('flash')"), "clicking a card did not show "\
        "its pad"
    assert browser.eval(f"JSON.stringify(document.querySelector('{pad}')"
                        ".getBoundingClientRect())") == before, \
        "the graph moved for a pad on screen"

    browser.drag(".pin-card .pin-head", 220, 160)
    assert browser.wait(f"{card}.classList.contains('detached')"), \
        "dragging far did not detach"
    # Down past the bottom of the view: its title row stays in it, the rest
    # may go under (as the graph can).
    browser.drag(".pin-card .pin-head", 0, 3000)
    assert browser.wait(
        f"(c => (l => (h => c.top > l.bottom - c.height && "
        f"h.bottom <= l.bottom + 1)({card}.querySelector('.pin-head')"
        f".getBoundingClientRect()))(document.getElementById('pins')"
        f".getBoundingClientRect()))({card}.getBoundingClientRect())"), \
        "a card cannot go below the view's bottom, or its title went too"
    browser.drag(".pin-card .pin-head", 0, -400)
    # A bottom panel made higher or lower does not move it.
    open_panel(browser, "charts")
    top = browser.eval(f"{card}.getBoundingClientRect().top")
    for dy in (-150, 250):
        browser.drag("#charts-panel .panel-resize", 0, dy)
        time.sleep(0.5)
        assert browser.eval(f"{card}.getBoundingClientRect().top") == top, \
            "the card moved with the panel's edge"
    close_panel(browser, "charts")
    # Its pad off screen (zoomed in far at a corner), a click on the title
    # brings it to the middle.
    browser.eval("(s => { const r = s.getBoundingClientRect(); "
                 "s.dispatchEvent(new WheelEvent('wheel', {bubbles: true, "
                 "cancelable: true, clientX: r.x + 5, clientY: r.y + 5, "
                 "deltaY: -2000})); })(document.querySelector('#graph svg') ||"
                 " document.getElementById('graph'))")
    off_screen = (f"(p => (g => p.right < g.x || p.x > g.right || "
                  f"p.bottom < g.y || p.y > g.bottom)(document.getElementById("
                  f"'graph').getBoundingClientRect()))(document.querySelector("
                  f"'{pad}').getBoundingClientRect())")
    assert browser.wait(off_screen), "the graph did not pan away"
    browser.click(".pin-card .pin-title")
    assert browser.wait(
        f"(p => (g => Math.abs(p.x + p.width / 2 - g.x - g.width / 2) < 20 && "
        f"Math.abs(p.y + p.height / 2 - g.y - g.height / 2) < 20)("
        f"document.getElementById('graph').getBoundingClientRect()))("
        f"document.querySelector('{pad}').getBoundingClientRect())"), \
        "clicking a card did not bring its pad back"
    browser.call("Page.reload")
    assert browser.wait(f"{cards} === 1 && "
                        f"{card}.classList.contains('detached')"), \
        "pin not remembered after reload"
    assert browser.wait(f"/^[1-9]/.test({pin_row('buffers/s')})"), \
        "no live values after reload"

    browser.click(".pin-card .pin-anchor")
    assert browser.wait(f"!{card}.classList.contains('detached')"), \
        "anchor did not bring the card back"
    # Anchored again, the card moves when the graph changes.
    assert browser.click_until(".pin-card .pin-fold",
                               f"{card}.classList.contains('folded')"), \
        "no fold"
    assert browser.click_until(".pin-card .pin-fold",
                               f"!{card}.classList.contains('folded')"), \
        "no unfold"
    assert browser.click_until(".pin-card .pin-close", f"{cards} === 0"), \
        "card not removed"
    assert browser.wait(f"{watched()}.then(n => n === 0)"), \
        "probe not removed after unpin"

    # The example adds and removes a branch with "extra-sink" every 2 s.
    extra = f"{element_selector('extra-sink')}?.querySelector('.pad[data-port]')"
    # It can go between seeing it and clicking it: then wait for the next.
    for _ in range(3):
        assert browser.wait(f"!!{extra}", timeout=6), "no extra branch"
        if browser.try_click_point(extra) and \
                browser.wait(f"{cards} === 1", timeout=2):
            break
    assert browser.wait(f"{cards} === 1"), \
        f"could not pin the extra branch\n{browser.history()}"
    assert browser.wait(f"{card}.classList.contains('gone') && !{card}.hidden"
                        " && document.querySelector('.pin-note')"
                        ".textContent.startsWith('pad is gone')",
                        timeout=6), "card did not say the pad is gone"
    assert browser.wait(f"!{card}.classList.contains('gone') && "
                        f"/^[0-9]/.test({pin_row('buffers/s')})", timeout=6), \
        "pin did not follow the pad when it came back"
    # The card moves with the graph; clicking × was checked above.
    browser.eval("document.querySelector('.pin-card .pin-close').click()")
    assert browser.wait(f"{cards} === 0")


def screenshot(browser, url, path):
    browser.call("Emulation.setDeviceMetricsOverride", width=1280, height=720,
                 deviceScaleFactor=2, mobile=False)
    browser.call("Emulation.setEmulatedMedia", features=[
        {"name": "prefers-color-scheme", "value": "light"}])
    browser.call("Page.navigate", url=url)
    assert browser.wait(f"{NODES} > 0")
    time.sleep(1)
    # A recording running: its time and size in the header.
    open_panel(browser, "recordings")
    browser.wait("!document.getElementById('record').disabled")
    browser.click("#record")
    browser.wait("!!document.querySelector('#recordings-counter .count')")
    close_panel(browser, "recordings")
    # "Measure all" on: a latency label under every element.
    browser.click("#measure-all")
    browser.wait("document.querySelectorAll('#graph .latency-text').length "
                 ">= 5", timeout=6)
    # The picture (the display queue's output) and the meter (the speakers'
    # input, where silence is a problem).
    for name, pad in (("display", "src"), ("speakers", "sink")):
        port = browser.eval(pad_id_expression(name, pad))
        cards = "document.querySelectorAll('.pin-card').length"
        n = browser.eval(cards)
        assert browser.click_until(f'#graph [data-port="p{port}"]',
                                   f"{cards} === {n + 1}"), name
    # The graph one step smaller, up and to the left.
    browser.click("#zoom-out")
    for kind, x, y in (("mousePressed", 640, 165), ("mouseMoved", 585, 90),
                       ("mouseMoved", 530, 15), ("mouseReleased", 530, 15)):
        browser.call("Input.dispatchMouseEvent", type=kind, x=x, y=y,
                     button="left", buttons=0 if kind == "mouseReleased"
                     else 1, clickCount=1)
    time.sleep(0.5)
    # The picture's card in the free column on the right.
    x, y = browser.eval("(r => [r.x + 30, r.y + r.height / 2])([...document"
                        ".querySelectorAll('.pin-card')].find(c => c"
                        ".querySelector('.pin-title').textContent === "
                        "'display:src').querySelector('.pin-title')"
                        ".getBoundingClientRect())")
    for i in range(13):
        kind = "mousePressed" if i == 0 else "mouseMoved"
        browser.call("Input.dispatchMouseEvent", type=kind,
                     x=x + (1030 - x) * i / 12, y=y + (70 - y) * i / 12,
                     button="left", buttons=1, clickCount=1)
    browser.call("Input.dispatchMouseEvent", type="mouseReleased", x=1030,
                 y=70, button="left", buttons=0, clickCount=1)
    browser.call("Input.dispatchMouseEvent", type="mouseMoved", x=5, y=700)
    # RR's silence found: its bar has the problem border.
    assert browser.wait("!!document.querySelector('.pin-card "
                        ".meter-bar.vertical.problem-silent')", timeout=15)
    time.sleep(2)
    browser.screenshot(path)


# What the page and the example program show when the first check fails.
def diagnose(browser, server):
    graph = ("fetch('/api/graph').then(r => r.json()).then(g => "
             "JSON.stringify(g.pipelines.map(p => [p.name, p.state, "
             "p.children.length])))")
    print("api/graph pipelines:", browser.eval(graph), file=sys.stderr)
    drawn = browser.wait(f"{NODES} > 0", timeout=20)
    print(f"graph drawn after 20 s more: {drawn}", file=sys.stderr)
    print("api/graph pipelines:", browser.eval(graph), file=sys.stderr)
    print(f"example running: {server.poll() is None}; its last output:",
          file=sys.stderr)
    for line in server.lines[-80:]:
        print("  " + line, file=sys.stderr)


def pad_id_expression(element, pad):
    return ("fetch('/api/graph').then(r => r.json()).then(g => { "
            "let id = null; const v = (e) => { if (e.name === "
            f"{json.dumps(element)}) for (const p of e.pads) if (p.name === "
            f"{json.dumps(pad)}) id = p.id; e.children.forEach(v); }}; "
            "g.pipelines.forEach(v); return id; })")


def main():
    serve = sys.argv[1]
    shot = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == "--screenshot" \
        else None
    # The pipeline-monitor command, if given: "--tool PATH".
    tool = sys.argv[sys.argv.index("--tool") + 1] \
        if "--tool" in sys.argv else None
    # The KLV-decoding test module, if given: "--klv-addon PATH".
    klv_addon = sys.argv[sys.argv.index("--klv-addon") + 1] \
        if "--klv-addon" in sys.argv else None
    chrome = find_chrome()
    if chrome is None:
        print("Chrome not found, skipping")
        return 77

    profile = tempfile.mkdtemp(prefix="pm-ui-test-")
    if shot:
        server, url = start_server(serve, SHOT_PIPELINE,
                                   extra="silence-after=3s")
    else:
        server, url = start_server(serve, PIPELINE, "--warnings", "--flow-log",
                                   debug="2")
    browser = None
    try:
        browser = Browser(chrome, profile)
        if shot:
            screenshot(browser, url, shot)
        else:
            try:
                check(browser, url)
            except AssertionError:
                diagnose(browser, server)
                raise
            check_findings(browser, serve)
            check_ended(browser, serve)
            check_measure_restart(browser, serve)
            check_pins_restart(browser, serve)
            check_recordings(browser, serve)
            check_space(browser, serve)
            check_problem_count(browser, serve)
            check_record_fails(browser, serve)
            if tool:
                check_command(browser, serve, tool)
            check_site(browser, serve)
            check_two_pipelines(browser, serve)
            check_format_finding(browser, serve)
            check_pull_mode(browser, serve)
            check_threads_view(browser, serve)
            check_funnel_threads(browser, serve)
            check_pin_cards_apart(browser, serve)
            check_property_units(browser, serve)
            check_phone(browser, serve)
            check_dot_reading(browser, serve)
            check_audio_meters(browser, serve)
            check_pin_option(browser, serve)
            check_pictures(browser, serve)
            check_metadata(browser, serve)
            if klv_addon:
                check_klv_decoding(browser, serve, klv_addon)
            check_warn_often(browser, serve)
    finally:
        if browser:
            browser.close()
        server.terminate()
        server.wait()
        shutil.rmtree(profile, ignore_errors=True)
        shutil.rmtree(RECORDINGS, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
