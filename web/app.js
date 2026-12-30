// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

import { buildElkGraph, keepPlaces } from "./layout.js";
import { GraphView, countElements, threadColours, threadText }
  from "./render.js";
import { isTimeProperty, propertyText, setPropertyUnit, showDetails,
  updateLatencyDetails,
  updateProblemsDetails, updateProperties, updateQueueDetails,
  updateSinkTiming, valueText,
  updateAppStream, updateAppLink, sdpGroups, HIDDEN_TIP }
  from "./panel.js";
import { LogView } from "./log.js";
import { Tooltip, initTips, selectingIn, tip } from "./tooltip.js";
import { linkCaps } from "./caps.js";
import { ElementPins, Pins } from "./pins.js";
import { TIME_UNITS, formatBytes, formatSpan } from "./units.js";
import { PerformanceView, cleanPerformance } from "./performance.js";
import { pipelineTimes, qosRows, queueRows, sinkRows, syncRow, transportRows }
  from "./levels.js";
import { cannotMeasure, latencyRows } from "./latency.js";
import { Measuring } from "./measure.js";
import { FindingsView } from "./findings.js";
import { RecordingsView } from "./recordings.js";
import { CHART_ICON, ChartsView, chartButtons } from "./charts.js";
import { chartKey } from "./chart-series.js";
import { Dock } from "./dock.js";
import { dotToRecording, factories, looksLikeDot } from "./dot.js";

const $ = (id) => document.getElementById(id);
const COLLAPSED_KEY = "pipeline-monitor.collapsed";
const CAPS_LABELS_KEY = "pipeline-monitor.caps-labels";
const THREADS_KEY = "pipeline-monitor.threads";
const TIME_UNIT_KEY = "pipeline-monitor.time-unit";
const AUTO_FIT_KEY = "pipeline-monitor.auto-fit";

// On the published site (no pipeline-monitor server behind the page) the
// site's build adds <meta name="pipeline-monitor-site" content="LIST">,
// LIST being its demo recordings; the page is then a viewer and never
// connects anywhere.
const siteList = document.querySelector('meta[name="pipeline-monitor-site"]')
  ?.content ?? null;

// Each tab is live (connected to the program) or a viewer of recordings,
// chosen when it opens: "#viewer", "#viewer=<name>" or "#file=<url>".
const viewerMode = siteList !== null || location.hash.startsWith("#viewer") ||
  location.hash.startsWith("#file=");

const elk = new ELK({ workerUrl: "vendor/elkjs/elk-worker.min.js" });

const state = {
  graph: { pipelines: [], links: [] },
  pipelineId: null,
  selected: null,
  // Its path, to find it again in a new run (ids are per run), and whether
  // a new run has started and it is still to be found.
  selectedPath: null,
  reselect: false,
  collapsed: loadCollapsed(),
  capsLabels: loadFlag(CAPS_LABELS_KEY),
  threads: loadFlag(THREADS_KEY),
  known: new Map(),
  // A program is connected: measurements and pins are applied.
  connected: false,
  // The pad card choosing its "measure from" pad, or null.
  picking: null,
  // From the "levels" message: queues and pipelines by element id.
  queues: new Map(),
  sinks: new Map(),
  sync: [],
  qos: new Map(),
  transport: new Map(),
  pipelineTimes: new Map(),
  // Where parts of the current pipeline were, see keepPlaces.
  places: { tops: new Map() },
};

const measure = new Measuring(send);
const tooltip = new Tooltip();
// The pads of the current layout and lookups over the graph, for tooltips.
let shown = { info: null, index: null };

function padRows(p, index) {
  const pad = p.pad;
  const rows = [["direction", pad.direction]];
  if (pad.mode)
    rows.push(["mode", pad.mode]);
  if (pad.presence)
    rows.push(["presence", pad.presence]);
  if (pad.ghost)
    rows.push(["ghost", "yes"]);
  // From a .dot: a link not negotiated, what this side accepts.
  if (typeof pad.accepts === "string" && pad.accepts)
    rows.push(["accepts", pad.accepts]);
  const peers = index.peers.get(pad.id) || [];
  rows.push(["linked to", peers.length
    ? peers.map((id) => index.padName(id)).join(", ") : "—"]);
  const stats = pins.statsFor(pad.id);
  if (stats?.window)
    rows.push(["buffers/s", stats.window.buffers_per_s.toFixed(1)]);
  if (stats?.last && stats.last.delay !== null)
    rows.push(["delay", formatSpan(stats.last.delay, pins.unit)]);
  for (const f of findings.byPlace().pads.get(pad.id) || [])
    rows.push([f.severity, f.text]);
  // A recording cannot pin pads.
  if (!state.viewing)
    rows.push(["pinned", pins.has(index.padPath(pad.id))
      ? "yes, click to unpin" : "no, click to pin"]);
  return rows;
}

function showTooltip(target, x, y) {
  const { info, index } = shown;
  if (!target || !info) {
    tooltip.hide();
    return;
  }
  if (target.level) {
    const queue = state.queues.get(target.level);
    const element = index.elements.get(target.level)?.element;
    if (!queue || !element)
      return tooltip.hide();
    const t = state.threadView?.elements.get(element.id);
    tooltip.show(x, y, `${element.name} (${queue.kind})`,
      [...queueRows(queue, pins.unit,
        (id) => index.padName(id).split(":").pop()),
      ...t ? [threadText(t, state.threadView.names).split(": ")] : []]);
  } else if (target.port) {
    const p = info.ports.get(target.port);
    if (!p)
      return tooltip.hide();
    tooltip.show(x, y, `${p.element.name}:${p.pad.name}`, padRows(p, index),
      p.pad.caps || "", p.pad.mode === "pull");
  } else {
    const src = info.ports.get(target.src);
    const sink = info.ports.get(target.sink);
    if (!src || !sink)
      return tooltip.hide();
    // A problem where data leaves the src pad is a problem of the link.
    const rows = (findings.byPlace().pads.get(Number(target.src.slice(1))) ||
      []).map((f) => [f.severity, f.text]);
    const thread = state.threadView?.edges.get(`${target.src} ${target.sink}`);
    if (thread)
      rows.push([String(thread).includes("+") ? "threads" : "thread",
        state.threadView.names.get(thread)]);
    tooltip.show(x, y, `${src.element.name}:${src.pad.name} → ` +
      `${sink.element.name}:${sink.pad.name}`, rows,
    linkCaps(info, target.src, target.sink), src.pad.mode === "pull");
  }
}

const view = new GraphView($("graph"), {
  hover: showTooltip,
  select(id) {
    // A click to select or close: text selected in the panel no longer
    // holds it.
    if (selectingInDetails())
      document.getSelection().removeAllRanges();
    state.selected = id;
    state.selectedPath = id === null ? null
      : buildIndex(state.graph).elements.get(id)?.path ?? null;
    state.reselect = false;
    update();
  },
  toggle(path) {
    if (state.collapsed.has(path))
      state.collapsed.delete(path);
    else
      state.collapsed.add(path);
    // A recording's view is not this browser's.
    if (!state.viewing)
      saveCollapsed();
    state.places = { tops: new Map() };
    update();
  },
  autoFit(on) {
    $("auto-fit").setAttribute("aria-pressed", String(on));
  },
  pin(port) {
    const path = shown.index?.padPath(Number(port.slice(1)));
    if (!path || state.viewing)
      return;
    if (state.picking) {
      if (path !== state.picking.path)
        state.picking.from = path;
      stopPicking();
      pins.save();
      updatePaths();
      return;
    }
    pins.toggle(path);
  },
  moved() {
    pins.place();
    elementPins.place();
  },
});

let socket = null;
// In a viewer, pin cards are a recording's: never stored, never sent to a
// program (a viewer tab may be connected to one, for the list).
const pins = new Pins($("pins"), $("pin-lines"), {
  send(command) {
    if (!viewerMode && socket?.readyState === WebSocket.OPEN)
      socket.send(JSON.stringify(command));
  },
  portPoint: (port) => view.portPoint(port),
  highlight: (port) => view.highlight(port),
  reveal: (port) => view.reveal(port),
  changed() {
    if (state.picking && !pins.has(state.picking.path))
      stopPicking();
    pins.sync(buildIndex(state.graph).padPaths);
    updatePaths();
    update();
  },
  // The "from" button: off → choosing a pad → measuring from it; a click
  // while choosing cancels, while measuring stops it.
  pickFrom(pin) {
    if (state.picking === pin) {
      stopPicking();
      return;
    }
    if (pin.from) {
      delete pin.from;
      pins.save();
      updatePaths();
      pins.fill(pin);
      return;
    }
    stopPicking();
    state.picking = pin;
    pin.picking = true;
    $("pick-hint").hidden = false;
    pins.fill(pin);
  },
  extraRows: (pin) => extraRows(pin),
}, viewerMode ? null : undefined);
const elementPins = new ElementPins($("pins"), $("pin-lines"), {
  send(command) {
    if (!viewerMode && socket?.readyState === WebSocket.OPEN)
      socket.send(JSON.stringify(command));
  },
  portPoint: (target) => view.portPoint(target),
  highlight: (target) => view.highlight(target),
  reveal: (target) => view.reveal(target),
  changed() {
    elementPins.sync(buildIndex(state.graph).elementPaths);
    update();
  },
}, { valueText, propertyText, isTime: isTimeProperty, sdpGroups,
  hiddenTip: HIDDEN_TIP },
viewerMode ? null : undefined);

pins.setUnit(TIME_UNITS.includes(loadString(TIME_UNIT_KEY))
  ? loadString(TIME_UNIT_KEY) : "auto");

const log = new LogView({
  counter: $("log-counter"),
  panel: $("log-panel"),
  rows: $("log-rows"),
  mutedList: $("log-muted"),
  clear: $("log-clear"),
  close: $("log-close"),
}, {
  select(id) {
    if (buildIndex(state.graph).elements.has(id))
      view.handlers.select(id);
  },
  clear() {
    log.clear(elementCounts(state.graph));
    update();
  },
  changed() {
    update();
  },
});
setInterval(() => pins.tickMeta(), 1000);

// This page's pins and charts, for the recordings the program makes
// without it (record=problems, record=on): sent when they change, from a
// live page only.
let sentView = null;
setInterval(() => {
  if (viewerMode || state.viewing || !state.connected)
    return;
  const text = JSON.stringify(pageView());
  if (text === sentView)
    return;
  sentView = text;
  send({ type: "view", view: JSON.parse(text) });
}, 2000);

// What this page shows, saved with a recording.
function pageView() {
  return {
    pins: [...pins.pins.values()].map((pin) => pins.saved(pin)),
    element_pins: [...elementPins.pins.values()].map((pin) =>
      elementPins.saved(pin)),
    measuring: [...measure.paths],
    measure_all: measure.all,
    selected: state.selectedPath,
    collapsed: [...state.collapsed],
    charts: charts.tabs.filter((t) => t.series.length),
  };
}

const recordings = new RecordingsView({
  counter: $("recordings-counter"),
  panel: $("recordings-panel"),
  rows: $("recordings-rows"),
  record: $("record"),
  snapshot: $("snapshot"),
  close: $("recordings-close"),
  error: $("recordings-error"),
  note: $("recordings-note"),
  addFile: $("add-file"),
  fileInput: $("file-input"),
}, { send, view: pageView,
  isOpen: () => dock.current === "recordings",
  open: (name) => viewerMode ? openStored(name) : openInViewer(name),
  openFile, openDemo, viewer: viewerMode, site: siteList !== null });

initTips();

const findings = new FindingsView({
  counter: $("problems-counter"),
  panel: $("findings-panel"),
  rows: $("findings-rows"),
  mutedList: $("findings-muted"),
  close: $("findings-close"),
}, {
  // In a recording, how long ago is counted from the moment shown.
  now: () => (state.viewing ? state.viewing.at : Date.now() * 1000),
  select(id) {
    if (buildIndex(state.graph).elements.has(id))
      view.handlers.select(id);
  },
  // Muted or unmuted: the graph's marks and the details follow.
  changed: () => showProblems(),
  // Muting is for a running program, not for a recording.
  live: () => !state.viewing,
});

// One panel at the bottom at a time, opened from the header.
const dock = new Dock({
  findings: { button: $("problems-counter"), panel: $("findings-panel"),
    close: $("findings-close") },
  log: { button: $("log-counter"), panel: $("log-panel"),
    close: $("log-close") },
  recordings: { button: $("recordings-counter"),
    panel: $("recordings-panel"), close: $("recordings-close") },
  performance: { button: $("performance-counter"),
    panel: $("performance-panel"), close: $("performance-close") },
  charts: { button: $("charts-counter"), panel: $("charts-panel"),
    close: $("charts-close") },
}, viewerMode ? "pipeline-monitor.viewer-panel" : "pipeline-monitor.panel");

// Values over time: live from the messages, or from a recording's.
const charts = new ChartsView({
  counter: $("charts-counter"),
  panel: $("charts-panel"),
  tabs: $("chart-tabs"),
  add: $("chart-add"),
  zoomIn: $("chart-zoom-in"),
  zoomOut: $("chart-zoom-out"),
  span: $("chart-span"),
  live: $("chart-live"),
  clear: $("chart-clear"),
  timeMode: $("chart-time"),
  png: $("chart-png"),
  csv: $("chart-csv"),
  svg: $("chart-svg"),
  legend: $("chart-legend"),
  empty: $("chart-empty"),
  canvas: $("chart-canvas"),
}, {
  viewing: () => (state.viewing ? { start: state.viewing.start,
    end: state.viewing.end, at: state.viewing.at,
    byType: state.viewing.byType } : null),
  seek: (t) => seek(t),
  open: () => dock.open("charts"),
  name: () => (state.viewing?.header?.hello ?? state.hello)?.program,
});
chartButtons(charts);
$("chart-icon").innerHTML = CHART_ICON;
// Opening the recordings: the problem ones saved meanwhile are seen.
dock.onOpen = (name) => {
  if (name === "recordings")
    recordings.seen();
  if (name === "charts")
    charts.render();
};

// The last minute of "performance" messages, live.
const PERF_WINDOW = 60 * 1000000;
const PERF_OTHERS_KEY = "pipeline-monitor.perf-others";
const perfView = new PerformanceView({ body: $("performance-body") }, {
  select: (id) => view.handlers.select(id),
  othersOpen: loadFlag(PERF_OTHERS_KEY),
  setOthersOpen: (open) => saveFlag(PERF_OTHERS_KEY, open),
});

$("performance-counter").addEventListener("click", () => {
  if (dock.current === "performance")
    showPerformance();
});

// The panel's data: live, or in a recording the minute before the moment
// shown.
function showPerformance() {
  const pipeline = state.graph.pipelines.length ? currentPipeline() : null;
  const threads = pipeline ? threadMap(pipeline) : null;
  const v = state.viewing;
  if (v) {
    const history = v.performance.filter((m) => m.time <= v.at &&
      m.time > v.at - PERF_WINDOW);
    perfView.show(history, threads, v.performance.length
      ? "No performance data at this moment"
      : "No performance data in this recording (made before 0.12)");
  } else {
    perfView.show(state.perfHistory, threads);
  }
}
dock.open(dock.saved());

// The worst severity per place, for the graph.
const RANK = { info: 0, warning: 1, error: 2 };
function worst(list) {
  return list.reduce((a, f) => (RANK[f.severity] > RANK[a] ? f.severity : a),
    "info");
}

// Findings of an element and of its pads.
function problemsOf(element) {
  const ids = new Set(element.pads.map((p) => p.id));
  return findings.list.filter((f) => f.element === element.id ||
    ids.has(f.pad));
}

function showProblems() {
  const selection = buildIndex(state.graph).elements.get(state.selected);
  if (selection && !detailsFrozen())
    updateProblemsDetails($("details"), problemsOf(selection.element));
  const { pads, elements } = findings.byPlace();
  const sev = (map) => new Map([...map].map(([id, list]) => [id,
    worst(list)]).filter(([, s]) => s !== "info"));
  view.setProblems(sev(pads), sev(elements));
  pins.setChannelProblems(findings.list);
}

// Current error and warning counters of every element, by id.
function elementCounts(graph) {
  const counts = new Map();
  const visit = (e) => {
    counts.set(e.id, { errors: e.errors || 0, warnings: e.warnings || 0 });
    e.children.forEach(visit);
  };
  graph.pipelines.forEach(visit);
  return counts;
}

function loadFlag(key) {
  try {
    return localStorage.getItem(key) === "true";
  } catch {
    return false;
  }
}

function loadString(key) {
  try {
    return localStorage.getItem(key);
  } catch {
    return null;
  }
}

function saveFlag(key, value) {
  try {
    localStorage.setItem(key, String(value));
  } catch {
    // Storage may be unavailable; the setting still works for this session.
  }
}

function loadCollapsed() {
  try {
    return new Set(JSON.parse(localStorage.getItem(COLLAPSED_KEY)) || []);
  } catch {
    return new Set();
  }
}

function saveCollapsed() {
  try {
    localStorage.setItem(COLLAPSED_KEY, JSON.stringify([...state.collapsed]));
  } catch {
    // Storage may be unavailable; collapsing still works for this session.
  }
}

function currentPipeline() {
  const { pipelines } = state.graph;
  return pipelines.find((p) => p.id === state.pipelineId) || pipelines[0];
}

// A pad's threads: one, or two pushing at the same time (a funnel's output).
// Data from two threads at once: neither thread's colour.
const SEVERAL_THREADS = { line: "hsl(0 0% 55%)", fill: "hsl(0 0% 55% / 0.3)" };

function padThreads(pad) {
  const ids = Array.isArray(pad.threads) ? pad.threads : [pad.thread];
  return ids.filter((id) => Number.isInteger(id) && id > 0);
}

// The threads of a pipeline: which thread carries each link (the pushing
// pad's, or the pulling pad's; "1+2" for two at once), each element's
// first input and output thread, the elements each thread runs, colours in
// order of appearance (two at once in grey).
function threadMap(pipeline) {
  const pads = new Map();
  const visit = (e) => {
    for (const pad of e.pads)
      pads.set(pad.id, { pad, element: e });
    e.children.forEach(visit);
  };
  visit(pipeline);
  const order = [];
  const edges = new Map();
  const elements = new Map();
  const entry = (id) => elements.get(id) || elements.set(id, {}).get(id);
  const together = new Map();
  for (const { src, sink } of state.graph.links) {
    const a = pads.get(src);
    const b = pads.get(sink);
    const ids = a && b ? padThreads(a.pad).length ? padThreads(a.pad)
      : padThreads(b.pad) : [];
    if (!ids.length)
      continue;
    for (const one of ids)
      if (!order.includes(one))
        order.push(one);
    const id = ids.length > 1 ? ids.join("+") : ids[0];
    if (ids.length > 1)
      together.set(id, ids);
    edges.set(`p${src} p${sink}`, id);
    entry(b.element.id).in ??= id;
    entry(a.element.id).out ??= id;
  }
  const colours = new Map(order.map((id, i) => [id, threadColours(i)]));
  const known = new Map((state.graph.threads || []).map((t) => [t.id, t]));
  const names = new Map(order.map((id) => [id, known.get(id)?.name ||
    `thread ${known.get(id)?.os ?? id}`]));
  for (const [id, ids] of together) {
    colours.set(id, SEVERAL_THREADS);
    names.set(id, ids.map((one) => names.get(one)).join(" and "));
  }
  // The elements each thread runs, in the order data passes through them:
  // each one after the elements that feed it.
  const feeds = new Map();
  const byId = new Map();
  for (const { src, sink } of state.graph.links) {
    const a = pads.get(src);
    const b = pads.get(sink);
    if (!a || !b)
      continue;
    byId.set(a.element.id, a.element);
    byId.set(b.element.id, b.element);
    feeds.set(b.element.id, [...feeds.get(b.element.id) || [],
      a.element.id]);
  }
  const flow = [];
  const placed = new Set();
  const place = (id, seen = new Set()) => {
    if (placed.has(id) || seen.has(id))
      return;
    seen.add(id);
    for (const before of feeds.get(id) || [])
      place(before, seen);
    placed.add(id);
    flow.push(id);
  };
  [...byId.keys()].forEach((id) => place(id));
  const runs = new Map();
  for (const id of flow) {
    const t = elements.get(id);
    const threads = [t?.in, t?.out].filter(Boolean)
      .flatMap((one) => together.get(one) || [one]);
    for (const thread of new Set(threads))
      runs.set(thread, [...runs.get(thread) || [],
        { id, name: byId.get(id).name }]);
  }
  return { order, colours, edges, elements, names, runs, known, together };
}

// The "threads" view of the pipeline shown, and its legend.
function showThreads(pipeline) {
  const legend = $("threads-legend");
  if (!state.threads || !pipeline) {
    state.threadView = null;
    view.setThreads(null);
    legend.hidden = true;
    return;
  }
  const { order, colours, edges, elements, names, known, together } =
    threadMap(pipeline);
  state.threadView = { colours, edges, elements, names };
  view.setThreads(state.threadView);

  legend.replaceChildren(...order.map((id) => {
    const t = known.get(id);
    const row = document.createElement("div");
    row.className = "row";
    const swatch = document.createElement("span");
    swatch.className = "swatch";
    swatch.style.background = colours.get(id).line;
    const name = document.createElement("span");
    name.textContent = t?.name || `thread ${t?.os ?? id}`;
    const kind = document.createElement("span");
    kind.className = "kind";
    kind.textContent = t?.task ? "" : "not a GStreamer task";
    const cpu = document.createElement("span");
    cpu.className = "cpu";
    cpu.dataset.thread = id;
    row.append(swatch, name, kind, cpu);
    return row;
  }));
  if (!order.length)
    legend.textContent = state.viewing && !state.graph.threads
      ? "No thread data in this recording (made before 0.12)"
      : "No data has moved yet";
  else {
    if (together.size) {
      const row = document.createElement("div");
      row.className = "row";
      const swatch = document.createElement("span");
      swatch.className = "swatch";
      swatch.style.background = SEVERAL_THREADS.line;
      const label = document.createElement("span");
      label.textContent = "several threads at once";
      tip(label, "Data comes through from more than one thread at a " +
        "time (a funnel's output): hover one for their names");
      row.append(swatch, label);
      legend.append(row);
    }
    // The program's main thread, when the graph does not show it already.
    const main = document.createElement("div");
    main.className = "row others main-thread";
    main.hidden = true;
    const mainLabel = document.createElement("span");
    mainLabel.textContent = "main thread";
    tip(mainLabel, "The program's main thread: its own work (a user " +
      "interface, an event loop); it moves no data through a pad");
    const mainCpu = document.createElement("span");
    mainCpu.className = "cpu";
    mainCpu.dataset.thread = "main";
    main.append(mainLabel, mainCpu);
    legend.append(main);
    const others = document.createElement("div");
    others.className = "row others";
    const label = document.createElement("span");
    label.textContent = "other threads";
    tip(label, "Threads that move no data through a pad: a program's " +
      "own, or an element's helpers (x264enc encodes in its own threads)");
    const cpu = document.createElement("span");
    cpu.className = "cpu";
    cpu.dataset.thread = "other";
    others.append(label, cpu);
    legend.append(others);
  }
  legend.hidden = false;
  showThreadCpu();
}

// CPU per thread in the legend, from the last "performance" message: the
// share of one core, and the threads the graph does not name added up.
function showThreadCpu() {
  const threads = state.performance?.threads;
  const used = new Set([...$("threads-legend")
    .querySelectorAll(".cpu[data-thread]")].map((c) => c.dataset.thread));
  const percent = (cpu) => cpu === null || cpu === undefined
    ? "" : `${Math.round(cpu * 100)} %`;
  for (const cell of $("threads-legend").querySelectorAll(".cpu")) {
    const id = cell.dataset.thread;
    if (!threads) {
      cell.textContent = "";
    } else if (id === "main") {
      const main = threads.find((t) => t.main && !used.has(String(t.id)));
      cell.parentElement.hidden = !main;
      cell.textContent = main ? percent(main.cpu) : "";
    } else if (id === "other") {
      const rest = threads.filter((t) => !used.has(String(t.id)) &&
        !t.main && t.cpu !== null);
      cell.textContent = rest.length
        ? percent(rest.reduce((sum, t) => sum + t.cpu, 0)) : "";
    } else {
      cell.textContent = percent(threads.find((t) => String(t.id) === id)
        ?.cpu);
    }
  }
}

// Lookups over the whole graph for the details panel and edge highlighting.
function buildIndex(graph) {
  const pads = new Map();
  const padPaths = new Map();
  const elementPaths = new Map();
  const elements = new Map();
  const peers = new Map();
  const linksInto = new Map();
  // Paths come with the graph; they stay the same across runs, ids do not.
  const visit = (element) => {
    elements.set(element.id, { element, path: element.path });
    elementPaths.set(element.path, { id: element.id });
    for (const pad of element.pads) {
      pads.set(pad.id, { pad, element, path: pad.path });
      padPaths.set(pad.path, { id: pad.id, caps: pad.caps });
    }
    element.children.forEach(visit);
  };
  graph.pipelines.forEach(visit);
  for (const { src, sink } of graph.links) {
    if (!linksInto.has(sink))
      linksInto.set(sink, []);
    linksInto.get(sink).push(src);
    if (!peers.has(src))
      peers.set(src, []);
    if (!peers.has(sink))
      peers.set(sink, []);
    peers.get(src).push(sink);
    peers.get(sink).push(src);
  }
  return {
    elements,
    peers,
    padPaths,
    elementPaths,
    pads,
    linksInto,
    padPath: (id) => pads.get(id)?.path,
    padName(id) {
      const p = pads.get(id);
      return p ? `${p.element.name}:${p.pad.name}` : `#${id}`;
    },
  };
}

// Writes text only when it changed: rewriting clears a selection in it.
function setText(node, text) {
  if (node.textContent !== text)
    node.textContent = text;
}

function updateHeader(pipeline) {
  const select = $("pipeline-select");
  const { pipelines } = state.graph;

  select.hidden = pipelines.length < 2;
  $("pipeline-name").hidden = pipelines.length >= 2;
  // Rebuilt only when the pipelines change: replacing the options closes
  // the list while it is open (a program that keeps posting warnings sends
  // the graph several times a second).
  const list = pipelines.map((p) => `${p.id}:${p.name}`).join("\n");
  if (pipelines.length >= 2 && select.dataset.list !== list) {
    select.dataset.list = list;
    select.replaceChildren(...pipelines.map((p) => {
      const o = document.createElement("option");
      o.value = p.id;
      o.textContent = p.name;
      return o;
    }));
  }
  if (pipelines.length >= 2 && pipeline &&
      select.value !== String(pipeline.id))
    select.value = String(pipeline.id);
  setText($("pipeline-name"), pipeline ? pipeline.name : "");
  // Without a connection it is the last state known, not the current one.
  setText($("pipeline-state"), pipeline
    ? `${pipeline.state}${state.connected || state.viewing ? ""
      : " (last known)"}` : "");
  $("pipeline-state").className = `state ${pipeline ? pipeline.state : ""}` +
    (state.connected ? "" : " stale");
  setText($("element-count"), pipeline
    ? `${countElements(pipeline)} elements` : "");
  showTimes(pipeline);
  // On the site, with nothing open: the welcome instead of the empty text.
  $("welcome").hidden = siteList === null || Boolean(state.viewing);
  document.body.classList.toggle("welcoming", !$("welcome").hidden);
  $("empty").hidden = Boolean(pipeline) || Boolean(state.viewing) ||
    siteList !== null;
  $("empty-moment").hidden = Boolean(pipeline) || !state.viewing;
}

// The whole program, from the last "performance" message: CPU as a share of
// one core (as top shows it: 200 % is two cores busy) and memory. Live only.
function showProcess() {
  const process = state.performance?.process;
  const node = $("process-perf");
  node.hidden = !process || Boolean(state.viewing);
  // Selected text there stays as it is, to be copied.
  if (node.hidden || selectingIn(document.querySelector("header")))
    return;
  const cpu = process.cpu === null ? "" : `CPU ${Math.round(process.cpu *
    100)} % · `;
  node.textContent = `${cpu}${formatBytes(process.memory)}`;
  tip(node, `The whole program: CPU as a share of one core (${
    state.performance.cores} cores: up to ${state.performance.cores * 100
  } %), memory as the operating system counts it, ${process.threads ??
    "?"} threads`);
}

function showTimes(pipeline) {
  const times = pipeline && state.pipelineTimes.get(pipeline.id);
  const node = $("pipeline-times");
  node.hidden = !times;
  if (times && !selectingIn(document.querySelector("header"))) {
    const { text, title } = pipelineTimes(times, pins.unit);
    node.textContent = text;
    tip(node, title);
    node.dataset.chart = ["latency", "position"].map((f) =>
      chartKey("pipeline", times.path, 0, f)).join("\n");
  }
}

// Elements not seen in the previous layout of the same pipeline.
function appearedIds(pipeline, index) {
  const ids = [...index.elements.keys()];
  const previous = state.known.get(pipeline.id);
  state.known.set(pipeline.id, new Set(ids));
  if (!previous)
    return new Set();
  return new Set(ids.filter((id) => !previous.has(id)));
}

let running = false;
let again = false;

async function update() {
  if (running) {
    again = true;
    return;
  }
  running = true;
  try {
    await layoutAndRender();
  } catch (err) {
    console.error(err);
  } finally {
    running = false;
    if (again) {
      again = false;
      update();
    }
  }
}

let layoutCache = { key: null, layout: null };

async function layoutAndRender() {
  const pipeline = currentPipeline();
  const index = buildIndex(state.graph);

  updateHeader(pipeline);
  if (!pipeline) {
    view.clear();
    pins.place();
    showDetails($("details"), null);
    return;
  }
  if (pipeline.id !== state.pipelineId) {
    state.pipelineId = pipeline.id;
    state.places = { tops: new Map() };
    // A new pipeline is fitted once; then auto-fit is as last chosen.
    view.setAutoFit(true);
    state.fitOnce = loadString(AUTO_FIT_KEY) === "false";
  }

  const selection = index.elements.get(state.selected);
  if (!selection)
    state.selected = null;

  const { graph, info } = buildElkGraph(pipeline, state.graph.links,
    state.collapsed, state.capsLabels);
  // The same structure (only counts or states changed, as when a program
  // keeps warning): the last layout again, not a new one.
  const key = JSON.stringify(graph);
  let layout;
  if (layoutCache.key === key) {
    layout = layoutCache.layout;
  } else {
    layout = await elk.layout(graph);
    keepPlaces(layout, state.places);
    layoutCache = { key, layout };
    // Counted for the tests.
    $("graph").dataset.layouts = Number($("graph").dataset.layouts ?? 0) + 1;
  }
  const selectedPads = new Set(selection
    ? selection.element.pads.map((p) => `p${p.id}`) : []);
  const badges = new Map();
  for (const [id, { element, path }] of index.elements) {
    const badge = log.badge(id, path, element.errors, element.warnings);
    if (badge)
      badges.set(id, badge);
  }

  shown = { info, index };
  view.render(layout, info, {
    selected: state.selected,
    selectedPads,
    appeared: appearedIds(pipeline, index),
    badges,
    pinned: new Set([...pins.ports(), ...elementPins.ports()]),
  });
  if (state.fitOnce) {
    state.fitOnce = false;
    view.setAutoFit(false);
  }
  view.setLevels(state.queues);
  showThreads(pipeline);
  if (dock.current === "performance")
    showPerformance();
  showLatencyLabels();
  // A click being made on the panel: rebuilding it now would remove the
  // pressed button and lose the click. It is rebuilt once released.
  if (detailsFrozen())
    return;
  const details = selection && log.enabled ? {
    entries: log.entriesFor(selection.element.id),
    muted: log.isMuted(selection.path),
    toggleMute: () => log.setMuted(selection.path,
      !log.isMuted(selection.path)),
  } : null;
  showDetails($("details"), selection, index, () => view.handlers.select(null),
    details, queueDetails(selection, index), sinkDetails(selection),
    qosDetails(selection), transportDetails(selection));
  updateLatencyDetails($("details"), latencyDetails(selection));
  if (selection) {
    updateProblemsDetails($("details"), problemsOf(selection.element));
    updateAppStream($("details"), state.queues.get(selection.element.id));
    updateAppLink($("details"), state.queues.get(selection.element.id),
      state.queues, state.levelsTime ?? 0, jumpTo,
      [...state.pipelineTimes.values()]);
  }
  // The panel was rebuilt: refill it from the last answer, or ask now for a
  // newly selected element.
  if (selection && propsLast.id === selection.element.id)
    updateProperties($("details"), propsLast.id, propsLast.data,
      pinningFor(propsLast.id));
  else if (selection)
    refreshProperties();
}

// While a pointer is pressed on the details panel, it is not rebuilt: the
// rebuild waits for the release, and runs after the click is delivered.
// Nor while text in it is selected (a rebuild would drop the selection):
// it waits until the selection is gone.
let detailsHeld = false;
let detailsDeferred = false;

// A choice list in the panel, open or being used: rebuilt, it would close.
function choosingInDetails() {
  const active = document.activeElement;
  return active?.tagName === "SELECT" && $("details").contains(active);
}

function selectingInDetails() {
  const s = document.getSelection();
  return Boolean(s && !s.isCollapsed && s.rangeCount &&
    $("details").contains(s.getRangeAt(0).commonAncestorContainer));
}

// Whether the panel is to be left as it is now; if so, it is brought up to
// date later.
function detailsFrozen() {
  if (!detailsHeld && !selectingInDetails() && !choosingInDetails())
    return false;
  detailsDeferred = true;
  return true;
}

function catchUp() {
  if (detailsDeferred && !detailsHeld && !selectingInDetails() &&
      !choosingInDetails()) {
    detailsDeferred = false;
    update();
  }
}

document.addEventListener("selectionchange", catchUp);
// After a choice, or leaving the list: once it no longer has the focus.
$("details").addEventListener("focusout", () => setTimeout(catchUp, 0));
$("details").addEventListener("change", (e) => {
  if (e.target.tagName === "SELECT")
    e.target.blur();
});
$("details").addEventListener("pointerdown", () => {
  detailsHeld = true;
});
for (const type of ["pointerup", "pointercancel"]) {
  window.addEventListener(type, () => {
    if (!detailsHeld)
      return;
    detailsHeld = false;
    if (detailsDeferred) {
      detailsDeferred = false;
      setTimeout(update, 0);
    }
  });
}

// Properties of the selected element, read once per second while the
// details panel is open.
let propsTimer = null;
// The last answer, to fill a rebuilt panel at once: {id, data}.
let propsLast = { id: null, data: null };

async function refreshProperties() {
  clearTimeout(propsTimer);
  // Not while a click is being made on the panel (its rows are rebuilt).
  if (detailsHeld) {
    propsTimer = setTimeout(refreshProperties, 200);
    return;
  }
  const id = state.selected;
  if (id !== null) {
    let data = null;
    if (state.viewing) {
      data = state.viewing.properties.get(id) ?? null;
    } else {
      try {
        const r = await fetch(`/api/properties?element=${id}`);
        data = r.ok ? (await r.json()).elements[0] : null;
      } catch {
        // Disconnected; the next round tries again.
      }
    }
    if (state.selected === id) {
      propsLast = { id, data };
    }
    if (state.selected === id && !detailsFrozen()) {
      updateProperties($("details"), id, data, pinningFor(id));
      const selection = buildIndex(state.graph).elements.get(id);
      updateLatencyDetails($("details"), latencyDetails(selection));
    }
  }
  propsTimer = setTimeout(refreshProperties, 1000);
}

// Pinning the selected element's properties from the panel.
function pinningFor(id) {
  const path = buildIndex(state.graph).elements.get(id)?.path;
  return path ? {
    has: (name) => elementPins.hasProperty(path, name),
    toggle: (name) => elementPins.toggleProperty(path, name),
  } : null;
}

// The selected sink's timing rows for the details panel, or null.
function sinkDetails(selection) {
  const sink = selection && state.sinks.get(selection.element.id);
  return sink ? sinkRows(sink, pins.unit, syncPairs(sink.path)) : null;
}

// The selected SRT element's or jitter buffer's section, or null.
function transportDetails(selection) {
  const t = selection && state.transport.get(selection.element.id);
  return t ? transportRows(t, pins.unit) : null;
}

// The selected element's QoS rows, or null.
function qosDetails(selection) {
  const qos = selection && state.qos.get(selection.element.id);
  return qos ? qosRows(qos) : null;
}

// The selected element's queue rows for the details panel, or null.
function queueDetails(selection, index) {
  const queue = selection && state.queues.get(selection.element.id);
  return queue ? queueRows(queue, pins.unit,
    (id) => index.padName(id).split(":").pop()) : null;
}

function send(command) {
  if (socket?.readyState === WebSocket.OPEN)
    socket.send(JSON.stringify(command));
}

function showLatencyLabels() {
  view.setLatency(measure.labels(pins.unit));
}

function latencyDetails(selection) {
  if (!selection)
    return null;
  const id = selection.element.id;
  const on = measure.has(selection.path);
  return {
    on,
    toggle() {
      measure.toggle(selection.path);
      syncMeasuring();
      updateLatencyDetails($("details"), latencyDetails(selection));
    },
    rows: latencyRows(measure.result(id), pins.unit,
      selection.element.pads, propsLast.id === id ? propsLast.data?.reported
        : null, on && !state.connected),
    // Only with data going in and out is there a time in between.
    measurable: selection.element.pads.some((p) => p.direction === "sink") &&
      selection.element.pads.some((p) => p.direction === "src"),
    // "latency" under the graph measures every element already.
    all: measure.all,
  };
}

function showMeasureAll() {
  const button = $("measure-all");
  const { pressed, text, title } = measure.button(state.connected);
  button.setAttribute("aria-pressed", String(pressed));
  button.textContent = text;
  button.title = title;
}

function syncMeasuring() {
  if (socket?.readyState === WebSocket.OPEN)
    measure.sync(buildIndex(state.graph).elementPaths);
}

function stopPicking() {
  const pin = state.picking;
  state.picking = null;
  $("pick-hint").hidden = true;
  if (pin) {
    pin.picking = false;
    pins.fill(pin);
  }
}

function updatePaths() {
  measure.updatePaths(buildIndex(state.graph), [...pins.pins.values()]);
}

const AV_SAME = 5e6;

// Extra rows of a pad card: time from its source pad, and A/V sync with
// another pinned sink pad of the other kind.
function extraRows(pin) {
  const rows = {};
  const src = pin.source;
  if (src) {
    const there = measure.path(src.id, pin.id);
    const back = measure.path(pin.id, src.id);
    const span = (m) => `${formatSpan(m.avg, pins.unit)} (` +
      `${formatSpan(m.min, pins.unit)} – ${formatSpan(m.max, pins.unit)})`;
    const short = src.name.split("/").pop();
    const key = (a, b) => chartKey("latency", `${a}>${b}`, 0, "avg");
    if (src.upstream) {
      rows.path = { label: `from ${short}`, chart: key(src.path, pin.path),
        labelTitle:
        `Time from ${src.name} to this pad, last second (avg, min – max)`,
      text: !there ? "waiting…" : cannotMeasure(there)
        ? "cannot measure: timestamps change"
        : there.avg === null ? "waiting…" : span(there) };
    } else {
      const label = `vs ${short}`;
      const labelTitle = `${src.name} is on another branch: when the same ` +
        "moment of the stream arrives here compared to there";
      if (there?.avg != null)
        rows.path = { label, labelTitle, chart: key(src.path, pin.path),
          text: `${formatSpan(there.avg, pins.unit)} later` };
      else if (back?.avg != null)
        rows.path = { label, labelTitle, chart: key(pin.path, src.path),
          text: `${formatSpan(back.avg, pins.unit)} earlier` };
      else
        rows.path = { label, labelTitle, text: "waiting…" };
    }
  }

  const kind = sinkKind(pin);
  // The test signal measured at its sink: that, with the other sink
  // pinned if one is.
  const pairs = kind ? syncPairs(sinkPath(pin)) : [];
  if (pairs.length) {
    const pinned = (path) => [...pins.pins.values()].some((p) =>
      p !== pin && sinkPath(p) === path);
    const pair = pairs.find((p) => pinned(kind === "video" ? p.audio
      : p.video)) ?? pairs[0];
    const row = syncRow(pair, sinkPath(pin), pins.unit);
    rows.av = { label: "A/V sync", labelTitle: "From the A/V sync test " +
      "signal (sync-test=on)", text: row.text, title: row.title,
    chart: row.keys };
    return rows;
  }
  const other = kind && [...pins.pins.values()].find((p) => p !== pin &&
    sinkKind(p) === (kind === "audio" ? "video" : "audio"));
  const mine = pin.stats?.last?.delay;
  const theirs = other?.stats?.last?.delay;
  if (other && mine != null && theirs != null) {
    const audio = kind === "audio" ? mine : theirs;
    const video = kind === "audio" ? theirs : mine;
    const diff = Math.max(video, 0) - Math.max(audio, 0);
    rows.av = { label: "A/V", labelTitle: "From the delays of the audio and " +
      "video sink pads: a sink that is late plays behind the other",
    text: Math.abs(diff) < AV_SAME ? "in sync"
      : `${diff > 0 ? "video" : "audio"} ${formatSpan(Math.abs(diff),
        pins.unit)} behind ${diff > 0 ? "audio" : "video"}` };
  }
  return rows;
}

// The A/V sync pairs a sink (its path) is in.
function syncPairs(path) {
  return path ? state.sync.filter((p) => p.video === path ||
    p.audio === path) : [];
}

// The path of the sink element a pinned pad is the input of, or null.
function sinkPath(pin) {
  if (pin.id === null)
    return null;
  return (shown.index ?? buildIndex(state.graph)).pads.get(pin.id)?.element
    ?.path ?? null;
}

// "audio" or "video" for a pinned pad of a sink element, else null.
function sinkKind(pin) {
  if (pin.id === null)
    return null;
  const p = (shown.index ?? buildIndex(state.graph)).pads.get(pin.id);
  if (!p || p.pad.direction !== "sink" ||
      p.element.pads.some((x) => x.direction === "src"))
    return null;
  const caps = p.pad.caps || "";
  return caps.startsWith("audio/") ? "audio"
    : caps.startsWith("video/") ? "video" : null;
}

function applyLatency(latency) {
  measure.apply(latency);
  showLatencyLabels();
  showMeasureAll();
  if (detailsFrozen())
    return;
  const index = buildIndex(state.graph);
  updateLatencyDetails($("details"), latencyDetails(
    index.elements.get(state.selected)));
}

function applyLevels(levels) {
  state.queues = new Map(levels.queues.map((q) => [q.element, q]));
  // Recordings before 0.15 have none.
  state.sinks = new Map((levels.sinks ?? []).map((s) => [s.element, s]));
  // With sync-test only (since 0.23).
  state.sync = levels.sync ?? [];
  state.qos = new Map((levels.qos ?? []).map((q) => [q.element, q]));
  state.transport = new Map((levels.transport ?? []).map((t) =>
    [t.element, t]));
  state.pipelineTimes = new Map(levels.pipelines.map((p) =>
    [p.element, p]));
  view.setLevels(state.queues);
  showTimes(currentPipeline());
  state.levelsTime = levels.time;
  if (detailsFrozen())
    return;
  const index = buildIndex(state.graph);
  const selected = index.elements.get(state.selected);
  // Sections the panel was built without (selected before the first
  // levels) or with (no longer such values): built again.
  const sections = [[".sink-timing", sinkDetails(selected)],
    [".element-qos", qosDetails(selected)],
    [".element-transport", transportDetails(selected)]];
  if (selected && sections.some(([cls, rows]) =>
    Boolean(rows) !== Boolean($("details").querySelector(cls)))) {
    update();
    return;
  }
  updateQueueDetails($("details"), queueDetails(selected, index));
  updateSinkTiming($("details"), sinkDetails(
    index.elements.get(state.selected)));
  updateSinkTiming($("details"), qosDetails(
    index.elements.get(state.selected)), "element-qos");
  updateSinkTiming($("details"), transportDetails(
    index.elements.get(state.selected))?.rows, "element-transport");
  updateAppStream($("details"), state.queues.get(state.selected));
  updateAppLink($("details"), state.queues.get(state.selected), state.queues,
    levels.time, jumpTo, levels.pipelines);
}

// Shows the element with this id, in whichever pipeline holds it.
function jumpTo(id) {
  const element = buildIndex(state.graph).elements.get(id);
  if (!element)
    return;
  const top = element.path.split("/")[0];
  const pipeline = state.graph.pipelines.find((p) => p.path === top);
  if (pipeline && pipeline.id !== state.pipelineId) {
    state.pipelineId = pipeline.id;
    $("pipeline-select").value = String(pipeline.id);
  }
  view.handlers.select(id);
  // The other end's details from their top.
  $("details").scrollTop = 0;
}

// Recordings shown read-only: the program's state is set aside meanwhile.

// Nothing of what was shown is left: the one place for opening and closing
// a recording.
function resetView() {
  stopPlaying();
  closeEdit();
  stopPicking();
  tooltip.hide();
  state.graph = { pipelines: [], links: [] };
  lastAlive.graph = null;
  lastAlive.findings = null;
  state.selected = null;
  state.known = new Map();
  state.places = { tops: new Map() };
  pins.replaceAll([]);
  elementPins.replaceAll([]);
  findings.apply({ findings: [] });
  showProblems();
  log.reset();
  measure.disconnected();
  applyLevels({ queues: [], pipelines: [] });
  showLatencyLabels();
  $("ended").hidden = true;
  $("lost").hidden = true;
  recordings.showError(null);
}

// Properties of an element from a recording: the latest value of each.
function keepProperties(entry) {
  const known = state.viewing.properties.get(entry.element);
  const byName = new Map((known?.properties ?? []).map((p) => [p.name, p]));
  for (const p of entry.properties ?? [])
    byName.set(p.name, p);
  state.viewing.properties.set(entry.element, { element: entry.element,
    path: entry.path, properties: [...byName.values()] });
}

// A file whose content does not fit (edited, or from a newer version that
// changed a message) is closed again, with a word why.
function damaged(name) {
  closeRecording();
  recordings.showError(`${name} cannot be shown: its content is damaged.`);
}

// source: the list's row, {name} or {file}, marked as shown; title: what
// the bar says instead of the program and the date (a demo's title).
function openRecording(text, name, source, title = null) {
  try {
    if (showRecording(text, name, title))
      recordings.setShown(source);
  } catch {
    damaged(name);
  }
}

function showRecording(text, name, title = null) {
  const lines = text.split("\n").filter((line) => line.trim());
  let header = null;
  try {
    header = JSON.parse(lines[0]);
  } catch {
    // Not JSON: said below.
  }
  if (header?.format !== "pipeline-monitor-recording" ||
      header.version !== 1 || !Number.isFinite(header.started)) {
    recordings.showError(`${name} is not a recording this page can open.`);
    return;
  }
  const messages = [];
  for (const line of lines.slice(1)) {
    try {
      messages.push(JSON.parse(line));
    } catch {
      // A last line cut off by a crash.
    }
  }
  const byType = { graph: [], log: [], findings: [], levels: [], latency: [],
    properties: [], pads: [], "pad-events": [], audio: [], video: [],
    metadata: [] };
  // Only messages of the types shown, with their times.
  for (const message of messages)
    if (Object.hasOwn(byType, message?.type) &&
        Number.isFinite(message.time))
      byType[message.type].push(message);
  // A graph that is not one makes the whole file damaged, found now
  // rather than when the slider reaches it.
  if (byType.graph.some((g) => !Array.isArray(g.pipelines)))
    throw new Error("damaged graph");
  // Sampled once a second: not a moment (step) of its own, so not in
  // byType; but the slider reaches every sample.
  const performance = messages.filter((m) => m?.type === "performance")
    .map(cleanPerformance).filter(Boolean);
  // The page's view sent while the program recorded (not a step either).
  const sentViews = messages.filter((m) => m?.type === "view" &&
    m.view && typeof m.view === "object");
  // From its first message shown: the header's time is a moment before it.
  const times = [...Object.values(byType).flat(), ...performance]
    .map((m) => m.time);
  const start = times.length
    ? times.reduce((first, t) => Math.min(first, t)) : header.started;
  const end = times.reduce((latest, t) => Math.max(latest, t), start);
  resetView();
  state.viewing = { name, header, properties: new Map(), byType, start, end,
    at: start, shownGraph: undefined, speed: 1, timer: null,
    steps: recordedSteps(byType), emptyKey: null, performance };
  // A recording the program made: the page's view sent while it ran.
  const recorded = header.view ?? sentViews.at(-1)?.view ?? {};
  // A recording with charts opens with them shown.
  if (charts.showRecorded(recorded.charts)) {
    dock.open("charts");
  } else {
    charts.endRecorded();
    charts.render();
  }
  showProblemMarks(state.viewing);
  state.collapsed = new Set(Array.isArray(recorded.collapsed)
    ? recorded.collapsed : []);
  // The page's pins when it recorded, as read-only cards.
  const saved = (list) => (Array.isArray(list) ? list : [])
    .filter((p) => typeof p?.path === "string");
  // None named (a recording the tracer made for a problem): the pads it
  // has pictures, sound or events of, which were pinned.
  const pinned = saved(recorded.pins);
  pins.replaceAll(pinned.length ? pinned
    : watchedPads(byType).map((path) => ({ path })));
  elementPins.replaceAll(saved(recorded.element_pins).map((p) => ({ ...p,
    props: Array.isArray(p.props) ? p.props.filter((n) =>
      typeof n === "string") : [] })));
  state.selectedPath = typeof recorded.selected === "string"
    ? recorded.selected : null;
  state.reselect = state.selectedPath !== null;
  document.body.classList.add("viewing");
  const program = header.hello?.program ?? "a program";
  const when = new Date(header.started / 1000).toLocaleString();
  const dot = header.source === "dot";
  document.body.classList.toggle("viewing-dot", dot);
  $("viewing-text").textContent = dot
    ? `${header.name ?? "A .dot file"}: GStreamer's graph of one moment`
    : title ?? (header.kind === "snapshot"
      ? `Snapshot of ${program}, ${when}`
      : header.kind === "problem" && typeof header.reason === "string"
        ? `Recording of ${program}, ${when}, around: ${header.reason}`
        : `Recording of ${program}, ${when}`);
  $("playback").hidden = header.kind === "snapshot";
  $("speed").textContent = "1×";
  $("viewing").hidden = false;
  // A snapshot is one moment: all of it (its messages come a few ms apart).
  seekTo(header.kind === "snapshot" ? end : start);
  if (header.kind !== "snapshot")
    glowPlay();
  return true;
}

// The pads a recording has pictures, sound, metadata or events of, in the
// order they first come.
function watchedPads(byType) {
  const paths = new Set();
  for (const type of ["video", "audio", "metadata", "pad-events"])
    for (const m of byType[type] ?? [])
      for (const value of Object.values(m))
        if (Array.isArray(value))
          for (const e of value)
            if (typeof e?.pad_path === "string")
              paths.add(e.pad_path);
  return [...paths];
}

// The last message of a list (in time order) at or before t, or null.
// What each pad had at t, from the messages up to MEDIA_BACK before: a
// message holds only the pads with something new that second.
const MEDIA_BACK = 3e6;
function mediaAt(list, member, t) {
  const newest = latestAt(list, t);
  if (!newest)
    return null;
  const seen = new Set();
  const entries = [];
  for (let i = list.indexOf(newest); i >= 0 && list[i].time >= t - MEDIA_BACK;
    i--) {
    for (const e of list[i][member] || []) {
      if (!seen.has(e.pad)) {
        seen.add(e.pad);
        entries.push(e);
      }
    }
  }
  return { ...newest, [member]: entries };
}

function latestAt(list, t) {
  let lo = 0;
  let hi = list.length;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (list[mid].time <= t)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo > 0 ? list[lo - 1] : null;
}

const NO_LATENCY = { elements: [], paths: [],
  all: { on: false, buffers_per_s: 0, stopped_rate: null } };

// m:ss.mmm, or h:mm:ss.mmm from an hour on.
function clock(us) {
  const ms = Math.max(0, Math.floor(us / 1000));
  const s = Math.floor(ms / 1000);
  const tail = `${String(s % 60).padStart(2, "0")}.` +
    String(ms % 1000).padStart(3, "0");
  const m = Math.floor(s / 60);
  return m >= 60
    ? `${Math.floor(m / 60)}:${String(m % 60).padStart(2, "0")}:${tail}`
    : `${m}:${tail}`;
}

// A time typed as 7.25, 0:07.250 or 1:02:03: µs from the start, or null.
function parseClock(text) {
  const parts = text.trim().split(":");
  if (parts.length > 3 || parts.some((p) => !/^\d+(\.\d*)?$/.test(p)) ||
      parts.slice(0, -1).some((p) => p.includes(".")))
    return null;
  const seconds = parts.reduce((total, p) => total * 60 + Number(p), 0);
  return Number.isFinite(seconds) ? Math.round(seconds * 1e6) : null;
}

// The moments when something new was recorded: messages less than 10 ms
// apart are one step. Each step: [first time, last time].
// Where problems start in a recording: each problem when it appears (again,
// after it was gone), as marks under the slider; a click goes there.
function problemStarts(byType) {
  const starts = [];
  let shown = new Set();
  for (const m of byType.findings ?? []) {
    const now = new Set();
    for (const f of m.findings ?? []) {
      now.add(f.id);
      if (!shown.has(f.id))
        starts.push({ time: m.time, id: f.id, text: f.text,
          severity: f.severity });
    }
    shown = now;
  }
  return starts;
}

function showProblemMarks(v) {
  const box = $("seek-marks");
  box.replaceChildren();
  if (!v)
    return;
  const span = v.end - v.start;
  for (const p of problemStarts(v.byType)) {
    const mark = document.createElement("span");
    mark.className = `seek-mark ${p.severity ?? "warning"}`;
    mark.style.left = `${span > 0 ? 100 * (p.time - v.start) / span : 0}%`;
    tip(mark, `${clock(p.time - v.start)} ${p.text ?? p.id}`);
    mark.addEventListener("click", () => seek(p.time));
    box.append(mark);
  }
}

function recordedSteps(byType) {
  const times = Object.values(byType).flat().map((m) => m.time)
    .sort((a, b) => a - b);
  const steps = [];
  for (const t of times) {
    const last = steps.at(-1);
    if (last && t - last[1] < 10000)
      last[1] = t;
    else
      steps.push([t, t]);
  }
  return steps;
}

// The step shown at t, from 1; 0 before the first.
function stepAt(steps, t) {
  let lo = 0;
  let hi = steps.length;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (steps[mid][0] <= t)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo;
}

// The step whose moment is nearest to t, from 1; halfway goes to the later.
function nearestStep(steps, t) {
  const after = steps.findIndex((s) => s[1] >= t);
  if (after < 0)
    return steps.length;
  if (after === 0)
    return 1;
  return t - steps[after - 1][1] < steps[after][1] - t ? after : after + 1;
}

// A step's moment: its last message, so all of it is shown.
function goToStep(n) {
  const v = state.viewing;
  if (!v || !v.steps.length)
    return;
  stopPlaying();
  seek(v.steps[Math.max(1, Math.min(n, v.steps.length)) - 1][1]);
}

// Shows the recording as it was at t (µs since 1970).
function seek(t) {
  try {
    seekTo(t);
  } catch {
    damaged(state.viewing.name);
  }
}

function seekTo(t) {
  const v = state.viewing;
  v.at = Math.max(v.start, Math.min(t, v.end));
  charts.drawSoon();
  const at = v.at;
  // Everything as recorded at t, so that the graph and the levels are of
  // the same moment.
  const graph = latestAt(v.byType.graph, at);
  if (graph !== v.shownGraph) {
    v.shownGraph = graph;
    if (graph)
      handleMessage(graph);
    else {
      state.graph = { pipelines: [], links: [] };
      update();
    }
  }
  findings.apply(latestAt(v.byType.findings, at) ?? { findings: [] });
  showProblems();
  applyLevels(latestAt(v.byType.levels, at) ?? { queues: [], pipelines: [] });
  applyLatency(latestAt(v.byType.latency, at) ?? NO_LATENCY);
  log.reset();
  for (const message of v.byType.log) {
    if (message.time > at)
      break;
    log.apply(message);
  }
  v.properties = new Map();
  for (const message of v.byType.properties) {
    if (message.time > at)
      break;
    message.elements.filter((e) => !e.gone).forEach(keepProperties);
  }
  pins.showStats(latestAt(v.byType.pads, at), {
    audio: mediaAt(v.byType.audio, "audio", at),
    video: mediaAt(v.byType.video, "video", at),
    metadata: latestAt(v.byType.metadata, at),
    kept: { audio: v.byType.audio.length > 0,
      video: v.byType.video.length > 0 },
    at,
  });
  pins.showEvents(v.byType["pad-events"].filter((m) => m.time <= at));
  elementPins.showStats({ time: at, elements: [...v.properties.values()] });
  refreshProperties();
  if (dock.current === "performance")
    showPerformance();
  const span = v.end - v.start;
  $("seek").value = span > 0 ? String(Math.round((at - v.start) / span *
    1000)) : "1000";
  $("play-time").textContent = `${clock(at - v.start)} / ${clock(span)}`;
  $("play-step").textContent =
    `step ${stepAt(v.steps, at)} / ${v.steps.length}`;
  $("step-back").disabled = stepAt(v.steps, at) <= 1;
  $("step-next").disabled = stepAt(v.steps, at) >= v.steps.length;
  showEmptyMoment();
}

// Where the recording has no pipeline: when it appears or went, and a way
// there.
function showEmptyMoment() {
  const v = state.viewing;
  const box = $("empty-moment");
  if (!v || state.graph.pipelines.length) {
    box.hidden = true;
    if (v)
      v.emptyKey = null;
    return;
  }
  const full = v.byType.graph.filter((g) => g.pipelines?.length);
  const before = full.findLast((g) => g.time <= v.at);
  const after = full.find((g) => g.time > v.at);
  // When the pipeline seen last was gone: the first graph after it.
  const gone = before && v.byType.graph.find((g) => g.time > before.time);
  const key = `${before?.time}/${after?.time}`;
  box.hidden = false;
  if (v.emptyKey === key)
    return;
  v.emptyKey = key;
  const at = (t) => clock(t - v.start);
  const button = (text, t) => {
    const b = document.createElement("button");
    b.textContent = text;
    b.addEventListener("click", () => {
      stopPlaying();
      seek(t);
    });
    return b;
  };
  const text = document.createElement("p");
  const buttons = document.createElement("p");
  if (!before && !after) {
    text.textContent = "This recording has no pipeline: the program did not " +
      "build one while it was recorded.";
  } else if (!before) {
    text.textContent = `No pipeline yet. The program builds it at ` +
      `${at(after.time)}. Press ▶ to play, or:`;
    buttons.append(button("Go to the first pipeline", after.time));
  } else if (!after) {
    text.textContent = `No pipeline here: the program removed it at ` +
      `${at(gone.time)}.`;
    buttons.append(button("Back to the last pipeline", gone.time - 1));
  } else {
    text.textContent = `No pipeline here: the program removed it at ` +
      `${at(gone.time)} and builds the next one at ${at(after.time)}.`;
    buttons.append(button("Back to the last pipeline", gone.time - 1),
      button("Go to the next pipeline", after.time));
  }
  box.replaceChildren(text, buttons);
}

function stopPlaying() {
  if (state.viewing?.timer) {
    clearInterval(state.viewing.timer);
    state.viewing.timer = null;
  }
  $("play").textContent = "▶";
  $("play").title = "Play (Space)";
}

$("play").addEventListener("click", () => {
  const v = state.viewing;
  if (!v || v.timer) {
    stopPlaying();
    return;
  }
  if (v.at >= v.end)
    seek(v.start);
  $("play").textContent = "❚❚";
  $("play").title = "Pause (Space)";
  v.timer = setInterval(() => {
    seek(v.at + 250000 * v.speed);
    if (v.at >= v.end)
      stopPlaying();
  }, 250);
});
$("seek").addEventListener("input", (e) => {
  const v = state.viewing;
  if (v)
    seek(v.start + (v.end - v.start) * Number(e.target.value) / 1000);
});
$("speed").addEventListener("click", () => {
  const v = state.viewing;
  if (!v)
    return;
  v.speed = v.speed === 1 ? 4 : v.speed === 4 ? 16 : 1;
  $("speed").textContent = `${v.speed}×`;
});

$("step-back").addEventListener("click", () => {
  const v = state.viewing;
  if (v)
    goToStep(stepAt(v.steps, v.at) - 1);
});
$("step-next").addEventListener("click", () => {
  const v = state.viewing;
  if (v)
    goToStep(stepAt(v.steps, v.at) + 1);
});
document.addEventListener("keydown", (e) => {
  const v = state.viewing;
  if (e.altKey || e.ctrlKey || e.metaKey ||
      e.target.closest?.("input, textarea, select, [contenteditable]"))
    return;
  // Space: play and pause a recording, start and stop recording a live
  // pipeline; not when a button or link has the focus (Space presses it).
  if (e.key === " " && !e.target.closest?.("button, a, [role=button]")) {
    const button = v && !$("playback").hidden ? $("play") : $("record");
    if (button && !button.disabled) {
      e.preventDefault();
      button.click();
    }
    return;
  }
  if (!v || $("playback").hidden)
    return;
  if (e.key === "ArrowLeft" || e.key === "ArrowRight") {
    e.preventDefault();
    goToStep(stepAt(v.steps, v.at) + (e.key === "ArrowLeft" ? -1 : 1));
  }
});

// The time and the step: click to type where to go; Enter goes, Esc or a
// click elsewhere cancels.
const EDITS = {
  "play-time": {
    input: "time-input",
    value: (v) => clock(v.at - v.start),
    go(v, text) {
      const t = parseClock(text);
      if (t === null || t > v.end - v.start)
        return `Type a time from ${clock(0)} to ${clock(v.end - v.start)}, ` +
          "for example 7.25 or 0:07.250.";
      goToStep(nearestStep(v.steps, v.start + t));
      return null;
    },
  },
  "play-step": {
    input: "step-input",
    value: (v) => String(stepAt(v.steps, v.at)),
    go(v, text) {
      const n = Number(text.trim());
      if (!/^\d+$/.test(text.trim()) || n < 1 || n > v.steps.length)
        return `Type a step from 1 to ${v.steps.length}.`;
      goToStep(n);
      return null;
    },
  },
};

function closeEdit() {
  for (const [label, edit] of Object.entries(EDITS)) {
    $(label).hidden = false;
    $(edit.input).hidden = true;
  }
  $("play-hint").hidden = true;
}

for (const [label, edit] of Object.entries(EDITS)) {
  const input = $(edit.input);
  $(label).addEventListener("click", () => {
    const v = state.viewing;
    if (!v)
      return;
    closeEdit();
    input.value = edit.value(v);
    $(label).hidden = true;
    input.hidden = false;
    input.focus();
    input.select();
  });
  input.addEventListener("keydown", (e) => {
    if (e.key === "Escape") {
      closeEdit();
      $(label).focus();
    } else if (e.key === "Enter") {
      const problem = edit.go(state.viewing, input.value);
      if (problem === null) {
        closeEdit();
        $(label).focus();
        return;
      }
      $("play-hint").textContent = problem;
      $("play-hint").hidden = false;
      input.classList.remove("shake");
      void input.offsetWidth;
      input.classList.add("shake");
    }
  });
  input.addEventListener("blur", () => {
    if (!input.hidden)
      closeEdit();
  });
}

// After a recording opens, Play glows until the first click or key.
function glowPlay() {
  const play = $("play");
  play.classList.add("glow");
  const stop = () => {
    play.classList.remove("glow");
    document.removeEventListener("pointerdown", stop, true);
    document.removeEventListener("keydown", stop, true);
  };
  document.addEventListener("pointerdown", stop, true);
  document.addEventListener("keydown", stop, true);
  setTimeout(stop, 8000);
}

// Back to the viewer with nothing open; in a tab the live page opened,
// back to the live page (this tab closed, or, where the browser keeps it,
// turned into the live view).
function closeRecording() {
  if (!state.viewing)
    return;
  if (siteList === null && window.opener && !window.opener.closed) {
    window.close();
    setTimeout(() => location.replace(location.pathname), 200);
    return;
  }
  resetView();
  $("play").classList.remove("glow");
  state.viewing = null;
  charts.endRecorded();
  charts.render();
  showProblemMarks(null);
  document.body.classList.remove("viewing-dot");
  recordings.setShown(null);
  $("viewing").hidden = true;
  history.replaceState(null, "", "#viewer");
  update();
  // On the site the welcome is back, and no panel is left showing the
  // recording's problems, log or performance; elsewhere the list.
  dock.open(siteList === null ? "recordings" : null);
}

// A recording in the program's folder (or "opened": the file the command
// was given).
async function openStored(name) {
  const url = name === "opened" ? "api/opened"
    : `api/recordings/${encodeURIComponent(name)}`;
  try {
    const r = await fetch(url);
    if (!r.ok)
      throw new Error(r.statusText);
    let text = await r.text();
    // pipeline-monitor open FILE.dot, shown by its name.
    if (looksLikeDot(text)) {
      const file = /filename="([^"]*)"/.exec(
        r.headers.get("Content-Disposition") || "")?.[1] || name;
      text = dotToRecording(text, file, await factories(), Date.now() * 1000);
    }
    openRecording(text, name, { name });
    history.replaceState(null, "", `#viewer=${encodeURIComponent(name)}`);
  } catch {
    recordings.showError(`Cannot read ${name}.`);
  }
}

// Recordings open in a viewer tab: the live tab keeps monitoring. Tabs
// open only on a click (Open in the list), never later.
function openTab(hash) {
  const tab = window.open(`${location.pathname}${hash}`, "_blank");
  if (!tab)
    recordings.showError("The browser blocked the new tab: allow pop-ups " +
      "for this page.");
  return tab;
}

function openInViewer(name) {
  openTab(`#viewer=${encodeURIComponent(name)}`);
}

// A demo recording of the site, read when it is opened.
// The website counts which of its own recordings are opened (GoatCounter,
// no cookies; its script is only on the website): "open/NAME" for
// demos/NAME.jsonl or episodes/NAME.jsonl. Other files are never counted.
function countOpened(url, tries = 20) {
  let where;
  try {
    where = new URL(url, location.href);
  } catch {
    return;
  }
  const name = where.origin === location.origin
    ? /\/(?:demos|episodes)\/([\w.-]+)\.jsonl$/.exec(where.pathname)?.[1]
    : null;
  if (!name || !document.querySelector("script[data-goatcounter]"))
    return;
  // Its script loads after the page: a link opened at once waits for it.
  if (window.goatcounter?.count)
    window.goatcounter.count({ path: `open/${name}`, title: name,
      event: true });
  else if (tries > 0)
    setTimeout(() => countOpened(url, tries - 1), 250);
}

// Recordings and the demo list are asked for again each time (an unchanged
// file costs a short answer): a browser would keep a replaced one for a while.
const FRESH = { cache: "no-cache" };

async function openDemo(demo) {
  countOpened(demo.url);
  try {
    const r = await fetch(demo.url, FRESH);
    if (!r.ok)
      throw new Error(r.statusText);
    openRecording(await r.text(), demo.title, { url: demo.url }, demo.title);
  } catch {
    recordings.showError(`Cannot read ${demo.title}.`);
  }
}

// A recording from a link (#file=URL; .gz too): added to the list like a
// file from this computer (marked as from the link), then shown. Only
// hosts that allow other sites to read their files (e.g. GitHub raw files,
// gists) can be opened this way.
async function openLink(url) {
  countOpened(url);
  dock.open("recordings");
  let blob;
  try {
    const r = await fetch(url, FRESH);
    if (!r.ok)
      throw new Error(r.statusText);
    // As it comes (a .gz is opened by the list).
    blob = await r.blob();
  } catch {
    recordings.showError(`Cannot read ${url}: its site does not let other ` +
      "pages read it. Download the file and drop it on this page.");
    return;
  }
  const name = decodeURIComponent(new URL(url, location.href).pathname
    .split("/").pop() || "recording.jsonl");
  const file = new File([blob], name);
  const added = await recordings.addFile(file, url);
  if (added && recordings.files.some((f) => f.file === added))
    openFile(added);
}

// The site's demo recordings: [{title, file, kind, started, last, size}].
async function loadDemos() {
  try {
    const r = await fetch(siteList, FRESH);
    const list = await r.json();
    const demos = list.map((d) => ({ ...d,
      url: new URL(d.file, new URL(siteList, location.href)).href }));
    recordings.setDemos(demos);
    showWelcomeDemos(demos);
  } catch {
    recordings.showError("The demo recordings could not be read.");
  }
}

// The site's welcome: a card per demo, its title, what it shows, Open.
function showWelcomeDemos(demos) {
  $("welcome-demos").replaceChildren(...demos.map((d) => {
    const card = document.createElement("div");
    card.className = "welcome-demo";
    const title = document.createElement("h2");
    title.textContent = d.title;
    const text = document.createElement("p");
    text.textContent = d.description ?? "";
    const open = document.createElement("button");
    open.textContent = "Open";
    open.addEventListener("click", () => openDemo(d));
    card.append(title, text, open);
    return card;
  }));
}

$("welcome-open").addEventListener("click", () => $("welcome-file").click());
$("welcome-file").addEventListener("change", async () => {
  const file = $("welcome-file").files[0];
  $("welcome-file").value = "";
  if (!file)
    return;
  const added = await recordings.addFile(file);
  if (added)
    openFile(added);
  else
    dock.open("recordings");
});

// Added files by the viewer tab they were opened in: a tab asks for its
// file once it has loaded (also after a reload).
const tabFiles = new Map();

// A file added from this computer: shown here in a viewer, in a new viewer
// tab from the live page.
function openFile(file) {
  if (viewerMode) {
    file.text().then((text) => openRecording(text, file.name, { file }));
    return;
  }
  const tab = openTab("#viewer-file");
  if (tab)
    tabFiles.set(tab, file);
}

$("viewing-close").addEventListener("click", closeRecording);
// A recording file dropped on the page.
window.addEventListener("dragover", (e) => e.preventDefault());
window.addEventListener("drop", (e) => {
  const files = [...(e.dataTransfer?.files ?? [])];
  if (!files.length)
    return;
  e.preventDefault();
  dock.open("recordings");
  recordings.addFiles(files);
});
window.addEventListener("message", (e) => {
  if (e.origin !== location.origin)
    return;
  if (e.data?.type === "pipeline-monitor-file-wanted" && tabFiles.has(e.source))
    e.source.postMessage({ type: "pipeline-monitor-file",
      file: tabFiles.get(e.source) }, location.origin);
  else if (viewerMode && e.data?.type === "pipeline-monitor-file" &&
      e.data.file instanceof File) {
    recordings.addFile(e.data.file);
    openFile(e.data.file);
  }
});

// A message from the program, or from a recording being shown.
function handleMessage(message) {
  // The pipeline-monitor command serves recordings only: show the viewer.
  if (message.type === "hello" && message.viewer) {
    location.replace(`${location.pathname}#viewer`);
    location.reload();
    return;
  }
  if (message.type === "hello") {
    // Another program: what the charts kept was the old one's.
    if (state.hello && state.hello.pid !== message.pid)
      charts.reset();
    state.hello = message;
    // pin=: the program's pads to pin, as if clicked (on each connection).
    for (const path of Array.isArray(message.pin) ? message.pin : [])
      if (typeof path === "string" && !pins.has(path))
        pins.toggle(path);
  }
  if (message.type === "graph") {
    state.graph = { pipelines: message.pipelines, links: message.links,
      threads: message.threads };
    if (state.graph.pipelines.length)
      lastAlive.graph = state.graph;
    const index = buildIndex(state.graph);
    if (state.reselect) {
      state.selected = index.elementPaths.get(state.selectedPath)?.id ??
        null;
      state.reselect = state.selected === null;
    }
    // A recording's pins find their pads by path (a viewer sends nothing).
    pins.sync(index.padPaths);
    elementPins.sync(index.elementPaths);
    if (!state.viewing) {
      updatePaths();
      syncMeasuring();
    }
    update();
  } else if (message.type === "findings") {
    findings.apply(message);
    if (state.graph.pipelines.length)
      lastAlive.findings = message;
    showProblems();
  } else if (message.type === "performance") {
    message = cleanPerformance(message);
    if (!message)
      return;
    state.performance = message;
    charts.feed(message);
    state.perfHistory = [...state.perfHistory || [], message]
      .filter((m) => m.time > message.time - PERF_WINDOW);
    showThreadCpu();
    showProcess();
    if (dock.current === "performance")
      showPerformance();
  } else if (message.type === "latency") {
    charts.feed(message);
    applyLatency(message);
  } else if (message.type === "levels") {
    charts.feed(message);
    applyLevels(message);
  } else if (message.type === "properties") {
    charts.feed(message);
    elementPins.apply(message);
  } else if (message.type === "pads") {
    charts.feed(message);
    pins.apply(message);
  } else if (message.type === "pad-events") {
    pins.applyEvents(message);
  } else if (message.type === "audio") {
    charts.feed(message);
    pins.applyAudio(message);
  } else if (message.type === "video") {
    charts.feed(message);
    pins.applyVideo(message);
  } else if (message.type === "metadata") {
    pins.applyMeta(message);
  } else if (message.type === "log") {
    log.apply(message);
    if (state.selected !== null)
      update();
  } else if (message.type === "recordings") {
    recordings.apply(message);
  } else if (message.type === "error") {
    recordings.applyError(message);
  } else if (message.type === "bye") {
    ended = true;
    charts.setLive(false);
    // A program usually destroys its pipeline before it exits: show the
    // last state in which there was one.
    if (!state.graph.pipelines.length && lastAlive.graph) {
      state.graph = lastAlive.graph;
      if (lastAlive.findings)
        findings.apply(lastAlive.findings);
      showProblems();
      update();
    }
  }
}

function connect(delay = 1000) {
  const ws = new WebSocket(`ws://${location.host}/ws`);
  const status = $("connection");
  socket = ws;

  ws.onopen = () => {
    status.textContent = "connected";
    status.className = "connection connected";
    $("ended").hidden = true;
    $("lost").hidden = true;
    ended = false;
    state.connected = true;
    sentView = null;
    charts.setLive(true);
    delay = 1000;
    log.reset();
    pins.connected();
    elementPins.connected();
    measure.connected();
    recordings.setConnected(true);
    state.reselect = state.selectedPath !== null;
    showMeasureAll();
  };
  ws.onmessage = (event) => {
    const message = JSON.parse(event.data);
    handleMessage(message);
  };
  ws.onclose = () => {
    // Its last state stays on screen; what the page measures and pins is
    // applied again when a program connects.
    state.connected = false;
    charts.setLive(false);
    measure.disconnected();
    recordings.setConnected(false);
    showMeasureAll();
    update();
    // After "bye" the program has ended, and the page quietly looks for a
    // new run on the same address.
    if (ended) {
      status.textContent = "program ended";
      status.className = "connection ended";
      $("ended").hidden = false;
      setTimeout(() => connect(5000), 5000);
      return;
    }
    status.textContent = "disconnected, retrying";
    status.className = "connection disconnected";
    $("lost").hidden = !state.graph.pipelines.length;
    setTimeout(() => connect(Math.min(delay * 2, 5000)), delay);
  };
}

// A viewer tab talks to the server only about recordings: the list, kept
// up to date, and Delete. The program's live messages are not for it.
function connectViewer(delay = 1000) {
  const ws = new WebSocket(`ws://${location.host}/ws`);
  socket = ws;
  ws.onopen = () => {
    delay = 1000;
    recordings.setConnected(true);
  };
  ws.onmessage = (event) => {
    const message = JSON.parse(event.data);
    if (message.type === "recordings")
      recordings.apply(message);
    else if (message.type === "error")
      recordings.applyError(message);
  };
  ws.onclose = () => {
    recordings.setConnected(false);
    setTimeout(() => connectViewer(Math.min(delay * 2, 5000)), delay);
  };
}

// The program said "bye" before the connection closed.
let ended = false;
// The graph and findings of the last moment a pipeline existed.
const lastAlive = { graph: null, findings: null };

$("pipeline-select").addEventListener("change", (e) => {
  state.pipelineId = Number(e.target.value);
  state.selected = null;
  state.selectedPath = null;
  update();
});
// The pipeline shown, as GStreamer's own .dot (live pages only; hidden in
// recordings). The tracer names the file: <name>_<STATE>_<time>.dot.
$("save-dot").addEventListener("click", () => {
  const pipeline = currentPipeline();
  if (!pipeline || state.viewing)
    return;
  const link = document.createElement("a");
  link.href = `api/dot?pipeline=${pipeline.id}`;
  link.download = "";
  link.click();
});
$("zoom-in").addEventListener("click", () => view.zoomCenter(1.25));
$("zoom-out").addEventListener("click", () => view.zoomCenter(0.8));
$("auto-fit").addEventListener("click", () => {
  view.setAutoFit(!view.autoFit);
  saveFlag(AUTO_FIT_KEY, view.autoFit);
});
$("threads").setAttribute("aria-pressed", String(state.threads));
$("threads").addEventListener("click", () => {
  state.threads = !state.threads;
  saveFlag(THREADS_KEY, state.threads);
  $("threads").setAttribute("aria-pressed", String(state.threads));
  update();
});
$("caps-labels").setAttribute("aria-pressed", String(state.capsLabels));
$("caps-labels").addEventListener("click", () => {
  state.capsLabels = !state.capsLabels;
  saveFlag(CAPS_LABELS_KEY, state.capsLabels);
  $("caps-labels").setAttribute("aria-pressed", String(state.capsLabels));
  state.places = { tops: new Map() };
  update();
});
window.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && state.picking)
    stopPicking();
  if (e.key === "Escape")
    setAbout(false);
});

// The About box under the name in the header.
function setAbout(open) {
  $("about").hidden = !open;
  $("brand").setAttribute("aria-expanded", String(open));
}
$("brand").addEventListener("click", () => setAbout($("about").hidden));
document.addEventListener("pointerdown", (e) => {
  if (!$("about").hidden && !$("about").contains(e.target) &&
      !$("brand").contains(e.target))
    setAbout(false);
});
$("measure-all").addEventListener("click", () => {
  measure.toggleAll();
  showMeasureAll();
  updateLatencyDetails($("details"), latencyDetails(
    buildIndex(state.graph).elements.get(state.selected)));
});
$("time-unit").textContent = `time: ${pins.unit}`;
setPropertyUnit(pins.unit);
$("time-unit").addEventListener("click", () => {
  const unit = TIME_UNITS[(TIME_UNITS.indexOf(pins.unit) + 1) %
    TIME_UNITS.length];
  pins.setUnit(unit);
  // Property times too: in the details and on pinned properties.
  setPropertyUnit(unit);
  elementPins.setUnit(unit);
  if (propsLast.id !== null && propsLast.id === state.selected &&
      !detailsFrozen())
    updateProperties($("details"), propsLast.id, propsLast.data,
      pinningFor(propsLast.id));
  saveFlag(TIME_UNIT_KEY, unit);
  $("time-unit").textContent = `time: ${unit}`;
});
window.addEventListener("resize", () => {
  if (view.autoFit)
    view.fit();
  pins.place();
  elementPins.place();
});

function startViewer() {
  document.body.classList.add("viewing", "viewer-mode");
  $("connection").textContent = "viewer";
  $("connection").className = "connection viewing";
  $("empty").textContent = "Open a recording from the list; add one with " +
    "Add file…, or drop a file on the page.";
  // The published site has the guide next to the viewer.
  if (siteList !== null) {
    $("guide-link").hidden = false;
    $("welcome").hidden = Boolean(state.viewing);
    document.body.classList.toggle("welcoming", !state.viewing);
    const guide = document.createElement("a");
    guide.href = "guide/";
    guide.textContent = "start with the guide";
    $("empty").append(" New here? ", guide, ".");
  }
  // With nothing open yet, the list to open one from (on the site, the
  // welcome).
  if (!location.hash.startsWith("#viewer=") &&
      location.hash !== "#viewer-file" && siteList === null)
    dock.open("recordings");
  // On the site there is no server: demos and added files only.
  if (siteList !== null)
    loadDemos();
  else
    connectViewer();
  const name = location.hash.match(/^#viewer=(.+)$/)?.[1];
  if (name)
    openStored(decodeURIComponent(name));
  const link = location.hash.match(/^#file=(.+)$/)?.[1];
  if (link)
    openLink(decodeURIComponent(link));
  // A #file= link followed while this page is open: the page does not load
  // again, so it is opened here.
  window.addEventListener("hashchange", () => {
    const next = location.hash.match(/^#file=(.+)$/)?.[1];
    if (next)
      openLink(decodeURIComponent(next));
  });
  // A file added in the live tab that opened this one: asked for.
  if (location.hash === "#viewer-file") {
    if (window.opener)
      window.opener.postMessage({ type: "pipeline-monitor-file-wanted" },
        location.origin);
    else {
      dock.open("recordings");
      recordings.showError("The file was added in another tab: add it " +
        "here with Add file….");
    }
  }
}

if (viewerMode)
  startViewer();
else
  connect();
refreshProperties();
