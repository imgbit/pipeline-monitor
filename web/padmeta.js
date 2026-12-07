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
const CONTACT = "https://imaginarybit.com";
// Names of fields in the table.
const NAMES = { timecode: "value", key: "type", format: "type", bytes: "size",
  rate: "fps",
  start: "data (raw)", data: "data (raw)", from: "sender", drop_frame: "drop-frame" };
// What a stream's rate counts.
const UNITS = { klv: "packets", id3: "tags", onvif: "messages",
  "captions-stream": "caption packets", subtitles: "subtitles" };
// Not seen for longer than this (ms): "last … ago" instead of how often.
const QUIET_MS = 1500;
// Longer values show one line and open whole.
const LONG_CHARS = 60;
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
    // Whole long values by "kind/key"; values opened in full.
    this.whole = new Map();
    this.open = new Set();
    this.view = add(pin.card, "div", "pin-meta");
    this.list = add(this.view, "div", "pin-list");
    this.events = events;
    events.addTab("metadata", this.view, () => this.render());
  }

  clear() {
    this.items.clear();
    this.rowNodes.clear();
    this.whole.clear();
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
      this.items.set(item.kind, { ...item, at,
        fields: this.wholeFields(item) });
    }
    this.events.setAvailable("metadata", this.items.size > 0);
    this.render();
  }

  // Long values come whole now and then, cut ("…") in between: the whole
  // one is kept while the cut one is its start.
  wholeFields(item) {
    if (!isObject(item.fields))
      return item.fields;
    const fields = {};
    for (const [key, value] of Object.entries(item.fields)) {
      const id = `${item.kind}/${key}`;
      const kept = this.whole.get(id);
      if (typeof value === "string" && value.endsWith("…") && kept &&
          kept.startsWith(value.slice(0, -1)))
        fields[key] = kept;
      else {
        fields[key] = value;
        if (typeof value === "string")
          this.whole.set(id, value);
      }
    }
    return fields;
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

  // How often, as a row: "seen" (metadata in the pad's frames or
  // buffers) or "rate" (a stream that is metadata).
  often(item, now) {
    const ago = (Number(item.seen_ago) || 0) / 1e6 +
      (item.at === null ? item.later ?? 0 : now - item.at);
    const quiet = ago > QUIET_MS || (item.recent === 0 && item.count > 0);
    if (STREAMS.has(item.kind)) {
      const unit = UNITS[item.kind] ?? "buffers";
      const perSecond = String(item.fields?.rate ?? "");
      if (quiet)
        return { name: "rate", value: `none for ${age(ago)}`, key: "seen" };
      return { name: "rate", key: "seen", value: perSecond.endsWith("/s")
        ? `${perSecond.slice(0, -2)} ${unit} a second`
        : `${item.count} ${unit} so far` };
    }
    const [one, many] = this.pin.video ? ["frame", "frames"]
      : ["buffer", "buffers"];
    let value;
    if (quiet)
      value = item.count === 1 ? `once, ${age(ago)} ago`
        : `last ${age(ago)} ago, in ${item.count} ${many}`;
    else if (item.recent_of > 0 && item.recent === item.recent_of)
      value = `in every ${one}`;
    else if (item.recent_of > 0)
      value = `in ${item.recent} of the last ${item.recent_of} ${many}`;
    else
      value = `in ${item.count} ${item.count === 1 ? one : many}`;
    return { name: "seen", value, key: "seen" };
  }


  // The rows under the title: {name, value (null: not decoded), key}.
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
      let text = String(value);
      // Could be decoded, is not (here): the provider says so.
      if (key === "decoded" && value === null)
        text = null;
      else if (value === null)
        text = "none";
      else if (key === "rate")
        text = `${rate(value)}${f.drop_frame === "yes" ? ", drop-frame" : ""}`;
      else if (key === "bytes")
        text = `${value} bytes`;
      rows.push({ name, value: text, key });
    }
    // How often, what it is, then where it was read.
    rows.sort((a, b) => (b.name === "type") - (a.name === "type"));
    if (typeof item.source === "string")
      rows.unshift({ name: "from", value: item.source, key: "source" });
    rows.unshift(this.often(item, performance.now()));
    return rows;
  }


  // One value: plain, "not available ⓘ", or long: one line that opens
  // whole (up to what the program sends: 4 KB) with a copy button.
  value(dd, item, r) {
    const id = `${item.kind}/${r.key}`;
    const long = r.value !== null && r.value.length > LONG_CHARS;
    const open = long && this.open.has(id);
    const shown = r.value === null ? "not available" : r.value;
    if (dd.dataset.shown === shown && dd.dataset.open === String(open))
      return;
    dd.dataset.shown = shown;
    dd.dataset.open = String(open);
    dd.replaceChildren();
    dd.className = long ? (open ? "long open" : "long") : "";
    dd.onclick = null;
    if (r.value === null) {
      dd.append("not available ");
      const more = add(dd, "a", "pin-meta-more", "ⓘ");
      more.href = CONTACT;
      more.target = "_blank";
      more.rel = "noopener";
      tip(more, "Decoding is possible. Get in touch: imaginarybit.com");
      return;
    }
    add(dd, "span", "pin-meta-value", shown);
    if (!long)
      return;
    // Pointer down, not click: the row may change between down and up.
    // Open, the text stays selectable; "less" closes it.
    dd.onpointerdown = open ? null : (e) => {
      if (e.button !== 0)
        return;
      this.open.add(id);
      this.render();
    };
    if (open) {
      if (r.value.endsWith("…"))
        add(dd, "div", "pin-meta-note", "the first 4 KB");
      const less = add(dd, "button", "pin-meta-button", "less");
      less.type = "button";
      less.onclick = () => {
        this.open.delete(id);
        this.render();
      };
      const copy = add(dd, "button", "pin-meta-button", "copy");
      copy.type = "button";
      copy.onclick = async () => {
        try {
          await navigator.clipboard.writeText(r.value);
          copy.textContent = "copied";
        } catch {
          copy.textContent = "cannot copy";
        }
      };
    }
  }

  render() {
    if (this.pin.tab !== "metadata" || this.view.hidden ||
        selectingIn(this.list))
      return;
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
          table: add(node, "dl", "pin-meta-fields"),
          rows: "",
        };
        this.rowNodes.set(item.kind, row);
      }
      row.title.textContent = LABELS[item.kind] ?? item.kind;
      const rows = this.rows(item);
      const names = rows.map((r) => r.name).join("\n");
      if (names !== row.rows) {
        // Other rows: built again (rare); otherwise values change in place.
        row.rows = names;
        row.table.replaceChildren();
        row.values = rows.map((r) => {
          add(row.table, "dt", undefined, r.name);
          return add(row.table, "dd");
        });
      }
      rows.forEach((r, i) => this.value(row.values[i], item, r));
    }
    this.events.size(this.list);
  }

}
