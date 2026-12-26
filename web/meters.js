// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// Audio levels in a pinned pad's card: a bar per channel, and the facts
// (format, peak, RMS, clipping, silence) as rows.

import { selectingIn, tip } from "./tooltip.js";
import { channelNames } from "./chart-series.js";

const FLOOR = -60;
// Colour zones, as in most digital meters: above the EBU alignment level
// (-18 dBFS) yellow, close to full scale red.
const YELLOW = -18;
const RED = -6;
const HOLD_MS = 1500;
const FALL_DB_PER_S = 20;
// Bars rise at once and fall like a peak meter (IEC 60268-10: 20 dB in
// 1.7 s), so short sounds stay readable. The rows show the true values.
const BAR_FALL_DB_PER_S = 20 / 1.7;
// Rows change at most this often, to stay readable; bars every message.
const ROWS_MS = 250;
// No new levels for this long: the bars go empty.
const STALE_MS = 400;
// Up to this many channels: horizontal bars with a row each (as stereo
// always was); up to VERTICAL vertical bars; more: one dot each.
const HORIZONTAL = 2;
const VERTICAL = 16;
const DOTS_PER_ROW = 24;

const TIPS = {
  audio: "The format of the pad's caps: sample format, rate and channels.",
  channel: "Peak / RMS, in dBFS. " +
    "Peak: the highest sample over the last quarter second, in dBFS " +
    "(0 = full scale); the real peak between samples can be a little " +
    "higher. RMS: the average level (root mean square) over the same time; " +
    "a full-scale sine reads -3.0 dBFS. Clipped: samples at full scale " +
    "since the pad was pinned, where the signal was cut off. Silent: below " +
    "-60 dBFS for 2 s or more.",
  peak: "The highest sample in the last ¼ s, in dBFS (0 = full scale).",
  rms: "The average level over the same ¼ s, in dBFS.",
  level: "Solid to the RMS, paler to the peak; the line: the highest " +
    "peak lately.",
  state: "Silent: below −60 dBFS for 2 s or more. Clip: samples at " +
    "full scale since the pad was pinned.",
};

function add(parent, tag, cls, text) {
  const node = document.createElement(tag);
  if (cls)
    node.className = cls;
  if (text !== undefined)
    node.textContent = text;
  parent.append(node);
  return node;
}

function percent(db) {
  if (db === null || db <= FLOOR)
    return 0;
  return Math.min(100, (db - FLOOR) / -FLOOR * 100);
}

function db(value) {
  if (value === null)
    return "−∞";
  // -0.0003 dB rounds to 0.0, not to "−0.0".
  const text = value.toFixed(1);
  return text === "-0.0" ? "0.0" : text.replace("-", "−");
}

// 12 s, or 5:05 past a minute.
function seconds(ns) {
  const s = Math.floor(ns / 1e9);
  return s < 60 ? `${s} s`
    : `${Math.floor(s / 60)}:${String(s % 60).padStart(2, "0")}`;
}

// The pairs a meter groups: "FL" with "FR", "SuL" with "SuR"; without
// positions, 1-2, 3-4...
function pairs(a, b) {
  if (/^\d+$/.test(a) && /^\d+$/.test(b))
    return Number(a) % 2 === 1 && Number(b) === Number(a) + 1;
  return a === "FLC" ? b === "FRC"
    : a.endsWith("L") && b === a.slice(0, -1) + "R";
}

export class AudioMeter {
  // handlers.channel(i): a bar or dot clicked (its row in the channels
  // tab).
  constructor(card, after, handlers = {}) {
    this.handlers = handlers;
    this.box = document.createElement("div");
    this.box.className = "pin-audio";
    after.after(this.box);
    this.note = add(this.box, "div", "pin-audio-note");
    this.bars = add(this.box, "div", "meter-bars");
    this.scale = add(this.box, "div", "meter-scale");
    const ticks = add(this.scale, "span", "meter-ticks");
    for (const d of [-60, -40, -20, -6, 0])
      add(ticks, "span", undefined, String(d).replace("-", "−"))
        .style.left = `${percent(d)}%`;
    this.rows = add(this.box, "dl", "pin-rows");
    tip(add(this.rows, "dt", undefined, "audio"), TIPS.audio);
    this.format = add(this.rows, "dd");
    // The channels tab (3 channels or more): every channel's values.
    this.tableView = add(card, "div", "pin-channels");
    this.tableView.hidden = true;
    const controls = add(this.tableView, "label", "pin-channels-only");
    this.onlyProblems = add(controls, "input");
    this.onlyProblems.type = "checkbox";
    controls.append(" problems only");
    this.onlyProblems.addEventListener("change", () => this.filterTable());
    this.tableList = add(this.tableView, "div", "pin-list");
    this.table = add(this.tableList, "table", "channel-table");
    this.sort = { col: "ch", dir: 1 };
    this.problems = { silent: new Set(), clip: new Set() };
    this.mini = null;
    this.channels = [];
    this.rowsAt = 0;
    this.stale = null;
    this.clear();
  }

  // Nothing known (yet): the block is hidden.
  clear() {
    this.box.hidden = true;
    this.info = null;
    clearTimeout(this.stale);
  }

  // Small bars for the folded card's head, after the summary.
  attachMini(after) {
    this.mini = document.createElement("span");
    this.mini.className = "meter-mini";
    this.mini.hidden = true;
    after.after(this.mini);
  }

  setFolded(folded) {
    if (this.mini)
      this.mini.hidden = !folded || !this.info;
  }

  showReason(text) {
    this.box.hidden = false;
    this.note.hidden = false;
    this.note.textContent = text;
    this.bars.hidden = this.scale.hidden = this.rows.hidden = true;
    if (this.mini)
      this.mini.hidden = true;
  }

  // One entry of an "audio" message. TRUE when the card changed size.
  apply(entry, folded) {
    const hidden = this.box.hidden;
    if (entry.unavailable) {
      this.info = null;
      this.showReason(entry.unavailable);
      return true;
    }
    let resized = false;
    if (entry.format)
      resized = this.setFormat(entry);
    if (!this.info || !entry.levels)
      return resized;
    this.box.hidden = false;
    this.showLevels(entry.levels);
    if (this.mini)
      this.mini.hidden = !folded;
    clearTimeout(this.stale);
    this.stale = setTimeout(() => this.showLevels(null), STALE_MS);
    return resized || hidden;
  }

  setFormat(entry) {
    const same = this.info && this.info.positions.join() ===
      entry.positions.join() && this.info.shown === entry.shown;
    this.info = entry;
    if (entry.pad_path)
      channelNames.set(entry.pad_path, entry.positions);
    this.note.hidden = true;
    this.bars.hidden = this.rows.hidden = false;
    const layout = entry.interleaved || entry.channels === 1 ? ""
      : " · planar";
    this.format.textContent = `${entry.format} · ${entry.rate / 1000} kHz` +
      ` · ${entry.channels} ch${layout}`;
    if (same)
      return false;
    this.mode = entry.shown <= HORIZONTAL ? "h"
      : entry.shown <= VERTICAL ? "v" : "dots";
    this.scale.hidden = this.mode !== "h";
    this.bars.className = `meter-bars ${this.mode}`;
    this.bars.replaceChildren();
    for (const ch of this.channels) {
      ch.dt?.remove();
      ch.dd?.remove();
    }
    this.channels = [];
    this.table.replaceChildren();
    if (this.mini)
      this.mini.replaceChildren();
    this.minis = this.mini ? [] : null;
    if (this.mode === "h")
      this.buildRows(entry);
    else
      this.buildMany(entry);
    // Small bars when folded: each channel, or with more the loudest and
    // the quietest.
    if (this.mini)
      for (let i = 0; i < Math.min(entry.shown, 2); i++) {
        const mini = add(this.mini, "span", "meter-bar");
        this.minis[i] = add(mini, "span", "meter-off");
      }
    this.handlers.layout?.(this.mode !== "h");
    // Problems known before these rows: marked on them too.
    this.setProblems(this.problems);
    return true;
  }

  // One or two channels: a horizontal bar and a row each.
  buildRows(entry) {
    for (let i = 0; i < entry.shown; i++) {
      const row = add(this.bars, "div", "meter");
      add(row, "span", "meter-label", entry.positions[i]);
      const bar = add(row, "span", "meter-bar");
      const off = add(bar, "span", "meter-off");
      const peak = add(bar, "span", "meter-peak");
      const hold = add(bar, "span", "meter-hold");
      const dt = tip(add(this.rows, "dt", undefined, entry.positions[i]),
        TIPS.channel);
      const dd = add(this.rows, "dd");
      this.channels.push(this.channel(entry, i, { bar, off, peak, hold, dt,
        dd }));
    }
  }

  // Three or more: vertical bars in pairs (up to 16), or one dot each;
  // the values in the channels tab, a row each.
  buildMany(entry) {
    let group = null;
    let dots = null;
    if (this.mode === "v") {
      const scale = add(this.bars, "span", "meter-vscale");
      for (const d of [0, -20, -40, -60])
        add(scale, "span", undefined, String(d).replace("-", "−"))
          .style.bottom = `${percent(d)}%`;
    }
    const head = add(this.table, "tr");
    for (const [col, label] of [["ch", "ch"], ["level", "level"],
      ["peak", "peak"], ["rms", "RMS"], ["state", "state"]]) {
      const th = add(head, "th", `col-${col}`, label);
      th.dataset.col = col;
      if (TIPS[col])
        tip(th, TIPS[col]);
      if (col !== "level")
        th.addEventListener("click", () => this.sortBy(col));
    }
    // The ch column as wide as its longest name ("10 LFE2"), measured in
    // the table's font; the bars the rest.
    const ctx = document.createElement("canvas").getContext("2d");
    const style = getComputedStyle(this.table);
    ctx.font = `${style.fontSize} ${style.fontFamily}`;
    const longest = Math.max(ctx.measureText("ch").width,
      ...entry.positions.map((p, i) => ctx.measureText(/^\d+$/.test(p) ? p
        : `${i + 1} ${p}`).width));
    head.firstChild.style.width = `${Math.ceil(longest) + 8}px`;
    // Names that do not fit under narrow bars: every second one lower.
    const named = entry.positions.some((p) => !/^\d+$/.test(p));
    this.bars.classList.toggle("stagger", this.mode === "v" && named &&
      entry.shown > 10);
    for (let i = 0; i < entry.shown; i++) {
      const label = entry.positions[i];
      let bar, off, peak, hold, dot;
      if (this.mode === "v") {
        const pair = i > 0 && pairs(entry.positions[i - 1], label);
        const starts = !group || (!pair && (i + 1 < entry.shown &&
          pairs(label, entry.positions[i + 1]))) ||
          (group.dataset.pair === "1" && !pair);
        if (starts) {
          group = add(this.bars, "span", "meter-group");
          group.dataset.pair = i + 1 < entry.shown &&
            pairs(label, entry.positions[i + 1]) ? "1" : "";
        }
        const cell = add(group, "span", "meter-vcell");
        group.style.flexGrow = group.childElementCount;
        bar = add(cell, "span", "meter-bar vertical");
        off = add(bar, "span", "meter-off");
        peak = add(bar, "span", "meter-peak");
        hold = add(bar, "span", "meter-hold");
        add(cell, "span", "meter-label", label);
      } else {
        if (i % DOTS_PER_ROW === 0) {
          add(this.bars, "span", "meter-dots-label", String(i + 1));
          dots = add(this.bars, "span", "meter-dots");
        }
        dot = add(dots, "span", "meter-dot");
      }
      const target = bar ?? dot;
      target.addEventListener("click", () => this.handlers.channel?.(i));
      const tr = add(this.table, "tr");
      const cells = {};
      for (const col of ["ch", "level", "peak", "rms", "state"])
        cells[col] = add(tr, "td", `col-${col}`);
      cells.ch.textContent = /^\d+$/.test(label) ? label : `${i + 1} ${label}`;
      const row = add(cells.level, "span", "meter-bar");
      const rowBar = { bar: row, off: add(row, "span", "meter-off"),
        peak: add(row, "span", "meter-peak"),
        hold: add(row, "span", "meter-hold") };
      this.channels.push(this.channel(entry, i, { bar, off, peak, hold, dot,
        target, tr, cells, rowBar, dd: tr }));
    }
  }

  channel(entry, i, nodes) {
    return { ...nodes, label: entry.positions[i], held: null, heldAt: 0,
      clipAt: 0, rowPeak: null, rowPower: 0, rowWindows: 0 };
  }

  showLevels(levels) {
    const now = performance.now();
    this.channels.forEach((ch, i) => {
      const l = levels?.[i];
      // The newest window of the entry.
      const peak = l ? l.peak[l.peak.length - 1] : null;
      const rms = l ? l.rms[l.rms.length - 1] : null;
      if (peak !== null && (ch.held === null || peak >= ch.held)) {
        ch.held = peak;
        ch.heldAt = now;
      } else if (ch.held !== null && now - ch.heldAt > HOLD_MS) {
        ch.held -= FALL_DB_PER_S * (now - ch.heldAt - HOLD_MS) / 1000;
        ch.heldAt = now - HOLD_MS;
        if (peak !== null && peak > ch.held)
          ch.held = peak;
        if (ch.held <= FLOOR)
          ch.held = null;
      }
      if (l && l.clipped > 0)
        ch.clipAt = now;
      const fallen = (shown, value) => {
        const lower = shown === undefined || shown === null ? null
          : shown - BAR_FALL_DB_PER_S * (now - ch.shownAt) / 1000;
        if (value === null)
          return lower !== null && lower > FLOOR ? lower : null;
        return lower !== null && lower > value ? lower : value;
      };
      const barPeak = levels ? fallen(ch.barPeak, peak) : null;
      const barRms = levels ? Math.min(fallen(ch.barRms, rms) ?? FLOOR,
        barPeak ?? FLOOR) : null;
      ch.barPeak = barPeak;
      ch.barRms = barRms;
      ch.shownAt = now;
      this.draw(ch, barPeak, barRms, now);
      ch.level = l;
      // For the rows: the highest peak and the mean power since they were
      // last filled.
      if (l) {
        for (const v of l.peak)
          if (v !== null && (ch.rowPeak === null || v > ch.rowPeak))
            ch.rowPeak = v;
        for (const v of l.rms) {
          ch.rowPower += v === null ? 0 : 10 ** (v / 10);
          ch.rowWindows++;
        }
      }
    });
    // Folded: the loudest and the quietest (with one or two: each).
    if (this.minis) {
      const peaks = this.channels.map((ch) => ch.barPeak ?? null);
      const shown = peaks.length <= 2 ? peaks
        : [Math.max(...peaks.map((p) => p ?? FLOOR)),
          Math.min(...peaks.map((p) => p ?? FLOOR))];
      shown.forEach((p, i) => {
        if (this.minis[i])
          this.minis[i].style.left = `${percent(p)}%`;
      });
    }
    if (now - this.rowsAt >= ROWS_MS || !levels) {
      this.rowsAt = now;
      this.fillRows(levels);
      for (const ch of this.channels) {
        ch.rowPeak = null;
        ch.rowPower = 0;
        ch.rowWindows = 0;
      }
    }
  }

  // A channel's bar (solid to the RMS, paler to the peak, a line at the
  // held peak) or dot (its level band; pale while quiet).
  draw(ch, barPeak, barRms, now) {
    const clipping = now - ch.clipAt < 1000;
    if (ch.rowBar && !this.tableView.hidden)
      this.drawBar(ch.rowBar, ch.held, barPeak, barRms, clipping);
    if (ch.dot) {
      const quiet = barPeak === null || barPeak <= FLOOR;
      ch.dot.className = "meter-dot" + (quiet ? " quiet"
        : barPeak >= YELLOW ? " high" : "") + this.problemClass(ch);
      // Paler the quieter: a dot moves with its sound.
      ch.dot.style.setProperty("--level",
        quiet ? 1 : (0.35 + 0.65 * Math.min(1, percent(barPeak) / 70)));
      return;
    }
    if (ch.bar.classList.contains("vertical")) {
      ch.off.style.height = `${100 - percent(barPeak)}%`;
      ch.peak.style.bottom = `${percent(barRms)}%`;
      ch.peak.style.height = `${percent(barPeak) - percent(barRms)}%`;
      ch.hold.hidden = ch.held === null;
      ch.hold.style.bottom = `calc(${percent(ch.held)}% - 1px)`;
      ch.bar.className = "meter-bar vertical" + (clipping ? " clipping" : "") +
        this.problemClass(ch);
      return;
    }
    this.drawBar(ch, ch.held, barPeak, barRms, clipping);
  }

  // A horizontal bar: solid to the RMS, paler to the peak, the held peak.
  drawBar(b, held, barPeak, barRms, clipping) {
    b.off.style.left = `${percent(barPeak)}%`;
    b.peak.style.left = `${percent(barRms)}%`;
    b.peak.style.width = `${percent(barPeak) - percent(barRms)}%`;
    b.hold.hidden = held === null;
    b.hold.style.left = `calc(${percent(held)}% - 1px)`;
    b.bar.classList.toggle("clipping", clipping);
  }

  problemClass(ch) {
    const i = this.channels.indexOf(ch);
    return (this.problems.clip.has(i) ? " problem-clip" : "") +
      (this.problems.silent.has(i) ? " problem-silent" : "");
  }

  // The problems about this pad's channels: {silent, clip}, Sets of
  // channel numbers (from 0).
  setProblems(problems) {
    this.problems = problems;
    this.channels.forEach((ch) => {
      ch.tr?.classList.toggle("bad", this.problemClass(ch) !== "");
    });
    this.filterTable();
  }

  // The channels tab: rows in the order chosen (sorted when a column is
  // clicked, then kept while the values change).
  sortBy(col) {
    this.sort = { col, dir: this.sort.col === col ? -this.sort.dir : 1 };
    const value = (ch) => col === "ch" ? this.channels.indexOf(ch)
      : col === "state" ? (ch.tr.classList.contains("bad") ? 0 : 1)
      : (col === "peak" ? ch.shownPeak : ch.shownRms) ?? -Infinity;
    const sorted = [...this.channels].sort((a, b) =>
      (value(a) - value(b)) * this.sort.dir);
    for (const ch of sorted)
      this.table.append(ch.tr);
    for (const th of this.table.querySelectorAll("th"))
      th.classList.toggle("sorted", th.dataset.col === col);
  }

  filterTable() {
    const only = this.onlyProblems.checked;
    for (const ch of this.channels)
      if (ch.tr)
        ch.tr.hidden = only && !ch.tr.classList.contains("bad");
  }

  // Its row in the channels tab, scrolled to and marked.
  showChannel(i) {
    const ch = this.channels[i];
    if (!ch?.tr)
      return;
    if (ch.tr.hidden) {
      this.onlyProblems.checked = false;
      this.filterTable();
    }
    for (const c of this.channels)
      c.tr?.classList.toggle("picked", c === ch);
    ch.tr.scrollIntoView({ block: "center" });
  }

  // One row per channel: its level, or how long it has been silent, and
  // what clipped.
  fillRows(levels) {
    if (selectingIn(this.rows))
      return;
    this.channels.forEach((ch, i) => {
      const l = levels?.[i];
      let text;
      if (!l)
        text = "no samples";
      else if (l.silent_for !== null)
        text = `silent ${seconds(l.silent_for)}`;
      else
        text = `${db(ch.rowPeak)} / ${db(ch.rowWindows && ch.rowPower > 0
          ? 10 * Math.log10(ch.rowPower / ch.rowWindows) : null)} dBFS`;
      const clipped = l ? l.clipped_total : 0;
      if (ch.cells) {
        const rms = ch.rowWindows && ch.rowPower > 0
          ? 10 * Math.log10(ch.rowPower / ch.rowWindows) : null;
        ch.shownPeak = l ? ch.rowPeak : null;
        ch.shownRms = l ? rms : null;
        ch.cells.peak.textContent = l ? db(ch.rowPeak) : "";
        ch.cells.rms.textContent = l ? db(rms) : "";
        // A word; how long or how many in its explanation.
        ch.cells.state.textContent = !l ? "—" : l.silent_for !== null
          ? "silent" : clipped > 0 ? "clip" : "";
        tip(ch.cells.state, !l ? "No samples" : l.silent_for !== null
          ? `Silent for ${seconds(l.silent_for)}` : clipped > 0
          ? `${clipped.toLocaleString("en")} samples clipped since pinned`
          : "");
        tip(ch.target, `${ch.label}: ${text}` +
          (clipped > 0 ? ` · ${clipped} clipped` : ""));
        return;
      }
      ch.dd.textContent = text;
      if (clipped > 0)
        add(ch.dd, "span", "bad", ` · ${clipped} clipped`);
    });
  }
}
