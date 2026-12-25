// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// The events and queries that passed a pinned pad: the card's "events" tab.
// Newest first; a seek with its flush and new segment, and the caps and
// allocation exchanged at the start, are shown as one entry each.

import { parseCaps, summarizeCaps } from "./caps.js";
import { selectingIn, tip } from "./tooltip.js";
import { formatBytes, formatSpan } from "./units.js";

// As many as the program keeps per pad.
const MAX = 200;
// The list is never shorter than this (small cards: audio, data); the
// card's height before its live height is known (opened on this tab).
const MIN_LIST = 200;
const DEFAULT_HEIGHT = 420;
const FILTERS = [["all", "all"], ["events", "events"], ["queries", "queries"],
  ["refused", "refused"], ["noqos", "no qos"]];
// What is exchanged while the format is agreed on.
const NEGOTIATION = new Set(["query caps", "query accept-caps", "event caps",
  "query allocation"]);
// Entries of one sequence follow each other within this time (µs).
const SEQUENCE_US = 3e6;

function add(parent, tag, cls, content) {
  const node = document.createElement(tag);
  if (cls)
    node.className = cls;
  if (content !== undefined)
    node.textContent = content;
  parent.appendChild(node);
  return node;
}

const isObject = (v) => v !== null && typeof v === "object" &&
  !Array.isArray(v);
const num = (v) => (Number.isFinite(v) ? v : null);

// Seconds for times in a stream: "2 s", "30.5 s".
function sec(ns) {
  if (num(ns) === null)
    return "∞";
  return `${Number((ns / 1e9).toFixed(3))} s`;
}

// Several structures: the first's media and a few formats, and how many.
function capsSummary(text) {
  if (typeof text !== "string" || !text)
    return "";
  const parts = text.split("; ");
  if (parts.length === 1)
    return summarizeCaps(text);
  const first = parseCaps(parts[0]);
  const formats = [...new Set(parts.map((p) => Object.fromEntries(
    parseCaps(p).fields).format).filter(Boolean))];
  const shown = formats.slice(0, 3).join(", ");
  return `${first.media}${shown ? `: ${shown}` : ""}` +
    `${formats.length > 3 ? " …" : ""} (${parts.length} structures)`;
}

function segmentText(i) {
  const time = i.format === "time";
  const at = (v) => (time ? sec(v) : (num(v) ?? "∞"));
  return `${i.format ?? "?"}, ${at(i.start)} – ${at(i.stop)}` +
    `${num(i.rate) !== null && i.rate !== 1 ? `, rate ${i.rate}` : ""}` +
    `${time && num(i.base) ? `, base ${sec(i.base)}` : ""}`;
}

function metaName(type) {
  return String(type).replace(/^Gst/, "").replace(/MetaAPI$|Meta$/, "");
}

// What an entry is (title) and its values in short (detail).
export function describe(e) {
  const i = isObject(e.info) ? e.info : {};
  const key = `${e.what} ${e.type}`;
  const refused = e.ok === false;
  let title = e.what === "query" ? `${e.type} query` : String(e.type);
  if (refused)
    title += " refused";
  let detail = "";
  switch (key) {
  case "event caps":
  case "query accept-caps":
    detail = capsSummary(i.caps);
    break;
  case "event segment":
    detail = segmentText(i);
    break;
  case "event seek":
    detail = `to ${sec(i.start)}${num(i.stop) !== null
      ? ` – ${sec(i.stop)}` : ""}${num(i.rate) !== null && i.rate !== 1
      ? `, rate ${i.rate}` : ""}${Array.isArray(i.flags) && i.flags.length
      ? `, ${i.flags.join(", ")}` : ""}`;
    break;
  case "event qos":
    detail = num(i.diff) === null ? "" : `${i.type}, ${formatSpan(
      Math.abs(i.diff), "auto")} ${i.diff > 0 ? "late" : "early"}` +
      `${num(i.proportion) !== null ? `, proportion ${
        i.proportion.toFixed(2)}` : ""}`;
    break;
  case "event flush-stop":
    detail = i.reset_time ? "reset time" : "";
    break;
  case "event stream-start":
    detail = num(i.group) !== null ? `group ${i.group}` : "";
    break;
  case "event gap":
    detail = `at ${sec(i.timestamp)}${num(i.duration) !== null
      ? `, ${formatSpan(i.duration, "auto")}` : ""}`;
    break;
  case "event latency":
    detail = num(i.latency) !== null ? formatSpan(i.latency, "auto") : "";
    break;
  case "query caps":
    detail = refused || !i.caps
      ? (i.filter ? `filter ${capsSummary(i.filter)}` : "")
      : capsSummary(i.caps);
    break;
  case "query allocation":
    detail = Array.isArray(i.pools)
      ? [...i.pools.filter(isObject).map((p) => `pool ${p.min}${p.max &&
        p.max !== p.min ? `–${p.max}` : ""} × ${formatBytes(p.size)}`),
      ...(Array.isArray(i.metas) && i.metas.length
        ? [`metas: ${i.metas.map(metaName).join(", ")}`] : [])].join(" · ")
      : capsSummary(i.caps);
    break;
  case "query latency":
    detail = typeof i.live === "boolean" ? `${i.live ? "live" : "not live"}` +
      `, ${formatSpan(i.min, "auto")} – ${num(i.max) === null ? "∞"
        : formatSpan(i.max, "auto")}` : "";
    break;
  case "query position":
  case "query duration":
    detail = num(i.value) === null ? "unknown" : i.format === "time"
      ? sec(i.value) : `${i.value} (${i.format})`;
    break;
  case "query seeking":
    detail = typeof i.seekable === "boolean"
      ? (i.seekable ? "seekable" : "not seekable") : "";
    break;
  case "query buffering":
    detail = num(i.percent) !== null
      ? `${i.percent} %${i.busy ? ", busy" : ""}` : "";
    break;
  default:
    detail = typeof e.text === "string" ? e.text.slice(0, 160) : "";
  }
  return { title, detail };
}

// The whole text, one structure per line and one field per line.
function layOut(text) {
  return String(text ?? "").replace(/; /g, ";\n")
    .replace(/, (?=[\w.-]+=)/g, ",\n  ");
}

// Entries (oldest first) as items: single entries, or a sequence folded
// into one {group, entries}.
function groupEntries(list) {
  const items = [];
  for (let i = 0; i < list.length; i++) {
    const e = list[i];
    const key = `${e.what} ${e.type}`;
    if (key === "event seek" && !e.sticky) {
      const members = [e];
      let j = i + 1;
      while (j < list.length && list[j].what === "event" &&
          ["flush-start", "flush-stop", "segment"].includes(list[j].type) &&
          list[j].first - e.first <= SEQUENCE_US)
        members.push(list[j++]);
      if (members.length > 1) {
        items.push({ group: "seek", entries: members });
        i = j - 1;
        continue;
      }
    }
    if (NEGOTIATION.has(key) && e.ok !== false && !e.sticky) {
      const members = [e];
      let j = i + 1;
      while (j < list.length && NEGOTIATION.has(
        `${list[j].what} ${list[j].type}`) && list[j].ok !== false &&
          !list[j].sticky &&
          list[j].first - members.at(-1).last <= SEQUENCE_US)
        members.push(list[j++]);
      if (members.length > 1 && members.some((m) => m.what === "event")) {
        items.push({ group: "negotiated", entries: members });
        i = j - 1;
        continue;
      }
    }
    items.push({ entry: e });
  }
  return items;
}

function describeGroup(item) {
  const all = item.entries;
  if (item.group === "seek") {
    const seek = describe(all[0]);
    const segment = all.findLast((m) => m.type === "segment");
    const flushed = all.some((m) => m.type === "flush-start");
    return { title: `seek ${seek.detail.split(",")[0]}`,
      detail: [flushed ? "flushed" : "",
        segment ? `new segment: ${describe(segment).detail}` : ""]
        .filter(Boolean).join(" · ") };
  }
  const caps = all.findLast((m) => m.what === "event" && m.type === "caps");
  const pool = all.findLast((m) => m.type === "allocation");
  const count = (type) => all.filter((m) => m.type === type)
    .reduce((n, m) => n + (m.count || 1), 0);
  const queries = [["caps", count("caps") - (caps ? 1 : 0)],
    ["accept-caps", count("accept-caps")]].filter(([, n]) => n > 0)
    .map(([t, n]) => `${n} ${t}`).join(", ");
  return { title: "negotiated",
    detail: [caps ? describe(caps).detail : "",
      pool ? describe(pool).detail : "",
      queries ? `${queries} queries` : ""].filter(Boolean).join(" · ") };
}

export class PadEvents {
  // pin: the card's pin ({card, tab, filter}); changed(): the tab or filter
  // changed (save it, place the cards again).
  constructor(pin, head, changed) {
    this.pin = pin;
    this.changed = changed;
    this.entries = new Map();
    // The entry and the sequence shown whole, by key.
    this.open = null;
    this.openGroup = null;
    this.waiting = 0;

    const tabs = document.createElement("div");
    tabs.className = "pin-tabs";
    head.after(tabs);
    this.bar = tabs;
    this.tabs = {};
    // Tabs added by others (metadata): name -> {view, render, available}.
    this.extra = {};
    for (const name of ["live", "events"]) {
      const b = add(tabs, "button", undefined, name);
      b.type = "button";
      b.addEventListener("click", () => this.show(name));
      this.tabs[name] = b;
    }
    this.view = add(pin.card, "div", "pin-events");
    const filters = add(this.view, "div", "pin-filters");
    this.filters = {};
    for (const [key, label] of FILTERS) {
      const b = add(filters, "button", undefined, label);
      b.type = "button";
      b.addEventListener("click", () => {
        this.pin.filter = key;
        this.render(true);
        this.changed();
      });
      this.filters[key] = b;
    }
    this.newer = add(this.view, "button", "pin-newer");
    this.newer.type = "button";
    this.newer.hidden = true;
    this.newer.addEventListener("click", () => {
      this.list.scrollTop = 0;
      this.render(true);
    });
    this.list = add(this.view, "div", "pin-list");
    this.list.addEventListener("scroll", () => {
      if (this.list.scrollTop <= 2 && this.waiting)
        this.render(true);
    });
    this.mark();
  }

  // Another tab after these, shown once available.
  addTab(name, view, render) {
    const b = add(this.bar, "button", undefined, name);
    b.type = "button";
    b.hidden = true;
    b.addEventListener("click", () => this.show(name));
    this.tabs[name] = b;
    this.extra[name] = { view, render, available: false };
    this.mark();
  }

  setAvailable(name, available) {
    const extra = this.extra[name];
    if (!extra || extra.available === available)
      return;
    extra.available = available;
    this.tabs[name].hidden = !available;
    // Its pad no longer has it: back to the live tab.
    if (!available && this.pin.tab === name)
      this.show("live");
    this.mark();
    // Open already (a saved pin): its list sized as when clicked.
    if (available && this.pin.tab === name)
      extra.render?.();
  }

  mark() {
    // A tab that is not there (yet): the live one.
    const tab = this.pin.tab === "live" || this.pin.tab === "events" ||
      this.extra[this.pin.tab]?.available ? this.pin.tab : "live";
    for (const [name, b] of Object.entries(this.tabs)) {
      b.classList.toggle("on", name === tab);
      b.setAttribute("aria-pressed", String(name === tab));
    }
    this.view.hidden = tab !== "events";
    for (const [name, extra] of Object.entries(this.extra))
      extra.view.hidden = tab !== name;
    this.pin.card.classList.toggle("events-on", tab !== "live");
    for (const [key, b] of Object.entries(this.filters))
      b.classList.toggle("on", (this.pin.filter ?? "all") === key);
  }

  show(tab) {
    if (tab === this.pin.tab)
      return;
    // A list takes the card's live height: switching does not move it.
    if (this.pin.tab === "live" && !this.pin.folded)
      this.liveHeight = this.pin.card.offsetHeight;
    this.pin.tab = tab;
    this.mark();
    if (tab === "events")
      this.render(true);
    this.extra[tab]?.render();
    this.changed();
  }

  // A list's height (this one's, or another tab's), from the card's height
  // on the live tab.
  size(list = this.list) {
    const card = this.pin.card;
    const live = this.liveHeight ?? DEFAULT_HEIGHT;
    const above = list.getBoundingClientRect().top -
      card.getBoundingClientRect().top;
    list.style.height = `${Math.max(MIN_LIST, live - above - 6)}px`;
  }

  clear() {
    this.entries.clear();
    this.open = null;
    this.openGroup = null;
    this.waiting = 0;
    this.render(true);
  }

  // New and changed entries of the pad (a "pad-events" message's).
  apply(list) {
    let fresh = 0;
    for (const e of Array.isArray(list) ? list : []) {
      if (!isObject(e) || !Number.isFinite(e.id))
        continue;
      if (!this.entries.has(e.id))
        fresh++;
      this.entries.set(e.id, e);
    }
    if (this.entries.size > MAX) {
      const ids = [...this.entries.keys()].sort((a, b) => a - b);
      for (const id of ids.slice(0, this.entries.size - MAX))
        this.entries.delete(id);
    }
    this.waiting += fresh;
    this.render(false);
  }

  // All entries at once (a recording at one moment).
  replace(list) {
    this.entries.clear();
    this.waiting = 0;
    this.apply(list);
    this.render(true);
  }

  visible() {
    const filter = this.pin.filter ?? "all";
    return [...this.entries.values()].sort((a, b) => a.id - b.id)
      .filter((e) => filter === "all" ||
        (filter === "events" && e.what === "event") ||
        (filter === "queries" && e.what === "query") ||
        (filter === "refused" && e.ok === false) ||
        (filter === "noqos" && e.type !== "qos"));
  }

  // now: also when the list is scrolled away from the newest.
  render(now) {
    this.mark();
    if (this.pin.tab !== "events" || this.view.hidden)
      return;
    if (!now && (this.list.scrollTop > 2 || selectingIn(this.list))) {
      this.newer.hidden = !this.waiting;
      this.newer.textContent = `${this.waiting} new ↑`;
      return;
    }
    this.waiting = 0;
    this.newer.hidden = true;
    const top = this.list.scrollTop;
    this.list.replaceChildren();
    // Newest first by the time shown: a repeat moves up when it comes again.
    const shown = (item) => (item.entry ?? item.entries[0]).last;
    const items = groupEntries(this.visible())
      .sort((a, b) => shown(b) - shown(a));
    if (!items.length)
      add(this.list, "div", "pin-empty", "nothing yet");
    for (const item of items)
      this.item(this.list, item);
    if (now)
      this.list.scrollTop = top;
    this.size();
  }

  // Time of day, to a tenth: the same on every card, also across seeks
  // (which start the running time again).
  time(e) {
    if (e.sticky)
      return "before";
    const at = new Date(e.last / 1000);
    return `${at.toLocaleTimeString([], { hour12: false })}.` +
      `${Math.floor(at.getMilliseconds() / 100)}`;
  }

  item(parent, item) {
    // A sequence takes the time and direction of what started it.
    const first = item.entry ?? item.entries[0];
    const key = item.entry ? `e${first.id}` : `g${item.entries[0].id}`;
    const { title, detail } = item.entry ? describe(first)
      : describeGroup(item);
    const node = add(parent, "div", "pin-entry");
    node.classList.toggle("refused", first.ok === false);
    node.classList.toggle("group", !item.entry);
    const line = add(node, "div", "pin-entry-line");
    const time = add(line, "span", "pin-entry-time", this.time(first));
    if (num(first.running) !== null)
      tip(time, `running time ${sec(first.running)}`);
    add(line, "span", "pin-entry-dir", first.dir === "up" ? "↑" : "↓");
    add(line, "span", "pin-entry-title", title);
    if (first.count > 1)
      add(line, "span", "pin-entry-count", `×${first.count}`);
    if (detail)
      add(node, "div", "pin-entry-detail", detail);
    const field = item.entry ? "open" : "openGroup";
    const open = this[field] === key;
    node.classList.toggle("open", open);
    line.addEventListener("click", () => {
      this[field] = open ? null : key;
      this.render(true);
    });
    if (!open)
      return;
    if (!item.entry) {
      const inner = add(node, "div", "pin-entry-members");
      for (const m of [...item.entries].reverse())
        this.item(inner, { entry: m });
      return;
    }
    const full = add(node, "div", "pin-entry-full");
    add(full, "pre", undefined, layOut(first.text ?? title));
    const copy = add(full, "button", "pin-copy", "copy");
    copy.type = "button";
    copy.addEventListener("click", async () => {
      try {
        await navigator.clipboard.writeText(first.text ?? "");
        copy.textContent = "copied";
      } catch {
        copy.textContent = "cannot copy";
      }
    });
  }
}
