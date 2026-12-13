// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// Findings: problems the plugin found in the pipeline, the header counter
// and the findings panel.

import { parseCaps } from "./caps.js";
import { setCounter } from "./dock.js";
import { selectingIn, tip } from "./tooltip.js";
import { keepUnits } from "./units.js";

function add(parent, tag, content, cls) {
  const node = document.createElement(tag);
  if (content !== undefined)
    node.textContent = content;
  if (cls)
    node.className = cls;
  parent.appendChild(node);
  return node;
}

function plural(n, word) {
  return `${n} ${word}${n === 1 ? "" : "s"}`;
}

// now: µs since 1970 (in a recording, the moment shown).
function ago(us, now) {
  const s = Math.max(0, Math.round((now - us) / 1e6));
  return s < 60 ? `${s} s ago` : `${Math.round(s / 60)} min ago`;
}

// One side of a format problem: media type and fields, the ones that
// differ from the other side marked.
function capsColumn(title, caps, other) {
  const box = document.createElement("div");
  box.className = "finding-caps-side";
  add(box, "div", title, "finding-caps-title");
  if (!caps) {
    add(box, "div", "—", "muted");
    return box;
  }
  const mine = parseCaps(caps);
  const theirs = other ? parseCaps(other) : null;
  const media = add(box, "div", mine.features
    ? `${mine.media}(${mine.features})` : mine.media, "caps-media");
  if (theirs && theirs.media !== mine.media)
    media.classList.add("differs");
  const values = new Map(theirs ? theirs.fields : []);
  const dl = add(box, "dl");
  for (const [name, value] of mine.fields) {
    const differs = values.has(name) && values.get(name) !== value;
    add(dl, "dt", name, differs ? "differs" : undefined);
    add(dl, "dd", value, differs ? "differs" : undefined);
  }
  box.title = caps;
  return box;
}

const MUTED_KEY = "pipeline-monitor.muted-problems";

// A problem's kind: its id up to the first ':'.
function kindOf(id) {
  return id.split(":")[0];
}

export class FindingsView {
  // nodes: {counter, rows, mutedList}; handlers: select(elementId),
  // name(findingElementId) -> short element name for the place button.
  constructor(nodes, handlers) {
    this.nodes = nodes;
    this.handlers = handlers;
    // The problems shown (not muted), and all of them.
    this.list = [];
    this.all = [];
    this.listenForPlaces(nodes.rows);
    // Muted in this browser: a problem's id, or a kind (everywhere).
    try {
      this.muted = new Set(JSON.parse(localStorage.getItem(MUTED_KEY)) ||
        []);
    } catch {
      this.muted = new Set();
    }
  }

  // A problem's text selects its element when clicked, and stays text
  // that can be selected and copied: a press and release in one place with
  // nothing selected is a click. On the list, which is redrawn each second
  // while its rows are replaced.
  listenForPlaces(rows) {
    const elementOf = (target) => {
      const row = target.closest?.(".finding-place") && target.closest(".finding");
      return row ? Number(row.dataset.element) : null;
    };
    rows.addEventListener("pointerdown", (e) => {
      this.press = e.button === 0 ? { x: e.clientX, y: e.clientY,
        element: elementOf(e.target) } : null;
    });
    rows.addEventListener("pointerup", (e) => {
      const p = this.press;
      this.press = null;
      if (p?.element === null || p?.element === undefined ||
          Math.hypot(e.clientX - p.x, e.clientY - p.y) > 4 ||
          !document.getSelection().isCollapsed)
        return;
      this.handlers.select(p.element);
    });
    // Keyboard and script clicks.
    rows.addEventListener("click", (e) => {
      const element = elementOf(e.target);
      if (e.detail === 0 && element !== null)
        this.handlers.select(element);
    });
    rows.addEventListener("keydown", (e) => {
      const element = elementOf(e.target);
      if (e.key === "Enter" && element !== null)
        this.handlers.select(element);
    });
  }

  isMuted(f) {
    return this.muted.has(f.id) || this.muted.has(kindOf(f.id));
  }

  setMuted(key, muted) {
    if (muted)
      this.muted.add(key);
    else
      this.muted.delete(key);
    try {
      localStorage.setItem(MUTED_KEY, JSON.stringify([...this.muted]));
    } catch {
      // Storage may be unavailable; muting still works for this session.
    }
    this.apply({ findings: this.all });
    this.handlers.changed?.();
  }

  // Findings by place, for the graph and tooltips: {pads: Map pad id ->
  // [finding], elements: Map element id -> [finding]}.
  byPlace() {
    const pads = new Map();
    const elements = new Map();
    for (const f of this.list) {
      const [map, key] = f.pad ? [pads, f.pad] : [elements, f.element];
      if (!map.has(key))
        map.set(key, []);
      map.get(key).push(f);
    }
    return { pads, elements };
  }

  apply(findings) {
    this.all = findings.findings;
    this.list = this.all.filter((f) => !this.isMuted(f));
    this.render();
  }

  render() {
    const now = this.handlers.now?.() ?? Date.now() * 1000;
    const { counter, rows, mutedList } = this.nodes;
    const errors = this.list.filter((f) => f.severity === "error").length;
    const warnings = this.list.filter((f) => f.severity === "warning").length;
    setCounter(counter, "Problems", this.list.length || null,
      errors ? "error" : warnings ? "warning" : "info");
    counter.title = this.list.length ? plural(this.list.length, "problem") +
      " found in the running pipeline" : "No problems found";
    mutedList.replaceChildren();
    const live = this.handlers.live?.() ?? true;
    if (this.muted.size && live) {
      add(mutedList, "span", "Muted:", "muted");
      for (const key of this.muted) {
        const kind = kindOf(key);
        const path = key.slice(kind.length + 1);
        const b = add(mutedList, "button", path
          ? `${kind} at ${path.split("/").pop()} ×` : `all ${kind} ×`,
        "unmute");
        b.title = `Unmute ${path ? `${kind} at ${path}` : `every ${kind}`}`;
        b.addEventListener("click", () => this.setMuted(key, false));
      }
    }
    // Text being selected stays; the next change shows the new list.
    if (selectingIn(rows))
      return;

    if (!this.list.length) {
      rows.replaceChildren();
      add(rows, "div", "No problems found.", "log-empty");
      return;
    }
    const fragment = document.createDocumentFragment();
    for (const f of this.list) {
      const row = add(fragment, "div", undefined, `finding ${f.severity}`);
      row.dataset.element = f.element;
      add(row, "span", f.severity, "finding-severity");
      const body = add(row, "div", undefined, "finding-body");
      const text = add(body, "div", undefined, "finding-text");
      const place = add(text, "span", keepUnits(f.text), "finding-place");
      tip(place, "Click: show it in the graph");
      place.tabIndex = 0;
      if (f.hint)
        add(body, "div", keepUnits(f.hint), "finding-hint");
      if (f.caps) {
        const caps = add(body, "div", undefined, "finding-caps");
        caps.append(capsColumn("upstream offers", f.caps.upstream,
          f.caps.downstream), capsColumn("downstream accepts",
          f.caps.downstream, f.caps.upstream));
        if (f.caps.common === false && f.caps.upstream && f.caps.downstream)
          add(body, "div", "The two sides have no format in common.",
            "finding-hint");
      }
      const side = add(row, "span", undefined, "finding-side");
      add(side, "span", f.count ? `${f.count}× · ${ago(f.last, now)}` : "",
        "finding-count");
      if (!live)
        continue;
      const kind = kindOf(f.id);
      const mute = add(side, "button", "mute", "log-mute");
      mute.title = `Hide this problem (this browser only)`;
      mute.addEventListener("click", () => this.setMuted(f.id, true));
      const all = add(side, "button", `all ${kind}`, "log-mute");
      all.title = `Hide every ${kind} problem (this browser only)`;
      all.addEventListener("click", () => this.setMuted(kind, true));
    }
    rows.replaceChildren(fragment);
  }
}
