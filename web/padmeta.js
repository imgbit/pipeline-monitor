// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// What a pinned pad's buffers carry besides the media: the card's
// "metadata" tab, one row per kind, kept when it stops coming.

import { selectingIn, tip } from "./tooltip.js";

const LABELS = {
  "timecode": "timecode",
  "captions": "captions",
  "afd": "AFD",
  "bar": "bar data",
  "sei-unregistered": "SEI user data",
  "reference-timestamp": "reference time",
  "net-address": "sender",
  "region-of-interest": "region of interest",
  "protection": "protection",
  "klv": "KLV stream",
  "id3": "ID3 stream",
  "onvif": "ONVIF stream",
  "captions-stream": "captions stream",
  "subtitles": "subtitles",
};
// Read only on the surface here (kind, size, first bytes).
const UNDECODED = new Set(["klv", "id3", "onvif", "captions",
  "captions-stream", "sei-unregistered"]);
const CONTACT = "https://imaginarybit.com";
// Names of fields in the table.
const NAMES = { timecode: "value", key: "type", format: "type",
  start: "data (raw)", from: "sender", drop_frame: "drop-frame" };
// What a stream's rate counts.
const UNITS = { klv: "packets", id3: "tags", onvif: "messages",
  "captions-stream": "caption packets", subtitles: "subtitles" };
// Not seen for longer than this (ms): "last … ago" instead of how often.
const QUIET_MS = 1500;
// Streams that are metadata themselves: every buffer is one, so how often
// is their rate.
const STREAMS = new Set(["klv", "id3", "onvif", "captions-stream",
  "subtitles"]);

function add(parent, tag, cls, content) {
  const node = document.createElement(tag);
  if (cls)
    node.className = cls;
  if (content !== undefined)
    node.textContent = content;
  parent.append(node);
  return node;
}

function isObject(v) {
  return v !== null && typeof v === "object" && !Array.isArray(v);
}

// An age in ms: "0.4 s", "12 s", "3 min", "2 h".
function age(ms) {
  const s = ms / 1000;
  if (s < 10)
    return `${s.toFixed(1)} s`;
  if (s < 60)
    return `${Math.round(s)} s`;
  return s < 3600 ? `${Math.round(s / 60)} min` : `${Math.round(s / 3600)} h`;
}

// "30000/1001" as 29.97, "25" as 25.
function rate(text) {
  const [n, d] = String(text).split("/").map(Number);
  if (!d || !Number.isFinite(n / d))
    return text;
  const r = n / d;
  return Number.isInteger(r) ? String(r) : r.toFixed(2);
}

export class PadMeta {
  // events: the card's PadEvents, which owns the tab bar.
  constructor(pin, events) {
    this.pin = pin;
    this.items = new Map();
    // The shown rows by kind, changed in place.
    this.rowNodes = new Map();
    this.view = add(pin.card, "div", "pin-meta");
    this.list = add(this.view, "div", "pin-list");
    this.events = events;
    events.addTab("metadata", this.view, () => this.render());
  }

  clear() {
    this.items.clear();
    this.rowNodes.clear();
    this.list.replaceChildren();
    this.events.setAvailable("metadata", false);
    this.render();
  }

  // One entry of a "metadata" message; at: when it came (ms; null: a
  // recording's).
  apply(entry, at = performance.now()) {
    for (const item of Array.isArray(entry?.items) ? entry.items : []) {
      if (!isObject(item) || typeof item.kind !== "string")
        continue;
      this.items.set(item.kind, { ...item, at });
    }
    this.events.setAvailable("metadata", this.items.size > 0);
    this.render();
  }

  // A moment of a recording, later than the entries by later ms: ages
  // stay as they were then.
  replace(entries, later = 0) {
    this.items.clear();
    this.rowNodes.clear();
    this.list.replaceChildren();
    for (const entry of entries)
      this.apply(entry, null);
    for (const item of this.items.values())
      item.later = Math.max(0, later);
    if (!entries.length)
      this.clear();
    this.render();
  }

  // How often (and what that counts): [text, tooltip].
  often(item, now) {
    const ago = (Number(item.seen_ago) || 0) / 1e6 +
      (item.at === null ? item.later ?? 0 : now - item.at);
    const since = `${item.count} since pinned`;
    if (ago > QUIET_MS || (item.recent === 0 && item.count > 0))
      return [item.count === 1 ? `once, ${age(ago)} ago`
        : `last ${age(ago)} ago`, since];
    if (STREAMS.has(item.kind)) {
      const perSecond = String(item.fields?.rate ?? "");
      return perSecond.endsWith("/s")
        ? [`${perSecond.slice(0, -2)} / s`,
          `${UNITS[item.kind] ?? "buffers"} a second; ${since}`]
        : ["now", since];
    }
    const unit = this.pin.video ? "frames" : "buffers";
    return item.recent_of > 0
      ? [`on ${item.recent} / ${item.recent_of} ${unit}`,
        `of the pad's ${unit} in the last quarter second; ${since}`]
      : ["now", since];
  }

  // The rows under the title: [name, value].
  rows(item) {
    const f = isObject(item.fields) ? item.fields : {};
    const rows = [];
    const has = (key) => Object.hasOwn(f, key);
    for (const [key, value] of Object.entries(f)) {
      if (key === "drop_frame" || (key === "rate" && STREAMS.has(item.kind)))
        continue;
      if (key === "format" && has("key"))
        continue;
      const name = NAMES[key] ?? key.replace(/_/g, " ");
      if (value === null)
        rows.push([name, "none"]);
      else if (key === "rate")
        rows.push(["fps", `${rate(value)}${f.drop_frame === "yes"
          ? ", drop-frame" : ""}`]);
      else if (key === "bytes")
        rows.push(["size", `${value} bytes`]);
      else
        rows.push([name, String(value)]);
    }
    // What it is first, then where it was read.
    rows.sort((a, b) => (b[0] === "type") - (a[0] === "type"));
    if (typeof item.source === "string")
      rows.unshift(["from", item.source]);
    // What a decoder would read here.
    if (UNDECODED.has(item.kind) && !(item.kind === "sei-unregistered" &&
        has("text")))
      rows.push(["decoded", null]);
    return rows;
  }

  render() {
    if (this.pin.tab !== "metadata" || this.view.hidden ||
        selectingIn(this.list))
      return;
    const now = performance.now();
    if (!this.items.size) {
      this.rowNodes.clear();
      this.list.replaceChildren();
      add(this.list, "div", "pin-empty", "nothing yet");
      this.events.size(this.list);
      return;
    }
    this.list.querySelector(":scope > .pin-empty")?.remove();
    // Changed in place: a node replaced under the pointer loses its click.
    for (const item of this.items.values()) {
      let row = this.rowNodes.get(item.kind);
      if (!row) {
        const node = add(this.list, "div", "pin-entry");
        const line = add(node, "div", "pin-meta-line");
        row = {
          node,
          title: add(line, "span", "pin-entry-title"),
          count: add(line, "span", "pin-entry-count"),
          table: add(node, "dl", "pin-meta-fields"),
          rows: "",
        };
        this.rowNodes.set(item.kind, row);
      }
      row.title.textContent = LABELS[item.kind] ?? item.kind;
      const [often, means] = this.often(item, now);
      row.count.textContent = often;
      tip(row.count, means);
      const rows = this.rows(item);
      const key = JSON.stringify(rows);
      if (key !== row.rows) {
        row.rows = key;
        row.table.replaceChildren();
        for (const [name, value] of rows) {
          add(row.table, "dt", undefined, name);
          const dd = add(row.table, "dd", undefined, value ?? "not available ");
          if (value === null) {
            const more = add(dd, "a", "pin-meta-more", "ⓘ");
            more.href = CONTACT;
            more.target = "_blank";
            more.rel = "noopener";
            tip(more, "Decoding is possible. Get in touch: imaginarybit.com");
          }
        }
      }
    }
    this.events.size(this.list);
  }

}
