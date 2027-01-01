// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// Pinned pads: a card with live values for each, anchored next to its pad
// or detached (fixed on screen). Pins are kept per pad path, so they come
// back after a reload or when the pad is created again.

import { chartKey } from "./chart-series.js";
import { AudioMeter } from "./meters.js";
import { PadEvents } from "./padevents.js";
import { PadMeta } from "./padmeta.js";
import { PictureView } from "./picture.js";
import { selectingIn, tip } from "./tooltip.js";
import { formatBytes, formatSpan, formatStamp, rawNs } from "./units.js";

const LABEL_MAX = 110;

const PINS_KEY = "pipeline-monitor.pins";
const SVG = "http://www.w3.org/2000/svg";
// Default place of an anchored card, from its pad.
const OFFSET = { dx: 16, dy: 16 };
// Dragging an anchored card further than this detaches it.
const DETACH = 100;

// [key, label, title]; an empty entry starts a new group.
const ROWS = [
  ["rate", "buffers/s", "Over the last second, or longer (up to 10 s) " +
    "until two buffers are in it"],
  ["bytes", "bytes/s", "Over the same time as buffers/s"],
  ["gaps", "gaps", "Time between buffers, min / avg / max, over the same " +
    "time as buffers/s"],
  ["age", "last buffer", "How long ago the last buffer passed the pad"],
  ["delay", "delay", "Clock time when the buffer passed the pad, against " +
    "its running time"],
  // Shown only when they apply (see extraRows in the handlers).
  ["path", "from"],
  ["av", "A/V"],
  [],
  ["pts", "PTS"],
  ["dts", "DTS"],
  ["duration", "duration"],
  ["running", "running time"],
  [],
  ["size", "size"],
  ["offset", "offset", "Frame or sample number for raw video or audio, " +
    "byte position for byte streams; set by the element that made the " +
    "buffer"],
  ["flags", "flags"],
  [],
  ["segment", "segment"],
  ["start", "start"],
  ["base", "base"],
  [],
  ["totals", "total", "Buffers and bytes since the pad was watched; each " +
    "buffer of a buffer list counts as one"],
  ["lists", "lists", "Buffer lists: several buffers pushed at once (RTP, " +
    "network), and how many buffers each holds on average. Their buffers " +
    "are already in the total above. Last values come from the last buffer " +
    "of a list"],
];

// Set by GStreamer for its own bookkeeping, not by the stream.
const HIDDEN_FLAGS = new Set(["tag-memory"]);

function add(parent, tag, cls, content) {
  const node = document.createElement(tag);
  if (cls)
    node.className = cls;
  if (content !== undefined)
    node.textContent = content;
  parent.appendChild(node);
  return node;
}

// Line icons in a 12×12 box, drawn like the graph.
const ICONS = {
  fold: '<path d="M3 4.5 6 7.5 9 4.5"/>',
  back: '<path d="M10 6H2.5M5.5 3 2.5 6 5.5 9"/>',
  close: '<path d="M3 3 9 9M9 3 3 9"/>',
  from: '<path d="M1 6h6M4.5 3.5 7 6 4.5 8.5M10 2.5v7"/>',
};

function button(parent, cls, icon, title) {
  const b = add(parent, "button", cls);
  b.type = "button";
  b.title = title;
  b.innerHTML = `<svg viewBox="0 0 12 12" aria-hidden="true">${ICONS[icon]}` +
    "</svg>";
  return b;
}

function load(key) {
  if (!key)
    return [];
  try {
    return JSON.parse(localStorage.getItem(key)) || [];
  } catch {
    return [];
  }
}

function late(delay, unit) {
  if (delay === null || delay === undefined)
    return "—";
  return `${formatSpan(Math.abs(delay), unit)} ${delay >= 0 ? "late" : "early"}`;
}

// Several spans, with the unit written once when they share it.
function spans(values, unit) {
  const parts = values.map((v) => formatSpan(v, unit));
  const units = parts.map((p) => p.split(" ")[1]);
  if (units.every((u) => u === units[0]))
    return `${parts.map((p) => p.split(" ")[0]).join(" / ")} ${units[0]}`;
  return parts.join(" / ");
}

// Cards for pinned pads. Subclasses (ElementPins) change what a card is
// bound to and what it shows; placing, dragging and folding are shared.
// A pad card's audio channels and picture brightness, chartable.
function chartMedia(pin) {
  const keys = (kind, i, fields) => fields.map((f) => chartKey(kind,
    pin.path, i, f)).join("\n");
  if (pin.rawAudio)
    pin.audio?.channels.forEach((ch, i) => {
      ch.dd.dataset.chart = keys("audio", i, ["peak", "rms"]);
    });
  if (pin.picture && pin.rawVideo)
    pin.picture.cells.brightness.dataset.chart = keys("video", 0,
      ["brightness_avg", "brightness_max"]);
}

export class Pins {
  // handlers: send(command), portPoint(target) -> {x, y} or null,
  // highlight(target or null), reveal(target), changed(). A target is
  // "p<id>" for a pad, "e<id>" for an element.
  constructor(layer, lines, handlers, key = PINS_KEY, noun = "pad") {
    this.layer = layer;
    this.lines = lines;
    this.handlers = handlers;
    this.key = key;
    this.noun = noun;
    this.unit = "auto";
    this.hovered = null;
    this.pins = new Map();
    for (const saved of load(key))
      this.create(saved);
  }

  target(pin) {
    return `p${pin.id}`;
  }

  watch(pin) {
    this.handlers.send({ type: "watch-pad", pad: pin.id });
  }

  unwatch(pin) {
    this.handlers.send({ type: "unwatch-pad", pad: pin.id });
  }

  // What is remembered of a pin.
  saved(pin) {
    const { path, detached, x, y, dx, dy, folded, from, tab, filter } = pin;
    return { path, detached, x, y, dx, dy, folded, from, tab, filter };
  }

  save() {
    if (!this.key)
      return;
    const list = [...this.pins.values()].map((pin) => this.saved(pin));
    try {
      localStorage.setItem(this.key, JSON.stringify(list));
    } catch {
      // Storage may be unavailable; pins still work for this session.
    }
  }

  create(saved) {
    const pin = {
      ...OFFSET, detached: false, x: 0, y: 0, folded: false, tab: "live",
      filter: "all", ...saved,
      id: null, sent: false, gone: false, stats: null, video: false,
      // A new card gets a place free of other cards when first drawn; a
      // remembered one keeps its own.
      fresh: !(saved && "dx" in saved),
    };
    this.buildCard(pin);
    this.pins.set(pin.path, pin);
    return pin;
  }

  has(path) {
    return this.pins.has(path);
  }

  // Port ids ("p12") of pinned pads, for the graph.
  ports() {
    return new Set([...this.pins.values()].filter((p) => p.id !== null)
      .map((p) => this.target(p)));
  }

  // The live values of a pinned pad, for its tooltip.
  statsFor(id) {
    const pin = [...this.pins.values()].find((p) => p.id === id);
    return pin && !pin.gone ? pin.stats : null;
  }

  toggle(path) {
    const pin = this.pins.get(path);
    if (pin) {
      this.unpin(pin);
      return;
    }
    this.create({ path });
    this.save();
    this.handlers.changed();
  }

  unpin(pin) {
    if (pin.sent && pin.id !== null)
      this.unwatch(pin);
    if (this.hovered === pin)
      this.hover(null);
    pin.card.remove();
    this.pins.delete(pin.path);
    this.save();
    this.handlers.changed();
  }

  // A new connection knows nothing of our pads.
  // A new connection (maybe a new program): no values of the old one.
  connected() {
    for (const pin of this.pins.values()) {
      pin.sent = false;
      // Found again by its path in the new graph.
      pin.id = null;
      pin.stats = null;
      pin.gone = false;
      if (pin.rates)
        pin.rates = new Map();
      pin.audio?.clear();
      pin.picture?.clear();
      pin.events?.clear();
      pin.meta?.clear();
      this.fill(pin);
    }
    this.place();
  }

  buildMedia(pin, head) {
    pin.audio = new AudioMeter(pin.card, head, {
      // A bar or dot clicked: its row in the channels tab.
      channel: (i) => {
        pin.events.show("channels");
        pin.audio.showChannel(i);
      },
      // Three channels or more: the channels tab.
      layout: (many) => pin.events?.setAvailable("channels", many),
    });
    pin.audio.attachMini(pin.summary);
    pin.picture = new PictureView(pin.card, head);
    pin.events = new PadEvents(pin, head, () => {
      this.save();
      this.fill(pin);
      this.place();
    });
    pin.events.addTab("channels", pin.audio.tableView,
      () => pin.events.size(pin.audio.tableList));
    // Right after "live".
    pin.events.bar.insertBefore(pin.events.tabs.channels,
      pin.events.tabs.events);
    pin.meta = new PadMeta(pin, pin.events);
  }

  // The problems (unmuted findings) about channels of pinned audio pads:
  // their bars, dots and rows get a border.
  setChannelProblems(list) {
    for (const pin of this.pins.values()) {
      if (!pin.audio)
        continue;
      const element = pin.path.split(":")[0];
      const silent = new Set();
      const clip = new Set();
      for (const f of list)
        if (f.path === element && Array.isArray(f.channels)) {
          const kind = f.id.split(":")[0];
          for (const c of f.channels)
            (kind === "clipping" ? clip : silent).add(c);
        }
      pin.audio.setProblems({ silent, clip });
    }
  }

  // A "metadata" message.
  applyMeta(message) {
    for (const entry of Array.isArray(message?.metadata) ? message.metadata
      : []) {
      const pin = [...this.pins.values()].find((p) => p.id === entry?.pad);
      pin?.meta?.apply(entry);
    }
    this.place();
  }

  // Ages ("last 12 s ago") on the metadata tabs shown.
  tickMeta() {
    for (const pin of this.pins.values())
      if (pin.tab === "metadata")
        pin.meta?.render();
  }

  // A "pad-events" message.
  applyEvents(message) {
    for (const entry of Array.isArray(message?.pads) ? message.pads : []) {
      const pin = [...this.pins.values()].find((p) => p.id === entry?.pad);
      pin?.events?.apply(entry.entries);
    }
    this.place();
  }

  // A recording at one moment: every "pad-events" message up to it.
  showEvents(messages) {
    const byPad = new Map();
    for (const message of messages)
      for (const entry of Array.isArray(message?.pads) ? message.pads : [])
        if (Array.isArray(entry?.entries))
          byPad.set(entry.pad, [...byPad.get(entry.pad) ?? [],
            ...entry.entries]);
    for (const pin of this.pins.values())
      pin.events?.replace(byPad.get(pin.id) ?? []);
    this.place();
  }

  // A "video" message.
  applyVideo(message) {
    let resized = false;
    for (const entry of message.video) {
      const pin = [...this.pins.values()].find((p) => p.id === entry.pad);
      if (pin?.picture) {
        resized = pin.picture.apply(entry) || resized;
        chartMedia(pin);
      }
    }
    if (resized)
      this.place();
  }

  // An "audio" message.
  applyAudio(message) {
    let resized = false;
    for (const entry of message.audio) {
      const pin = [...this.pins.values()].find((p) => p.id === entry.pad);
      if (pin?.audio) {
        resized = pin.audio.apply(entry, pin.folded) || resized;
        chartMedia(pin);
      }
    }
    if (resized)
      this.place();
  }

  // Matches pins to a new graph; found: Map path -> {id, caps}.
  sync(found) {
    for (const pin of this.pins.values()) {
      const entry = found.get(pin.path);
      if (!entry) {
        if (pin.id !== null)
          this.setGone(pin);
        continue;
      }
      pin.video = (entry.caps || "").startsWith("video/");
      pin.rawAudio = (entry.caps || "").startsWith("audio/x-raw");
      pin.rawVideo = (entry.caps || "").startsWith("video/x-raw");
      if (entry.id !== pin.id) {
        if (pin.sent && pin.id !== null)
          this.unwatch(pin);
        pin.audio?.clear();
        pin.picture?.clear();
        pin.events?.clear();
        pin.meta?.clear();
        pin.id = entry.id;
        pin.sent = false;
      }
      if (!pin.sent) {
        this.watch(pin);
        pin.sent = true;
      }
    }
  }

  setGone(pin) {
    pin.gone = true;
    pin.sent = false;
    pin.id = null;
    pin.audio?.clear();
    pin.picture?.clear();
    this.fill(pin);
  }

  // Replaces every card, e.g. with the pins saved in a recording.
  replaceAll(saved) {
    for (const pin of this.pins.values())
      pin.card.remove();
    this.pins.clear();
    this.hovered = null;
    for (const s of saved)
      this.create(s);
    this.place();
  }

  // The values of a recording at one moment: a "pads" message, or null
  // before the first one. Unlike apply(), cards without an entry go blank.
  // media: the newest "audio", "video" and "metadata" messages up to the
  // moment, kept: which of them the recording has at all, at: the moment.
  showStats(message, media = {}) {
    const find = (m, key, pin) => Array.isArray(m?.[key])
      ? m[key].find((e) => e?.pad === pin.id) : undefined;
    for (const pin of this.pins.values()) {
      const entry = message?.pads?.find((e) => e.pad === pin.id);
      pin.gone = Boolean(entry?.gone);
      pin.stats = entry && !entry.gone ? entry : null;
      const audio = pin.stats && find(media.audio, "audio", pin);
      if (pin.audio && audio) {
        pin.audio.apply(audio, pin.folded);
        chartMedia(pin);
        // A moment of a recording: it does not go stale.
        clearTimeout(pin.audio.stale);
      } else if (pin.audio && pin.rawAudio && pin.stats && !media.kept?.audio) {
        pin.audio.showReason("Audio levels are not kept in this recording.");
      } else {
        pin.audio?.clear();
      }
      const video = pin.stats && find(media.video, "video", pin);
      if (pin.picture && video) {
        pin.picture.apply(video);
        chartMedia(pin);
        clearTimeout(pin.picture.stale);
      } else if (pin.picture && pin.rawVideo && pin.stats) {
        pin.picture.showReason(media.kept?.video
          ? "No picture at this moment."
          : "Pictures are kept with record-pictures=on.");
      } else {
        pin.picture?.clear();
      }
      const meta = pin.stats && find(media.metadata, "metadata", pin);
      if (pin.meta && meta)
        pin.meta.replace([meta], (media.at - media.metadata.time) / 1000);
      else
        pin.meta?.clear();
      this.fill(pin);
    }
    this.place();
  }

  // A "pads" message.
  apply(stats) {
    for (const entry of stats.pads) {
      const pin = [...this.pins.values()].find((p) => p.id === entry.pad);
      if (!pin)
        continue;
      if (entry.gone) {
        this.setGone(pin);
        continue;
      }
      pin.gone = false;
      pin.stats = entry;
      this.fill(pin);
    }
    // Cards change size with their values.
    this.place();
  }

  setUnit(unit) {
    this.unit = unit;
    for (const pin of this.pins.values())
      this.fill(pin);
  }

  buildCard(pin) {
    const card = add(this.layer, "div", "pin-card");
    pin.card = card;
    const head = add(card, "div", "pin-head");
    const name = pin.path.split("/").pop();
    add(head, "span", "pin-title", name).title =
      `${pin.path}\nClick to show the ${this.noun}, drag to move`;
    pin.summary = add(head, "span", "pin-summary");
    const fold = button(head, "pin-fold", "fold", "Fold");
    if (this.handlers.pickFrom) {
      const from = button(head, "pin-from", "from",
        "Measure from…: click another pad");
      from.addEventListener("click", () => this.handlers.pickFrom(pin));
    }
    const anchor = button(head, "pin-anchor", "back",
      `Back to its ${this.noun}`);
    const close = button(head, "pin-close", "close", "Unpin");
    pin.note = add(card, "div", "pin-note", "waiting for data…");
    pin.rows = add(card, "dl", "pin-rows");
    this.buildRows(pin, pin.rows);
    this.buildMedia?.(pin, head);

    fold.addEventListener("click", () => {
      pin.folded = !pin.folded;
      // The small bars at once, also when no levels come (a paused
      // recording).
      pin.audio?.setFolded(pin.folded);
      this.save();
      this.fill(pin);
      this.place();
    });
    anchor.addEventListener("click", () => {
      pin.detached = false;
      Object.assign(pin, OFFSET);
      this.save();
      this.fill(pin);
      this.place();
    });
    close.addEventListener("click", () => this.unpin(pin));
    card.addEventListener("pointerenter", () => this.hover(pin));
    card.addEventListener("pointerleave", () => this.hover(null));
    this.setupDrag(pin, head);
    this.fill(pin);
  }

  buildRows(pin, dl) {
    pin.cells = {};
    pin.labels = {};
    let group = false;
    for (const [key, label, title] of ROWS) {
      if (!key) {
        group = true;
        continue;
      }
      const dt = add(dl, "dt", group ? "group" : undefined, label);
      tip(dt, title);
      pin.labels[key] = dt;
      pin.cells[key] = add(dl, "dd", group ? "group" : undefined);
      group = false;
    }
  }

  // Rows that depend on other pins: time from another pad, A/V sync.
  fillExtra(pin) {
    const extra = this.handlers.extraRows?.(pin) || {};
    for (const key of ["path", "av"]) {
      const row = extra[key];
      pin.labels[key].hidden = pin.cells[key].hidden = !row;
      if (!row)
        continue;
      pin.labels[key].textContent = row.label;
      tip(pin.labels[key], row.labelTitle);
      pin.cells[key].textContent = row.text;
      tip(pin.cells[key], row.title);
      if (row.chart)
        pin.cells[key].dataset.chart = row.chart;
      else
        delete pin.cells[key].dataset.chart;
    }
  }

  hover(pin) {
    this.hovered = pin;
    this.handlers.highlight(pin && pin.id !== null ? this.target(pin) : null);
    this.place();
  }

  setupDrag(pin, head) {
    let drag = null;

    head.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 || e.target.closest("button"))
        return;
      drag = { x: e.clientX, y: e.clientY, moved: false,
        left: pin.card.offsetLeft, top: pin.card.offsetTop,
        dx: pin.dx, dy: pin.dy };
      head.setPointerCapture(e.pointerId);
    });
    // A drag whose release never came (the browser cancelled it, or the
    // button was let go elsewhere) ends here, not on the next click.
    const end = () => {
      if (drag?.moved)
        this.save();
      drag = null;
    };
    head.addEventListener("pointercancel", end);
    head.addEventListener("lostpointercapture", end);
    head.addEventListener("pointermove", (e) => {
      if (!drag)
        return;
      if (e.pointerType === "mouse" && e.buttons === 0) {
        end();
        return;
      }
      const mx = e.clientX - drag.x;
      const my = e.clientY - drag.y;
      if (!drag.moved && Math.hypot(mx, my) < 4)
        return;
      drag.moved = true;
      if (pin.detached) {
        // Dragged: down only as far as its title row shows above a bottom
        // panel.
        const headH = head.offsetHeight || 28;
        pin.x = drag.left + mx;
        pin.y = Math.min(drag.top + my, this.layer.clientHeight - headH);
      } else {
        pin.dx = drag.dx + mx;
        pin.dy = drag.dy + my;
        if (Math.hypot(pin.dx - OFFSET.dx, pin.dy - OFFSET.dy) > DETACH) {
          // Stays where this move put it: from here on its place is on the
          // screen.
          this.place();
          pin.x = pin.card.offsetLeft;
          pin.y = pin.card.offsetTop;
          pin.detached = true;
          // Carries on from where the card is now.
          drag = { ...drag, x: e.clientX, y: e.clientY,
            left: pin.card.offsetLeft, top: pin.card.offsetTop };
          this.fill(pin);
        }
      }
      this.place();
    });
    head.addEventListener("pointerup", () => {
      if (drag && !drag.moved && pin.id !== null) {
        drag = null;
        this.handlers.reveal(this.target(pin));
      }
      end();
    });
  }

  // Writes the latest values into the card.
  // One label width for all the card's rows (picture or audio, and its own).
  // Measured only when the labels shown change (layout is costly).
  alignLabels(pin) {
    const shown = [...pin.card.querySelectorAll(".pin-rows > dt")]
      .filter((dt) => !dt.closest("[hidden]"));
    const names = shown.map((dt) => dt.textContent).join("\n") +
      (pin.folded ? "\nfolded" : "");
    if (names === pin.labelNames)
      return;
    pin.labelNames = names;
    const range = document.createRange();
    let width = 0;
    for (const dt of shown) {
      if (!dt.getClientRects().length)
        continue;
      range.selectNodeContents(dt);
      width = Math.max(width, range.getBoundingClientRect().width +
        (dt.classList.contains("field") ? 10 : 0));
    }
    // Not laid out (another tab, not drawn yet): measured next time.
    if (!width) {
      pin.labelNames = null;
      pin.card.style.removeProperty("--label-w");
      return;
    }
    // Longer labels are cut (their tooltip has them): values keep room.
    pin.card.style.setProperty("--label-w",
      `${Math.min(Math.ceil(width), LABEL_MAX)}px`);
  }

  fill(pin) {
    const card = pin.card;
    const s = pin.stats;
    card.classList.toggle("detached", pin.detached);
    card.classList.toggle("folded", pin.folded);
    card.classList.toggle("gone", pin.gone);
    card.querySelector(".pin-fold").title = pin.folded ? "Unfold" : "Fold";
    const from = card.querySelector(".pin-from");
    if (from) {
      from.setAttribute("aria-pressed", String(Boolean(pin.from ||
        pin.picking)));
      from.title = pin.picking ? "Click the pad to measure from · click " +
        "here to cancel" : pin.from ? `Measuring from ${pin.from.split("/")
        .pop()} · click to stop` : "Measure from…: click another pad";
    }
    pin.note.hidden = !pin.gone && Boolean(s);
    pin.note.textContent = pin.gone
      ? (s ? `${this.noun} is gone, last values:` : `${this.noun} is gone`)
      : "waiting for data…";
    // No values (yet, or at this moment of a recording): no old ones.
    if (pin.rows)
      pin.rows.hidden = !s;
    if (!s) {
      pin.summary.textContent = "";
      return;
    }
    if (selectingIn(pin.rows))
      return;
    this.fillRows(pin);
    this.alignLabels(pin);
  }

  fillRows(pin) {
    const s = pin.stats;
    const unit = this.unit;
    const c = pin.cells;

    const set = (key, content, title = "") => {
      c[key].textContent = content;
      tip(c[key], title);
    };
    const w = s.window;
    const l = s.last;
    // The window grows for sparse streams; say over how long.
    const over = w && w.seconds > 1.5 ? ` (${Math.round(w.seconds)} s)` : "";
    const fps = pin.video && w?.buffers_per_s > 0 ? " ≈ fps" : "";
    const rate = w ? `${w.buffers_per_s.toFixed(1)}${fps}` +
      over : "—";
    set("rate", rate);
    set("bytes", w ? `${formatBytes(w.bytes_per_s)}/s` : "—");
    const gaps = w ? [w.gap_min, w.gap_avg, w.gap_max] : [];
    set("gaps", w && w.gap_avg !== null ? spans(gaps, unit) : "—",
      gaps.map(rawNs).join(" / "));
    set("age", l ? `${formatSpan(l.age, unit)} ago` : "—",
      l ? rawNs(l.age) : "");
    set("delay", l ? late(l.delay, unit) : "—", l ? rawNs(l.delay) : "");
    // Chartable: these values over time.
    for (const [key, fields] of [["rate", ["buffers_per_s"]],
      ["bytes", ["bytes_per_s"]], ["gaps", ["gap_min", "gap_avg", "gap_max"]],
      ["delay", ["delay"]], ["pts", ["pts"]], ["dts", ["dts"]],
      ["duration", ["duration"]], ["running", ["running_time"]],
      ["size", ["size"]], ["totals", ["buffers", "bytes"]]])
      c[key].dataset.chart = fields.map((f) => chartKey("pad", pin.path, 0,
        f)).join("\n");
    set("pts", l ? formatStamp(l.pts, unit, true) : "—",
      l ? rawNs(l.pts) : "");
    set("dts", l ? formatStamp(l.dts, unit, true) : "—",
      l ? rawNs(l.dts) : "");
    set("duration", l ? formatSpan(l.duration, unit) : "—",
      l ? rawNs(l.duration) : "");
    set("running", l ? formatStamp(l.running_time, unit, true) : "—",
      l ? rawNs(l.running_time) : "");
    set("size", l ? formatBytes(l.size) : "—", l ? `${l.size} bytes` : "");
    set("offset", l && l.offset !== null
      ? `${l.offset}${l.offset_end !== null ? ` – ${l.offset_end}` : ""}` : "—");
    const flags = l ? l.flags.filter((f) => !HIDDEN_FLAGS.has(f)) : [];
    set("flags", flags.length ? flags.join(", ") : "—");
    const seg = s.segment;
    const time = seg?.format === "time";
    const segValue = (n) => (time ? formatStamp(n, unit, true) : (n ?? "—"));
    set("segment", seg ? `${seg.format}${seg.rate === 1 ? ""
      : `, rate ${seg.rate}`}` : "—");
    set("start", seg ? segValue(seg.start) : "—", time ? rawNs(seg.start) : "");
    set("base", seg ? segValue(seg.base) : "—", time ? rawNs(seg.base) : "");
    set("totals", `${s.buffers} buffers, ${formatBytes(s.bytes)}`,
      `${s.bytes} bytes`);
    set("lists", s.lists ? `${s.lists}, ~${(s.list_buffers / s.lists)
      .toFixed(1)} buffers each` : "—");
    this.fillExtra(pin);
    pin.summary.textContent = pin.folded
      ? `${w ? w.buffers_per_s.toFixed(1) : "—"}/s · ${l ? late(l.delay, unit)
        : "—"}` : "";
  }

  // Puts every card in place and draws the lines to the pads. Called after
  // each render and whenever the graph is panned or zoomed.
  place() {
    const width = this.layer.clientWidth;
    const height = this.layer.clientHeight;
    this.lines.replaceChildren();
    for (const pin of this.pins.values()) {
      const card = pin.card;
      const point = pin.id !== null ? this.handlers.portPoint(this.target(pin))
        : null;
      if (point)
        pin.lastPoint = point;
      // A gone pad's card stays where the pad was; a pad that is only not
      // drawn (collapsed bin, other pipeline) hides its card.
      const at = point || (pin.gone ? pin.lastPoint : null);
      // A detached card stays while its pad exists, drawn or not; not when
      // there is no such pad (yet, in a recording).
      if (pin.detached ? pin.id === null && !pin.gone : !at) {
        card.hidden = true;
        continue;
      }
      card.hidden = false;
      // Placed once it has its values: a pad's card grows when they come.
      if (pin.fresh && !pin.detached && (pin.props || pin.stats)) {
        this.findPlace(pin, at, width, height);
        pin.fresh = false;
        this.save();
      }
      let left = pin.detached ? pin.x : at.x + pin.dx;
      let top = pin.detached ? pin.y : at.y + pin.dy;
      if (pin.detached) {
        // Kept on screen when the window gets smaller, its title row in the
        // window; a bottom panel raised over it does not move it (it is
        // under the panel until that is lowered again).
        const head = card.querySelector(".pin-head")?.offsetHeight ?? 28;
        const below = window.innerHeight - this.layer.getBoundingClientRect()
          .top;
        left = Math.max(0, Math.min(left, width - card.offsetWidth));
        top = Math.max(0, Math.min(top, below - head));
      } else {
        // Inside the view across (a narrow screen), the line still to its
        // pad.
        left = Math.max(0, Math.min(left, width - card.offsetWidth));
      }
      card.style.left = `${left}px`;
      card.style.top = `${top}px`;
      if (point && (!pin.detached || this.hovered === pin))
        this.line(point, left, top, card, pin.detached);
    }
  }

  // Where a new card covers no placed card: the usual place next to its
  // pad, or beside, above or below a card in the way, whichever is nearest
  // the usual place; inside the view across, its title row visible.
  findPlace(pin, at, width, height) {
    const w = pin.card.offsetWidth;
    const h = pin.card.offsetHeight;
    const gap = 8;
    const others = [...this.pins.values()].filter((p) => p !== pin &&
      !p.fresh && !p.card.hidden).map((p) => ({ left: p.card.offsetLeft,
      top: p.card.offsetTop, right: p.card.offsetLeft + p.card.offsetWidth,
      bottom: p.card.offsetTop + p.card.offsetHeight }));
    const usual = { left: at.x + OFFSET.dx, top: at.y + OFFSET.dy };
    const candidates = [usual];
    for (const o of others)
      candidates.push({ left: o.right + gap, top: usual.top },
        { left: o.left - gap - w, top: usual.top },
        { left: usual.left, top: o.bottom + gap },
        { left: usual.left, top: o.top - gap - h });
    const fits = ({ left, top }) => left >= 0 && left + w <= width &&
      top >= 0 && top + 40 <= height && others.every((o) =>
      left + w + gap <= o.left || left >= o.right + gap ||
        top + h + gap <= o.top || top >= o.bottom + gap);
    const distance = (c) => Math.hypot(c.left - usual.left,
      c.top - usual.top);
    const best = candidates.filter(fits).sort((a, b) =>
      distance(a) - distance(b))[0] || usual;
    pin.dx = best.left - at.x;
    pin.dy = best.top - at.y;
  }

  // From the pad to the nearest point of the card.
  line(point, left, top, card, dashed) {
    const x = Math.max(left, Math.min(point.x, left + card.offsetWidth));
    const y = Math.max(top, Math.min(point.y, top + card.offsetHeight));
    const l = document.createElementNS(SVG, "line");
    l.setAttribute("x1", point.x);
    l.setAttribute("y1", point.y);
    l.setAttribute("x2", x);
    l.setAttribute("y2", y);
    l.setAttribute("class", dashed ? "pin-line dashed" : "pin-line");
    this.lines.appendChild(l);
  }
}

const ELEMENT_PINS_KEY = "pipeline-monitor.element-pins";
// Readings (4 per second) a number must only grow before it counts as a
// counter and gets a rate.
const COUNTER_SAMPLES = 8;

function isStructure(v) {
  return v !== null && typeof v === "object" && "structure" in v;
}

// Cards for pinned element properties: one card per element, one row per
// property, the fields of a structure below it. Numbers that keep growing
// (counters) also show how fast they grow.
// More rows than this in one structure: shown in a box that scrolls.
const BOX_ROWS = 8;

export class ElementPins extends Pins {
  // texts: {valueText(value), propertyText(property), isTime(property)}.
  constructor(layer, lines, handlers, texts, key = ELEMENT_PINS_KEY) {
    super(layer, lines, handlers, key, "element");
    this.texts = texts;
  }

  // Elements have no audio of their own.
  buildMedia() {}

  target(pin) {
    return `e${pin.id}`;
  }

  watch(pin) {
    for (const property of pin.props)
      this.handlers.send({ type: "watch-property", element: pin.id, property });
  }

  unwatch(pin) {
    for (const property of pin.props)
      this.handlers.send({ type: "unwatch-property", element: pin.id,
        property });
  }

  saved(pin) {
    return { ...super.saved(pin), props: pin.props };
  }

  create(saved) {
    return super.create({ props: [], ...saved });
  }

  hasProperty(path, property) {
    return this.pins.get(path)?.props.includes(property) ?? false;
  }

  // Pins or unpins one property; the card goes with its last property.
  toggleProperty(path, property) {
    const pin = this.pins.get(path);
    if (!pin) {
      this.create({ path, props: [property] });
    } else if (pin.props.includes(property)) {
      if (pin.props.length === 1) {
        this.unpin(pin);
        return;
      }
      if (pin.sent && pin.id !== null)
        this.handlers.send({ type: "unwatch-property", element: pin.id,
          property });
      pin.props = pin.props.filter((p) => p !== property);
      this.fill(pin);
    } else {
      pin.props.push(property);
      if (pin.sent && pin.id !== null)
        this.handlers.send({ type: "watch-property", element: pin.id,
          property });
      this.fill(pin);
    }
    this.save();
    this.handlers.changed();
  }

  // A "properties" message.
  apply(message) {
    for (const entry of message.elements) {
      const pin = [...this.pins.values()].find((p) => p.id === entry.element);
      if (!pin)
        continue;
      if (entry.gone) {
        this.setGone(pin);
        continue;
      }
      pin.gone = false;
      pin.stats = { ...entry, time: message.time };
      this.fill(pin);
    }
    this.place();
  }

  // A recording's property values at one moment ({time, elements}).
  // Rates start again: the slider jumps.
  showStats(message) {
    for (const pin of this.pins.values()) {
      const entry = message.elements.find((e) => e.element === pin.id);
      pin.gone = false;
      pin.stats = entry ? { ...entry, time: message.time } : null;
      pin.rates = new Map();
      this.fill(pin);
    }
    this.place();
  }

  buildRows(pin, dl) {
    pin.dl = dl;
    pin.rates = new Map();
    pin.rowKeys = "";
  }

  // The value as text, with "+n/s" for a counter: a number that has only
  // grown for COUNTER_SAMPLES readings (a level that goes up and down is
  // not one).
  withRate(pin, key, value, time, text = this.texts.valueText(value)) {
    if (typeof value !== "number")
      return text;
    const prev = pin.rates.get(key);
    const state = { v: value, t: time, counter: !prev || (prev.counter &&
      value >= prev.v), samples: (prev?.samples ?? 0) + 1,
    rate: prev?.rate ?? null };
    if (prev && prev.counter && state.counter && time > prev.t &&
        value > prev.v)
      state.rate = (value - prev.v) / ((time - prev.t) / 1e6);
    else if (prev && value === prev.v && prev.rate !== null)
      state.rate = prev.rate * 0.5;
    pin.rates.set(key, state);
    return state.counter && state.samples >= COUNTER_SAMPLES &&
      state.rate !== null && state.rate >= 0.05
      ? `${text} (+${state.rate.toFixed(1)}/s)` : text;
  }

  // A box of rows that scrolls (items: {heading} or {label, text, title}):
  // built again only when its labels change, otherwise its values are set
  // in place, so the scroll position stays.
  fillBox(cell, items) {
    const labels = items.map((i) => i.heading ?? `· ${i.label}`).join("\n");
    if (cell.dataset.labels !== labels) {
      cell.dataset.labels = labels;
      cell.replaceChildren();
      cell.values = [];
      let list = null;
      for (const i of items) {
        if (i.heading !== undefined) {
          add(cell, "div", "pin-box-heading", i.heading);
          list = null;
          continue;
        }
        list ??= add(cell, "dl", "pin-box-list");
        tip(add(list, "dt", undefined, i.label), i.title);
        cell.values.push(add(list, "dd"));
      }
    }
    items.filter((i) => i.heading === undefined)
      .forEach((i, n) => {
        cell.values[n].textContent = i.text;
        if (i.chart)
          cell.values[n].dataset.chart = i.chart;
      });
  }

  fillRows(pin) {
    const v = pin.stats;
    const found = new Map((v.properties || []).map((p) => [p.name, p]));
    const rows = [];
    for (const name of pin.props) {
      const p = found.get(name);
      if (!p || p.not_answering || v.not_answering === name) {
        rows.push({ key: name, label: name, prop: name,
          text: p || v.not_answering === name ? "not answering" : "—" });
        continue;
      }
      if (p.value && typeof p.value === "object" &&
          typeof p.value.sdp === "string") {
        // A session description: its type, then its groups and their
        // attributes, in a box.
        rows.push({ key: name, label: name, prop: name, title: p.blurb,
          text: p.value.sdp_type ?? "" });
        const items = [];
        for (const g of this.texts.sdpGroups(p.value.sdp)) {
          items.push({ heading: g.title });
          for (const [k, values] of g.rows)
            items.push({ label: k, text: values.join("\n"),
              title: values.some((t) => t.includes("(hidden)"))
                ? this.texts.hiddenTip : undefined });
        }
        rows.push({ key: `${name}.box`, box: items });
      } else if (isStructure(p.value)) {
        rows.push({ key: name, label: name, prop: name, text: "",
          title: `${p.blurb}\n${p.value.structure}` });
        const fields = Object.entries(p.value.fields).map(([field, fv]) => ({
          key: `${name}.${field}`, label: field, field: true,
          chart: typeof fv === "number" ? chartKey("prop", pin.path, 0,
            `${name}.${field}`) : null,
          text: isStructure(fv) ? fv.structure
            : this.withRate(pin, `${name}.${field}`, fv, v.time) }));
        // Many fields (a stats structure): in a box, so the card stays
        // its size.
        if (fields.length > BOX_ROWS)
          rows.push({ key: `${name}.box`, box: fields });
        else
          rows.push(...fields);
      } else if (this.texts.isTime(p)) {
        rows.push({ key: name, label: name, prop: name, title: p.blurb,
          text: this.texts.propertyText(p),
          chart: typeof p.value === "number" ? chartKey("prop", pin.path, 1,
            name) : null });
      } else {
        rows.push({ key: name, label: name, prop: name, title: p.blurb,
          text: this.withRate(pin, name, p.value, v.time),
          chart: typeof p.value === "number" ? chartKey("prop", pin.path, 0,
            name) : null });
      }
    }

    // Rebuilt only when the rows change, so hover texts stay.
    const keys = rows.map((r) => r.key).join("\n");
    if (keys !== pin.rowKeys) {
      pin.rowKeys = keys;
      pin.dl.replaceChildren();
      pin.cells = {};
      for (const r of rows) {
        if (r.box) {
          pin.cells[r.key] = add(pin.dl, "dd", "pin-box");
          continue;
        }
        const cls = r.field ? "field" : undefined;
        const dt = add(pin.dl, "dt", cls, r.label);
        tip(dt, r.title);
        if (r.prop) {
          const x = button(dt, "pin-prop-close", "close", "Unpin this property");
          x.addEventListener("click", () => this.toggleProperty(pin.path,
            r.prop));
        }
        pin.cells[r.key] = add(pin.dl, "dd", cls);
      }
    }
    for (const r of rows) {
      if (r.box)
        this.fillBox(pin.cells[r.key], r.box);
      else {
        pin.cells[r.key].textContent = r.text;
        if (r.chart)
          pin.cells[r.key].dataset.chart = r.chart;
      }
    }
  }
}
