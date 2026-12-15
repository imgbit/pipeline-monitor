// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// Charts: values over time, in tabs of a bottom panel (what can be
// charted: chart-series.js). Only charted series are kept, every point, up
// to a day.

import { COUNT_GAP_US, parse, pointsFrom, read, seriesInfo }
  from "./chart-series.js";
import { clock, nearest, niceStep, scaled, timeOfDay, timeTicks,
  usualSpacing } from "./chart-axes.js";
import { setCounter } from "./dock.js";
import { tip } from "./tooltip.js";

const STORE_KEY = "pipeline-monitor.charts";
const KEEP_US = 24 * 3600e6;
export const WINDOWS = [["1 min", 60e6], ["5 min", 300e6], ["30 min", 1800e6],
  ["All", null]];
const NO_DATA_AFTER = 5000;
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
    // Paused where the chart is now (after the program ended: its last
    // values, not the clock).
    nodes.pause.addEventListener("click", () => {
      this.paused = this.paused ? null : this.spanNow(this.series())[1];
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

  // The setup saved in this browser; what this page does not know (from
  // another version, or edited) is left out.
  load() {
    let s = null;
    try {
      s = JSON.parse(localStorage.getItem(STORE_KEY));
    } catch {
      // Storage may be unavailable, or hold something else.
    }
    const tabs = (Array.isArray(s?.tabs) ? s.tabs : [])
      .filter((t) => t && typeof t === "object")
      .map((t, i) => ({ name: typeof t.name === "string" && t.name.trim()
        ? t.name : `chart ${i + 1}`, series: (Array.isArray(t.series)
        ? t.series : []).filter((k) => typeof k === "string" &&
        seriesInfo(k)) }));
    const windows = WINDOWS.map(([, span]) => span);
    return {
      tabs: tabs.length ? tabs : [{ name: "chart 1", series: [] }],
      active: Number.isInteger(s?.active) && s.active >= 0 ? s.active : 0,
      window: windows.includes(s?.window) ? s.window : 300e6,
      relative: Boolean(s?.relative),
    };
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
      this.renderControls();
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
    const { counter, tabs } = this.nodes;
    setCounter(counter, "Charts", null);
    // While a tab is being named the tabs stay as they are (its field
    // would go).
    if (!tabs.querySelector(".chart-tab-input"))
      this.renderTabs();
    this.renderControls();
  }

  renderTabs() {
    const tabs = this.nodes.tabs;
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
          const [gone] = this.tabs.splice(i, 1);
          const still = this.charted();
          for (const key of gone.series)
            if (!still.has(key))
              this.forget(key);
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
  }

  renderControls() {
    const { windows, pause, empty } = this.nodes;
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
