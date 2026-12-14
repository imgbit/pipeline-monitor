// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// Charts: values over time, in tabs of a bottom panel. A series is named
// by a key, "kind|path|index|field", and read from the messages the page
// gets (live) or a recording holds (replay); nothing new is asked of the
// program. Only charted series are kept, every point, up to a day.

import { setCounter } from "./dock.js";
import { tip } from "./tooltip.js";

const STORE_KEY = "pipeline-monitor.charts";
const KEEP_US = 24 * 3600e6;
export const WINDOWS = [["1 min", 60e6], ["5 min", 300e6], ["30 min", 1800e6],
  ["All", null]];
const NO_DATA_AFTER = 5000;
// A counter's change over more than this is no rate: the values stopped
// in between (recordings keep one a second, live is 4 a second).
const COUNT_GAP_US = 2.5e6;
// Why a value may have none, by kind (live).
const WHY_NONE = {
  pad: "Only while its pad is pinned",
  audio: "Only while its pad is pinned",
  video: "Only while its pad is pinned",
  latency: "Only while it is measured",
  prop: "Only while its element is pinned",
  thread: "No such thread now",
};
const COLOURS = ["#3a7bd5", "#e07b39", "#2e9d5b", "#c0392b", "#8e5cc4",
  "#b08d1a", "#1f9fae", "#d4508b"];

// What each kind of series reads: the message type, where the entry is,
// and per field its label, unit and whether it is a count (charted per
// second).
const FIELDS = {
  queue: { type: "levels", fields: {
    buffers: ["buffers", "buffers"], bytes: ["bytes", "bytes"],
    time: ["time", "ms"], buffers_pct: ["buffers, of its limit", "%"],
    bytes_pct: ["bytes, of its limit", "%"],
    time_pct: ["time, of its limit", "%"] } },
  sink: { type: "levels", fields: {
    avg: ["arrives early (−: late)", "ms"],
    min: ["arrives, the latest (−: late)", "ms"], late: ["late", "%"],
    rendered: ["rendered", "/s", true], dropped: ["dropped", "/s", true] } },
  qos: { type: "levels", fields: { dropped: ["QoS dropped", "/s", true] } },
  srt: { type: "levels", fields: {
    rtt_ms: ["RTT", "ms"], rate_mbps: ["rate", "Mbit/s"],
    latency_ms: ["latency", "ms"], packets: ["packets", "/s", true],
    lost: ["lost", "/s", true], retransmitted: ["retransmitted", "/s", true],
    dropped: ["dropped", "/s", true] } },
  rtp: { type: "levels", fields: {
    pushed: ["pushed", "/s", true], lost: ["lost", "/s", true],
    late: ["late", "/s", true], duplicates: ["duplicates", "/s", true],
    jitter: ["jitter", "ms"] } },
  pad: { type: "pads", fields: {
    buffers_per_s: ["buffers/s", "/s"], bytes_per_s: ["bytes/s", "bytes/s"],
    gap_min: ["gap min", "ms"], gap_avg: ["gap avg", "ms"],
    gap_max: ["gap max", "ms"], delay: ["delay (late)", "ms"],
    pts: ["PTS", "s"], dts: ["DTS", "s"], running_time: ["running time", "s"],
    duration: ["duration", "ms"], size: ["buffer size", "bytes"],
    buffers: ["buffers in total", "buffers"],
    bytes: ["bytes in total", "bytes"] } },
  audio: { type: "audio", fields: { peak: ["peak", "dBFS"],
    rms: ["RMS", "dBFS"] } },
  video: { type: "video", fields: {
    brightness_avg: ["brightness avg", "%"],
    brightness_max: ["brightness max", "%"] } },
  pipeline: { type: "levels", fields: { latency: ["latency", "ms"],
    position: ["position", "s"] } },
  latency: { type: "latency", fields: { min: ["latency min", "ms"],
    avg: ["latency avg", "ms"], max: ["latency max", "ms"] } },
  process: { type: "performance", fields: {
    cpu: ["CPU", "% of a core"], memory: ["memory", "bytes"] } },
  thread: { type: "performance", fields: { cpu: ["CPU", "% of a core"] } },
};

export function chartKey(kind, path, index, field) {
  return [kind, path ?? "", index ?? "", field].join("|");
}

function parse(key) {
  const [kind, path, index, field] = key.split("|");
  return { kind, path, index: index === "" ? 0 : Number(index), field };
}

export function seriesInfo(key) {
  const k = parse(key);
  // A pinned element's property, or a field of one ("stats.dropped"); index
  // 1: a time in ns. Properties have no common unit: each its own lane.
  if (k.kind === "prop")
    return { label: `${k.path.split("/").pop()} ${k.field}`, unit:
      k.index === 1 ? "ms" : "", lane: key, count: false,
    type: "properties" };
  const f = FIELDS[k.kind]?.fields[k.field];
  if (!f)
    return null;
  let where = k.kind === "process" ? "program"
    : k.kind === "thread" ? `thread ${k.path}` : k.path.split("/").pop();
  if (k.kind === "audio")
    where += ` ch ${k.index + 1}`;
  return { label: `${where} ${f[0]}`, unit: f[1], lane: f[1],
    count: Boolean(f[2]), type: FIELDS[k.kind].type };
}

const ms = (ns) => (ns === null || ns === undefined ? null : ns / 1e6);

// The value of key in message, or null when it has none.
function read(key, m) {
  const k = parse(key);
  switch (k.kind) {
  case "queue": {
    const q = m.queues?.find((e) => e.path === k.path);
    const level = q?.levels?.[k.index];
    if (!level)
      return null;
    if (k.field.endsWith("_pct")) {
      const what = k.field.slice(0, -4);
      const max = q.limits?.[what];
      return max && level[what] !== null ? 100 * level[what] / max : null;
    }
    return k.field === "time" ? ms(level.time) : level[k.field] ?? null;
  }
  case "sink": {
    const s = m.sinks?.find((e) => e.path === k.path);
    if (!s)
      return null;
    if (k.field === "avg" || k.field === "min")
      return s.margin ? ms(s.margin[k.field]) : null;
    if (k.field === "late")
      return s.margin?.buffers ? 100 * s.margin.late / s.margin.buffers : null;
    return s[k.field] ?? null;
  }
  case "qos":
    return m.qos?.find((e) => e.path === k.path)?.dropped ?? null;
  case "srt": {
    const t = m.transport?.find((e) => e.path === k.path);
    return t?.links?.[k.index]?.[k.field] ?? null;
  }
  case "rtp": {
    const t = m.transport?.find((e) => e.path === k.path);
    if (!t)
      return null;
    return k.field === "jitter" ? ms(t.jitter) : t[k.field] ?? null;
  }
  case "pad": {
    const p = m.pads?.find((e) => e.pad_path === k.path);
    if (!p || p.gone)
      return null;
    if (["pts", "dts", "running_time"].includes(k.field))
      return p.last?.[k.field] == null ? null : p.last[k.field] / 1e9;
    if (["delay", "duration"].includes(k.field))
      return p.last ? ms(p.last[k.field]) : null;
    if (k.field === "size")
      return p.last?.size ?? null;
    if (k.field === "buffers" || k.field === "bytes")
      return p[k.field] ?? null;
    if (k.field.startsWith("gap_"))
      return ms(p.window?.[k.field]);
    return p.window?.[k.field] ?? null;
  }
  case "audio": {
    // Live one window per message; a recording keeps the loudest of each
    // second.
    const l = m.audio?.find((e) => e.pad_path === k.path)?.levels?.[k.index];
    const values = (l?.[k.field] ?? []).filter((v) => v !== null);
    return values.length ? Math.max(...values) : null;
  }
  case "video": {
    const p = m.video?.find((e) => e.pad_path === k.path)?.picture;
    return typeof p?.[k.field] === "number" ? 100 * p[k.field] : null;
  }
  case "pipeline": {
    const p = m.pipelines?.find((e) => e.path === k.path);
    if (!p)
      return null;
    return k.field === "latency" ? ms(p.latency?.min)
      : p.position == null ? null : p.position / 1e9;
  }
  case "latency": {
    const e = [...m.elements || [], ...m.paths || []].find((x) =>
      x.path === k.path || `${x.from_path}>${x.to_path}` === k.path);
    return ms(e?.measured?.[k.field]);
  }
  case "process":
    if (!m.process)
      return null;
    return k.field === "cpu" ? (m.process.cpu === null ? null
      : 100 * m.process.cpu) : m.process.memory;
  case "prop": {
    const [name, field] = k.field.split(".");
    const p = m.elements?.find((e) => e.path === k.path)?.properties
      ?.find((e) => e.name === name);
    const value = field ? p?.value?.fields?.[field] : p?.value;
    if (typeof value !== "number")
      return null;
    return k.index === 1 ? value / 1e6 : value;
  }
  case "thread": {
    // Named ones by name; others by their system id ("#12417").
    const t = m.threads?.find((e) => (e.name || `#${e.os}`) === k.path);
    return t && t.cpu !== null ? 100 * t.cpu : null;
  }
  default:
    return null;
  }
}

// A series' points from a list of messages, oldest first; counts become
// their change per second.
function pointsFrom(key, info, messages) {
  const out = [];
  let prev = null;
  for (const m of messages) {
    const raw = read(key, m);
    if (raw === null || raw === undefined || Number.isNaN(raw))
      continue;
    if (!info.count) {
      out.push([m.time, raw]);
      continue;
    }
    if (prev && m.time > prev[0] && raw >= prev[1] &&
        m.time - prev[0] <= COUNT_GAP_US)
      out.push([m.time, (raw - prev[1]) * 1e6 / (m.time - prev[0])]);
    prev = [m.time, raw];
  }
  return out;
}

// Units shown with a scale: bytes in KB, MB…
function scaled(unit, v) {
  if (unit === "bytes" || unit === "bytes/s") {
    const steps = ["", "K", "M", "G"];
    let i = 0;
    while (Math.abs(v) >= 1024 && i < steps.length - 1) {
      v /= 1024;
      i++;
    }
    const n = Math.abs(v) >= 100 || i === 0 ? Math.round(v) : v.toFixed(1);
    return `${n} ${steps[i]}B${unit === "bytes/s" ? "/s" : ""}`;
  }
  const n = Math.abs(v) >= 100 ? Math.round(v)
    : Math.abs(v) >= 10 ? v.toFixed(1) : v.toFixed(2).replace(/\.?0+$/, "");
  return unit === "%" ? `${n} %` : unit === "% of a core" ? `${n} %`
    : unit ? `${n} ${unit}` : String(n);
}

// A span as M:SS, or H:MM:SS from an hour.
function clock(us) {
  const s = Math.round(us / 1e6);
  const two = (n) => String(n).padStart(2, "0");
  return s >= 3600 ? `${Math.floor(s / 3600)}:${two(Math.floor(s / 60) % 60)}:${
    two(s % 60)}` : `${Math.floor(s / 60)}:${two(s % 60)}`;
}

// A round step near span / n: 1, 2 or 5 times a power of ten, or of 1024
// for bytes.
function niceStep(span, n, binary) {
  const raw = span / Math.max(n, 1);
  if (binary && raw >= 1024) {
    const base = 1024 ** Math.floor(Math.log(raw) / Math.log(1024));
    return base * niceStep(raw / base, 1, false);
  }
  const p = 10 ** Math.floor(Math.log10(raw));
  const f = raw / p;
  return p * (f <= 1 ? 1 : f <= 2 ? 2 : f <= 5 ? 5 : 10);
}

const TIME_STEPS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600,
  7200, 10800, 21600, 43200].map((s) => s * 1e6);

// The time ticks between from and to (µs), about one per 100 px; offset:
// labels counted from this time (a recording), or wall clock (live).
function timeTicks(from, to, width, offset) {
  const want = (to - from) / Math.max(width / 100, 1);
  const step = TIME_STEPS.find((s) => s >= want) ?? TIME_STEPS.at(-1);
  // From 0: no ticks before it.
  if (offset !== null && offset > from)
    from = offset;
  // Ticks fall on whole steps of the shown time: the time of day, or the
  // time since offset.
  const base = offset !== null ? -offset
    : new Date(from / 1000).getTimezoneOffset() * -60e6;
  const ticks = [];
  for (let t = Math.ceil((from + base) / step) * step - base; t <= to;
    t += step) {
    if (offset !== null) {
      ticks.push([t, clock(t - offset)]);
      continue;
    }
    ticks.push([t, timeOfDay(t, step < 60e6)]);
  }
  return ticks;
}

function timeOfDay(us, seconds) {
  const d = new Date(us / 1000);
  const two = (n) => String(n).padStart(2, "0");
  return `${two(d.getHours())}:${two(d.getMinutes())}` +
    (seconds ? `:${two(d.getSeconds())}` : "");
}

export class ChartsView {
  // nodes: {counter, panel, tabs, add, canvas, windows, pause, png, csv,
  // empty}; handlers: seek(time µs) in a recording, viewing() -> {start,
  // end, at, byType} or null, name() -> for file names.
  constructor(nodes, handlers) {
    this.nodes = nodes;
    this.handlers = handlers;
    this.points = new Map();
    this.prev = new Map();
    this.paused = null;
    this.live = true;
    this.since = Date.now();
    this.started = new Map();
    this.lastTime = null;
    this.hover = null;
    const saved = this.load();
    this.tabs = saved.tabs;
    this.active = Math.min(saved.active, this.tabs.length - 1);
    this.window = saved.window;
    this.relative = saved.relative;
    nodes.add.addEventListener("click", () => {
      this.tabs.push({ name: `chart ${this.tabs.length + 1}`, series: [] });
      this.active = this.tabs.length - 1;
      // Named straight away.
      this.renaming = this.active;
      this.changed();
    });
    nodes.clear.addEventListener("click", () => this.clear());
    nodes.timeMode.addEventListener("click", () => {
      this.relative = !this.relative;
      this.changed();
    });
    tip(nodes.timeMode, "Time of day, or the time elapsed since the " +
      "chart's first value (in a recording, since its start)");
    nodes.pause.addEventListener("click", () => {
      this.paused = this.paused ? null : Date.now() * 1000;
      this.render();
    });
    nodes.png.addEventListener("click", () => this.savePng());
    nodes.csv.addEventListener("click", () => this.saveCsv());
    const c = nodes.canvas;
    c.addEventListener("pointermove", (e) => {
      this.hover = e.offsetX;
      this.draw();
    });
    c.addEventListener("pointerleave", () => {
      this.hover = null;
      this.draw();
    });
    c.addEventListener("click", (e) => {
      const v = this.handlers.viewing?.();
      if (v && this.span)
        this.handlers.seek?.(this.timeAt(e.offsetX));
    });
    new ResizeObserver(() => this.draw()).observe(c);
    this.render();
  }

  load() {
    try {
      const s = JSON.parse(localStorage.getItem(STORE_KEY));
      if (s?.tabs?.length)
        return { tabs: s.tabs, active: s.active ?? 0,
          window: s.window === undefined ? 300e6 : s.window,
          relative: Boolean(s.relative) };
    } catch {
      // Storage may be unavailable.
    }
    return { tabs: [{ name: "chart 1", series: [] }], active: 0,
      window: 300e6, relative: false };
  }

  changed() {
    this.save();
    this.render();
  }

  save() {
    try {
      localStorage.setItem(STORE_KEY, JSON.stringify({ tabs: this.tabs,
        active: this.active, window: this.window, relative: this.relative }));
    } catch {
      // Charting still works for this session.
    }
  }

  charted() {
    return new Set(this.tabs.flatMap((t) => t.series));
  }

  // Adds key to the active chart (and opens the panel: handlers.open).
  add(key) {
    if (!seriesInfo(key))
      return;
    const tab = this.tabs[this.active];
    if (!tab.series.includes(key))
      tab.series.push(key);
    this.started.set(key, Date.now());
    this.startWaiting(false);
    this.changed();
    this.handlers.open?.();
  }

  // Its data goes too, unless another chart shows it: added again, it
  // starts empty.
  remove(key) {
    const tab = this.tabs[this.active];
    tab.series = tab.series.filter((k) => k !== key);
    if (!this.charted().has(key))
      this.forget(key);
    this.changed();
  }

  forget(key) {
    this.points.delete(key);
    this.prev.delete(key);
  }

  // The active chart's values start again from now (live).
  clear() {
    for (const key of this.tabs[this.active].series) {
      this.forget(key);
      this.started.set(key, Date.now());
    }
    this.startWaiting(false);
    this.render();
  }

  // The tab's name edited in place: Enter or leaving keeps it, Escape not.
  rename(i) {
    const tab = this.nodes.tabs.children[i];
    if (!tab)
      return;
    const input = document.createElement("input");
    input.className = "chart-tab-input";
    input.value = this.tabs[i].name;
    input.size = Math.max(8, input.value.length);
    tab.replaceWith(input);
    input.focus();
    input.select();
    let finished = false;
    const done = (keep) => {
      if (finished)
        return;
      finished = true;
      const text = input.value.trim();
      if (keep && text)
        this.tabs[i].name = text;
      // The tab back in its place, not all of them drawn again: a click on
      // another tab that ended the naming still lands.
      tab.querySelector(".chart-tab-name").textContent = this.tabs[i].name;
      input.replaceWith(tab);
      this.save();
    };
    input.addEventListener("blur", () => done(true));
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter" || e.key === "Escape") {
        e.preventDefault();
        done(e.key === "Enter");
      }
    });
  }


  // Whether the program is there: without it the chart stands still.
  setLive(live) {
    this.live = live;
    if (live)
      this.startWaiting();
    this.render();
  }

  // From now, values have a few seconds to come before "no data".
  // all: every value (a program connected), or only those just added.
  startWaiting(all = true) {
    if (all)
      this.since = Date.now();
    clearTimeout(this.waiting);
    this.waiting = setTimeout(() => this.render(), NO_DATA_AFTER + 100);
  }

  // A live message: points for the charted series it holds.
  feed(m) {
    if (this.handlers.viewing?.())
      return;
    this.lastTime = Math.max(this.lastTime ?? 0, m.time);
    for (const key of this.charted()) {
      const info = seriesInfo(key);
      if (info.type !== m.type)
        continue;
      const raw = read(key, m);
      if (raw === null || raw === undefined || Number.isNaN(raw))
        continue;
      let v = raw;
      if (info.count) {
        const p = this.prev.get(key);
        this.prev.set(key, [m.time, raw]);
        if (!p || m.time <= p[0] || raw < p[1] ||
            m.time - p[0] > COUNT_GAP_US)
          continue;
        v = (raw - p[1]) * 1e6 / (m.time - p[0]);
      }
      const list = this.points.get(key) ?? [];
      list.push([m.time, v]);
      // Older than a day: dropped a minute's worth at a time.
      if (list[0][0] < m.time - KEEP_US)
        list.splice(0, list.findIndex(([t]) => t >= m.time - KEEP_US +
          60e6));
      this.points.set(key, list);
    }
    if (this.isOpen())
      this.drawSoon();
  }

  // A new program: what was kept belongs to the old one.
  reset() {
    this.points.clear();
    this.prev.clear();
    this.lastTime = null;
    this.startWaiting();
    this.render();
  }

  isOpen() {
    return !this.nodes.panel.hidden;
  }

  drawSoon() {
    if (this.pending)
      return;
    this.pending = requestAnimationFrame(() => {
      this.pending = null;
      this.draw();
    });
  }

  // The series of the active chart: [{key, info, points, colour}].
  series() {
    const v = this.handlers.viewing?.();
    return this.tabs[this.active].series.map((key, i) => {
      const info = seriesInfo(key);
      let points = this.points.get(key) ?? [];
      if (v) {
        const cache = (this.replay ??= new Map());
        if (cache.source !== v.byType) {
          cache.clear();
          cache.source = v.byType;
        }
        if (!cache.has(key))
          cache.set(key, pointsFrom(key, info, v.byType[info.type] ?? []));
        points = cache.get(key);
      }
      return { key, info, points, colour: COLOURS[i % COLOURS.length] };
    });
  }

  render() {
    const { counter, tabs, windows, pause, empty } = this.nodes;
    setCounter(counter, "Charts", null);
    tabs.replaceChildren();
    this.tabs.forEach((t, i) => {
      const b = document.createElement("button");
      b.className = "chart-tab";
      const name = document.createElement("span");
      name.className = "chart-tab-name";
      name.textContent = t.name;
      b.append(name);
      b.setAttribute("aria-pressed", String(i === this.active));
      b.addEventListener("click", () => {
        if (this.active === i)
          return;
        this.active = i;
        this.changed();
      });
      b.addEventListener("dblclick", () => this.rename(i));
      if (this.tabs.length > 1) {
        const x = document.createElement("span");
        x.className = "chart-tab-close";
        x.textContent = "×";
        x.title = "Remove this chart";
        x.addEventListener("click", (e) => {
          e.stopPropagation();
          this.tabs.splice(i, 1);
          this.active = Math.min(this.active, this.tabs.length - 1);
          this.changed();
        });
        b.append(" ", x);
      }
      tabs.append(b);
    });
    if (this.renaming !== undefined) {
      const i = this.renaming;
      this.renaming = undefined;
      this.rename(i);
    }
    const viewing = Boolean(this.handlers.viewing?.());
    windows.replaceChildren();
    for (const [label, span] of WINDOWS) {
      const b = document.createElement("button");
      b.textContent = label;
      b.setAttribute("aria-pressed", String(span === this.window));
      b.addEventListener("click", () => {
        this.window = span;
        this.changed();
      });
      windows.append(b);
    }
    windows.hidden = viewing;
    pause.hidden = viewing;
    this.nodes.clear.hidden = viewing;
    this.nodes.timeMode.textContent = this.relative ? "axis: elapsed"
      : "axis: time of day";
    pause.setAttribute("aria-pressed", String(Boolean(this.paused)));
    pause.textContent = this.paused ? "resume" : "pause";
    const none = !this.tabs[this.active].series.length;
    empty.hidden = !none;
    this.nodes.canvas.hidden = none;
    this.nodes.png.disabled = none;
    this.nodes.csv.disabled = none;
    this.legend(this.series());
    this.draw();
  }

  // The time span shown, µs: [from, to].
  spanNow(all) {
    const v = this.handlers.viewing?.();
    if (v)
      return [v.start, v.end];
    // After the program ended, time stands still at its last values.
    const to = this.paused ?? (this.live ? Date.now() * 1000
      : this.lastTime ?? Date.now() * 1000);
    if (this.window !== null)
      return [to - this.window, to];
    const first = Math.min(...all.map((s) => s.points[0]?.[0] ?? to));
    return [Math.min(first, to - 60e6), to];
  }

  timeAt(x) {
    const [from, to] = this.span;
    return from + (to - from) * (x - this.left) / (this.width - this.left);
  }

  draw() {
    const canvas = this.nodes.canvas;
    if (canvas.hidden || !this.isOpen())
      return;
    const ratio = window.devicePixelRatio || 1;
    const w = canvas.clientWidth;
    const h = canvas.clientHeight;
    if (!w || !h)
      return;
    canvas.width = Math.round(w * ratio);
    canvas.height = Math.round(h * ratio);
    const ctx = canvas.getContext("2d");
    ctx.setTransform(ratio, 0, 0, ratio, 0, 0);
    this.paint(ctx, w, h);
  }

  // Draws the active chart into ctx (also for the PNG).
  paint(ctx, w, h) {
    const style = getComputedStyle(this.nodes.panel);
    const fg = style.getPropertyValue("--fg") || "#222";
    const muted = style.getPropertyValue("--muted") || "#888";
    const grid = style.getPropertyValue("--border") || "#ddd";
    const all = this.series();
    const [from, to] = this.span = this.spanNow(all);
    const left = this.left = 64;
    const right = this.width = w - 12;
    const bottom = h - 18;
    ctx.clearRect(0, 0, w, h);
    ctx.font = "11px system-ui, sans-serif";
    const x = (t) => left + (right - left) * (t - from) / Math.max(to - from, 1);
    // Time axis: the time of day, or elapsed (since the recording's start, or
    // the chart's first point).
    const v = this.handlers.viewing?.();
    const zero = !this.relative ? null : v ? v.start
      : Math.min(to, ...all.map((s) => s.points[0]?.[0] ?? to));
    this.zero = zero;
    ctx.fillStyle = muted;
    ctx.strokeStyle = grid;
    ctx.textAlign = "center";
    for (const [t, label] of timeTicks(from, to, right - left, zero)) {
      const px = Math.round(x(t)) + 0.5;
      ctx.globalAlpha = 0.5;
      ctx.beginPath();
      ctx.moveTo(px, 4);
      ctx.lineTo(px, bottom);
      ctx.stroke();
      ctx.globalAlpha = 1;
      // At the edges: the label kept inside.
      ctx.textAlign = px < left + 20 ? "left" : px > right - 20 ? "right"
        : "center";
      ctx.fillText(label, px, h - 4);
    }
    // One lane per unit.
    const units = [...new Set(all.map((s) => s.info.lane))];
    const laneH = (bottom - 4) / Math.max(units.length, 1);
    const readout = [];
    let drawn = 0;
    let segments = 0;
    const hoverT = this.hover !== null && this.hover >= left
      ? this.timeAt(this.hover) : null;
    units.forEach((laneKey, li) => {
      const top = 4 + li * laneH;
      const lane = all.filter((s) => s.info.lane === laneKey);
      const unit = lane[0].info.unit;
      // A day of points is too many to spread into Math.min.
      let lo = 0;
      let hi = -Infinity;
      for (const s of lane)
        for (const [t, value] of s.points)
          if (t >= from && t <= to) {
            lo = Math.min(lo, value);
            hi = Math.max(hi, value);
          }
      if (!(hi > lo))
        hi = lo + 1;
      const step = niceStep(hi - lo, Math.max(1, Math.floor((laneH - 16) /
        28)), unit.startsWith("bytes"));
      lo = Math.floor(lo / step) * step;
      hi = Math.ceil(hi / step) * step;
      const y = (v) => top + laneH - 6 - (laneH - 20) * (v - lo) / (hi - lo);
      ctx.lineWidth = 1;
      ctx.strokeStyle = grid;
      ctx.fillStyle = muted;
      ctx.textAlign = "right";
      for (let v = lo; v <= hi + step / 2; v += step) {
        const py = Math.round(y(v)) + 0.5;
        ctx.globalAlpha = v === lo ? 1 : 0.5;
        ctx.beginPath();
        ctx.moveTo(left, py);
        ctx.lineTo(right, py);
        ctx.stroke();
        ctx.globalAlpha = 1;
        ctx.fillText(scaled(unit, Math.abs(v) < step / 1e6 ? 0 : v), left - 6,
          py + 4);
      }
      for (const s of lane) {
        ctx.strokeStyle = s.colour;
        ctx.lineWidth = 1.5;
        ctx.beginPath();
        // Each pixel column: the lowest and highest point in it.
        let col = null;
        let cLo = 0;
        let cHi = 0;
        const flush = () => {
          if (col === null)
            return;
          ctx.lineTo(col, y(cLo));
          ctx.lineTo(col, y(cHi));
        };
        // Where values are missing the line breaks: two points further
        // apart than 3 times its usual spacing (at least 1 s).
        const gap = Math.max(1e6, 3 * usualSpacing(s.points));
        let last = null;
        for (const [t, v] of s.points) {
          if (t < from || t > to)
            continue;
          drawn++;
          const px = Math.round(x(t));
          const broken = last !== null && t - last > gap;
          if (last === null || broken) {
            flush();
            col = null;
            ctx.moveTo(px, y(v));
            segments++;
          }
          last = t;
          if (px !== col) {
            flush();
            col = px;
            cLo = cHi = v;
          } else {
            cLo = Math.min(cLo, v);
            cHi = Math.max(cHi, v);
          }
        }
        flush();
        ctx.stroke();
        if (hoverT !== null) {
          // Only a point near the cursor: none where the series has none.
          const p = nearest(s.points, hoverT);
          const near = Math.max(2.5e6, 4 * (to - from) / (right - left));
          if (p && Math.abs(p[0] - hoverT) <= near)
            readout.push([s, p[1]]);
        }
      }
    });
    if (!v && this.paused) {
      ctx.textAlign = "right";
      ctx.fillText("paused", right, h - 4);
    }
    // The recording's moment, and the hovered one.
    const mark = (t, colour) => {
      ctx.strokeStyle = colour;
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(Math.round(x(t)) + 0.5, 4);
      ctx.lineTo(Math.round(x(t)) + 0.5, bottom);
      ctx.stroke();
    };
    if (v)
      mark(v.at, fg);
    if (hoverT !== null) {
      mark(hoverT, muted);
      ctx.textAlign = "left";
      const lines = [[zero !== null ? `${hoverT < zero ? "−" : ""}${clock(Math.abs(hoverT -
        zero))}` : timeOfDay(hoverT, true),
        fg], ...readout.map(([s, value]) =>
        [`${s.info.label}: ${scaled(s.info.unit, value)}`, s.colour])];
      const boxW = 16 + Math.max(...lines.map(([t]) =>
        ctx.measureText(t).width));
      const boxH = 8 + 14 * lines.length;
      const bx = this.hover + 10 + boxW > w ? this.hover - 10 - boxW
        : this.hover + 10;
      ctx.fillStyle = style.getPropertyValue("--panel") || "#fff";
      ctx.strokeStyle = grid;
      ctx.fillRect(bx, 6, boxW, boxH);
      ctx.strokeRect(bx + 0.5, 6.5, boxW - 1, boxH - 1);
      lines.forEach(([t, colour], i) => {
        ctx.fillStyle = colour;
        ctx.fillText(t, bx + 8, 20 + 14 * i);
      });
    }
    // What was drawn, for the tests (the page's own canvas only).
    if (ctx.canvas === this.nodes.canvas)
      Object.assign(ctx.canvas.dataset, { lanes: units.length,
        points: drawn, segments, from, to, at: v ? v.at : "",
        zero: zero ?? "",
        readout: JSON.stringify(readout.map(([s, value]) => [s.info.label,
          value])) });
    this.legend(all);
  }

  // Built again only when the series change, so its buttons take clicks.
  // A value with nothing to chart: in a recording, none in it; live, none
  // since the program connected (a few seconds given: some take two
  // readings).
  noData(s) {
    if (s.points.length)
      return false;
    return Boolean(this.handlers.viewing?.()) ||
      Date.now() - Math.max(this.since, this.started.get(s.key) ?? 0) >
        NO_DATA_AFTER;
  }

  legend(all) {
    const box = this.nodes.legend;
    const empty = all.map((s) => this.noData(s));
    const keys = all.map((s, i) => `${s.key}${empty[i] ? " -" : ""}`)
      .join("\n");
    if (box.dataset.keys === keys && box.childElementCount === all.length)
      return;
    box.dataset.keys = keys;
    box.replaceChildren();
    const viewing = Boolean(this.handlers.viewing?.());
    all.forEach((s, i) => {
      const item = document.createElement("span");
      item.className = "chart-series";
      item.style.setProperty("--series", s.colour);
      item.textContent = (s.info.unit ? `${s.info.label} (${s.info.unit})` : s.info.label);
      if (empty[i]) {
        item.classList.add("no-data");
        const note = document.createElement("span");
        note.className = "chart-no-data";
        note.textContent = " no data";
        tip(note, viewing ? "Not in this recording" : WHY_NONE[parse(s.key)
          .kind] ?? "Not in this program");
        item.append(note);
      }
      const x = document.createElement("button");
      x.className = "chart-series-remove";
      x.textContent = "×";
      x.title = "Remove from the chart";
      x.addEventListener("click", () => this.remove(s.key));
      item.append(x);
      box.append(item);
    });
  }

  fileName(ext) {
    const name = this.handlers.name?.() || "pipeline-monitor";
    const chart = this.tabs[this.active].name.replace(/[^\w.-]+/g, "-");
    return `${name}-${chart}.${ext}`;
  }

  savePng() {
    const c = document.createElement("canvas");
    const w = Math.max(this.nodes.canvas.clientWidth, 800);
    const h = Math.max(this.nodes.canvas.clientHeight, 300);
    c.width = w * 2;
    c.height = h * 2;
    const ctx = c.getContext("2d");
    ctx.setTransform(2, 0, 0, 2, 0, 0);
    ctx.fillStyle = getComputedStyle(this.nodes.panel)
      .getPropertyValue("--panel") || "#fff";
    ctx.fillRect(0, 0, w, h);
    this.paint(ctx, w, h);
    c.toBlob((blob) => download(blob, this.fileName("png")));
  }

  csv() {
    const all = this.series();
    const times = [...new Set(all.flatMap((s) => s.points.map(([t]) => t)))]
      .sort((a, b) => a - b);
    const start = this.handlers.viewing?.()?.start ?? times[0] ?? 0;
    const index = all.map((s) => new Map(s.points));
    const head = ["seconds", "time", ...all.map((s) =>
      (s.info.unit ? `${s.info.label} (${s.info.unit})` : s.info.label))];
    const quote = (v) => `"${String(v).replace(/"/g, '""')}"`;
    const lines = [head.map(quote).join(",")];
    for (const t of times)
      lines.push([((t - start) / 1e6).toFixed(3),
        new Date(t / 1000).toISOString(),
        ...index.map((m) => (m.has(t) ? m.get(t) : ""))].join(","));
    return lines.join("\n") + "\n";
  }

  saveCsv() {
    download(new Blob([this.csv()], { type: "text/csv" }),
      this.fileName("csv"));
  }
}

// The usual time between a series' points: the median of up to 200 of
// its spacings.
function usualSpacing(points) {
  const step = Math.max(1, Math.floor(points.length / 200));
  const gaps = [];
  for (let i = step; i < points.length; i += step)
    gaps.push(points[i][0] - points[i - 1][0]);
  if (!gaps.length)
    return 0;
  gaps.sort((a, b) => a - b);
  return gaps[gaps.length >> 1];
}

function nearest(points, t) {
  let lo = 0;
  let hi = points.length - 1;
  if (hi < 0)
    return null;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (points[mid][0] < t)
      lo = mid + 1;
    else
      hi = mid;
  }
  const a = points[Math.max(lo - 1, 0)];
  const b = points[lo];
  return Math.abs(a[0] - t) < Math.abs(b[0] - t) ? a : b;
}

function download(blob, name) {
  const link = document.createElement("a");
  link.href = URL.createObjectURL(blob);
  link.download = name;
  link.click();
  setTimeout(() => URL.revokeObjectURL(link.href), 1000);
}

// A small line chart, the chart button's face (also in the empty chart's
// text).
export const CHART_ICON = '<svg viewBox="0 0 16 16" width="14" ' +
  'height="14" aria-hidden="true"><path d="M2 2v12h12" fill="none" ' +
  'stroke="currentColor" stroke-width="1.5"/><path d="M4.5 10.5l3-4 2.5 ' +
  '2.5 4-5" fill="none" stroke="currentColor" stroke-width="1.5" ' +
  'stroke-linejoin="round"/></svg>';

// A button on any value marked data-chart="KEY" (several keys, one per
// line, for a value of several numbers) while it is hovered: it adds that
// value to the active chart, or offers its numbers to choose from.
export function chartButtons(charts) {
  const button = document.createElement("button");
  button.className = "chart-add-value";
  button.innerHTML = CHART_ICON;
  button.hidden = true;
  const menu = document.createElement("div");
  menu.className = "chart-menu";
  menu.hidden = true;
  document.body.append(button, menu);
  let target = null;
  let hide = null;
  const keysOf = (node) => node.dataset.chart.split("\n")
    .filter((k) => seriesInfo(k));
  const place = (node, r = node.getBoundingClientRect()) => {
    button.style.left = `${r.right + window.scrollX - 20}px`;
    button.style.top = `${r.top + window.scrollY + (r.height - 18) / 2}px`;
  };
  const ours = (n) => n === button || button.contains(n) || menu.contains(n);
  document.addEventListener("pointerover", (e) => {
    if (ours(e.target)) {
      clearTimeout(hide);
      return;
    }
    const node = e.target.closest?.("[data-chart]");
    if (!node || !menu.hidden)
      return;
    const keys = keysOf(node);
    if (!keys.length)
      return;
    clearTimeout(hide);
    target = node;
    button.setAttribute("aria-label", keys.length > 1 ? "Chart…"
      : `Chart: ${seriesInfo(keys[0]).label}`);
    place(node);
    button.hidden = false;
  });
  document.addEventListener("pointerout", (e) => {
    if (e.target.closest?.("[data-chart]") || ours(e.target)) {
      clearTimeout(hide);
      hide = setTimeout(() => {
        button.hidden = true;
        menu.hidden = true;
      }, 400);
    }
  });
  button.addEventListener("click", () => {
    const keys = target?.dataset.chart ? keysOf(target) : [];
    if (keys.length === 1) {
      charts.add(keys[0]);
      button.hidden = true;
      return;
    }
    // Several numbers: each on its own, or all of them.
    menu.replaceChildren();
    const item = (text, chosen) => {
      const b = document.createElement("button");
      b.textContent = text;
      b.addEventListener("click", () => {
        chosen.forEach((k) => charts.add(k));
        menu.hidden = true;
        button.hidden = true;
      });
      menu.append(b);
    };
    for (const k of keys)
      item(seriesInfo(k).label, [k]);
    item("all of them", keys);
    const r = button.getBoundingClientRect();
    menu.style.left = `${Math.min(r.left, innerWidth - 220) + window.scrollX}px`;
    menu.style.top = `${r.bottom + window.scrollY + 2}px`;
    menu.hidden = false;
  });
}
