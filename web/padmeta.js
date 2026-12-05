// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// What a pinned pad's buffers carry besides the media: the card's
// "metadata" tab, one row per kind, kept when it stops coming.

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
};
// Fields shown by their value alone; the others as "key value".
const PLAIN = new Set(["timecode", "type", "text", "from", "meaning",
  "reference", "scheme", "custom"]);
// Not seen for longer than this (ms): "last … ago" instead of how often.
const QUIET_MS = 1500;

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
    this.view = add(pin.card, "div", "pin-meta");
    this.list = add(this.view, "div", "pin-list");
    this.events = events;
    events.addTab("metadata", this.view, () => this.render());
  }

  clear() {
    this.items.clear();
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
    for (const entry of entries)
      this.apply(entry, null);
    for (const item of this.items.values())
      item.later = Math.max(0, later);
    if (!entries.length)
      this.clear();
    this.render();
  }

  often(item, now) {
    const ago = (Number(item.seen_ago) || 0) / 1e6 +
      (item.at === null ? item.later ?? 0 : now - item.at);
    if (ago > QUIET_MS || (item.recent === 0 && item.count > 0))
      return item.count === 1 ? `once, ${age(ago)} ago` : `last ${age(ago)} ago`;
    if (item.recent_of > 0 && item.recent === item.recent_of)
      return "every buffer";
    return item.recent_of > 0 ? `${item.recent} of ${item.recent_of}`
      : "now";
  }

  render() {
    if (this.pin.tab !== "metadata" || this.view.hidden)
      return;
    const now = performance.now();
    this.list.replaceChildren();
    if (!this.items.size)
      add(this.list, "div", "pin-empty", "nothing yet");
    for (const item of this.items.values()) {
      const node = add(this.list, "div", "pin-entry");
      const line = add(node, "div", "pin-entry-line");
      add(line, "span", "pin-entry-title", LABELS[item.kind] ?? item.kind);
      add(line, "span", "pin-entry-count", this.often(item, now));
      const fields = isObject(item.fields) ? Object.entries(item.fields) : [];
      const text = fields.map(([key, value]) => value === null
        ? `${key} none` : key === "rate" ? `${rate(value)} fps`
          : key === "drop_frame" ? (value === "yes" ? "drop-frame" : "")
            : key === "bytes" ? `${value} bytes`
            : PLAIN.has(key) ? String(value)
              : `${key.replace(/_/g, " ")} ${value}`)
        .filter((t) => t).join(" · ");
      if (text)
        add(node, "div", "pin-meta-fields", text);
    }
    this.events.size(this.list);
  }
}
