// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// Queue levels and pipeline times from the "levels" message.

import { chartKey } from "./chart-series.js";
import { formatBytes, formatSpan, formatStamp } from "./units.js";

const LIMITS = [["buffers", "buffers"], ["bytes", "bytes"], ["time", "time"]];

// How full a queue is: the most blocking limit over all its levels (a
// queue is full when any limit that is set is reached). Can exceed 1:
// multiqueue raises its limits to avoid deadlocks.
export function queueFill(queue) {
  let best = { ratio: 0, limit: null, level: null };
  for (const level of queue.levels) {
    for (const [key, label] of LIMITS) {
      const max = queue.limits[key];
      if (!max)
        continue;
      const ratio = level[key] / max;
      if (ratio > best.ratio || !best.limit)
        best = { ratio, limit: label, level };
    }
  }
  return best;
}

// The colour and the label use the same rounded percentage: a queue a few
// ns over or under its limit is shown as 100 % and full.
export function fillClass(ratio) {
  const p = Math.round(ratio * 100);
  if (p >= 100)
    return "full";
  return p >= 75 ? "high" : "ok";
}

export function percent(ratio) {
  return `${Math.round(ratio * 100)} %`;
}

function amount(key, value, unit) {
  if (key === "bytes")
    return formatBytes(value);
  if (key === "time")
    return formatSpan(value, unit);
  return String(value);
}

// What appsrc's and appsink's queue does at a limit (from their settings).
const AT_LIMIT = {
  blocks: { appsrc: "the program's push waits for room (block)",
    appsink: "waits for the program to pull, holding up the pipeline" },
  drops: { appsrc: "drops buffers (leaky-type)",
    appsink: "drops buffers (drop / leaky-type)" },
  signals: { appsrc: "only signals enough-data, and keeps queueing" },
};

// appsrc's and appsink's own queue: what this GStreamer can tell.
function appRows(queue, unit) {
  const rows = [];
  if (!queue.levels.length)
    rows.push(["level", "not available before GStreamer 1.28"]);
  for (const level of queue.levels) {
    for (const [key] of LIMITS) {
      const max = queue.limits[key];
      const value = level[key];
      rows.push([key, `${value === null ? "—" : amount(key, value, unit)} / ` +
        (max === null ? "no such limit" : max ? amount(key, max, unit)
          : "no limit")]);
    }
  }
  rows.push(["at a limit", AT_LIMIT[queue.at_limit]?.[queue.kind] ??
    queue.at_limit]);
  const { in: into, out, dropped } = queue.counts ?? {};
  if (into === null || into === undefined)
    rows.push(["in / out / dropped", "not available before GStreamer 1.28"]);
  else
    rows.push(["in / out / dropped", `${into} / ${out} / ${dropped}`]);
  return rows;
}

// appsink -> appsrc links, found from the data: one seen in the last 5 s
// is current; an older one is shown only when no current one is.
export const LINK_FRESH_US = 5e6;

// An appsrc's links: {current, old}; current ones by name (they would
// swap places as each is seen again), old ones the newest first.
export function appsrcLinks(queue, now) {
  const all = queue?.fed_by ?? [];
  return {
    current: all.filter((f) => now - f.last <= LINK_FRESH_US)
      .sort((a, b) => (a.path ?? "").localeCompare(b.path ?? "")),
    old: all.filter((f) => now - f.last > LINK_FRESH_US)
      .sort((a, b) => b.last - a.last),
  };
}

// The appsrcs an appsink's buffers currently leave: [{element, path}].
export function appsinkLinks(sinkId, queues, now) {
  const found = [];
  for (const q of queues.values())
    if (q.kind === "appsrc" && appsrcLinks(q, now).current
      .some((f) => f.element === sinkId))
      found.push({ element: q.element, path: q.path });
  return found;
}

function segmentCell(s, key) {
  if (s === undefined)
    return "—";
  if (s === null)
    return "none";
  if (key === "format" || key === "rate")
    return String(s[key]);
  return s.format === "time" ? clockTime(s[key]) : String(s[key]);
}

// [label, into appsink, out of appsrc, differs]: the same buffer at both
// ends (link), or the appsink's last buffer and segment against the
// appsrc's segment (chosen: not the same buffer, PTS not compared).
// into.pipeline, out.pipeline: the two pipelines' entries of the "levels"
// message, for their clocks and base times. A fifth item, when there, is
// what the row means.
export function linkRows(into, out, same) {
  const rows = [["PTS", clockTime(into.pts), clockTime(out.pts),
    same && into.pts !== out.pts, same
      ? "The same buffer's timestamp (its PTS) as it went into the appsink " +
        "and as it left the appsrc, read by the tracer at each push. The " +
        "program or appsrc (do-timestamp) may change it on the way."
      : "The appsink's last buffer's timestamp, and appsrc's last buffer's " +
        "out: the newest at each end, not known to be the same buffer."]];
  for (const key of ["format", "start", "base", "rate"]) {
    const a = segmentCell(into.segment, key);
    const b = segmentCell(out.segment, key);
    rows.push([`segment ${key}`, a, b, a !== b]);
  }
  // The buffer's running time at each end, from its PTS and segment.
  const runA = runningTime(into.pts, into.segment);
  const runB = runningTime(out.pts, out.segment);
  rows.push(["running time", clockTime(runA), clockTime(runB), false]);
  const p = into.pipeline;
  const q = out.pipeline;
  if (p || q) {
    rows.push(["pipeline", p?.path ?? "—", q?.path ?? "—", false]);
    const clockA = p?.clock ?? "none";
    const clockB = q?.clock ?? "none";
    const sameClock = Boolean(p && q) && clockA === clockB;
    rows.push(["clock", clockA, clockB, Boolean(p && q) && !sameClock]);
    // Only a problem when the timestamps were carried over unchanged.
    const carried = same && into.pts === out.pts;
    // From a millisecond: below what is shown is no difference to see.
    rows.push(["base time", clockTime(p?.base_time), clockTime(q?.base_time),
      carried && p?.base_time != null && q?.base_time != null &&
      Math.abs(p.base_time - q.base_time) >= 1e6]);
    // When each pipeline plays it on its clock (base time + running time),
    // both counted from the appsink pipeline's start: small numbers to
    // compare, rather than the clock's own (time since the computer
    // started, for the system clock).
    const playA = runA === null || p?.base_time == null ? null
      : p.base_time + runA;
    const playB = runB === null || q?.base_time == null ? null
      : q.base_time + runB;
    const from = (t) => t === null ? "—" : t < p.base_time
      ? `−${clockTime(p.base_time - t)}` : clockTime(t - p.base_time);
    let a = "—";
    let b = "—";
    if (playA !== null)
      a = from(playA);
    if (playB !== null && sameClock)
      b = from(playB) + (playA !== null
        ? ` (${signedSpan(playB - playA)})` : "");
    else if (playB !== null)
      b = "different clocks: not comparable";
    rows.push(["plays at", a, b, false,
      `When each pipeline plays this buffer, counted from ${p?.path ?? "the " +
      "appsink's pipeline"}'s start: base time + the buffer's running ` +
      "time (its PTS within its segment), on the clock. The same buffer " +
      "meant for the same moment at both ends shows the same time; the " +
      "difference after it is how much later (or earlier) it plays after " +
      "the program and appsrc. A lost segment, timestamps carried between " +
      "pipelines with different base times, or restamping all show here."]);
  }
  return rows;
}

// (PTS − segment start) / rate + segment base, for a time segment played
// forwards; null when it cannot be told.
function runningTime(pts, segment) {
  if (pts === null || pts === undefined || !segment ||
      segment.format !== "time" || !(segment.rate > 0) || pts < segment.start)
    return null;
  return Math.round((pts - segment.start) / segment.rate) + segment.base;
}

function signedSpan(ns) {
  return `${ns < 0 ? "−" : "+"}${(Math.abs(ns) / 1e9).toFixed(3)} s`;
}

// appsrc's segment sent or appsink's segment received: rows for the
// details panel.
export function appStreamRows(queue) {
  const s = queue.segment;
  const at = (v) => s.format === "time" ? clockTime(v) : String(v ?? "—");
  return [[queue.kind === "appsrc" ? "segment sent" : "segment received",
    s ? `${s.format}, from ${at(s.start)}, base ${at(s.base)}` +
      (s.rate !== 1 ? `, rate ${s.rate}` : "") : "none yet"]];
}

// Rows for the tooltip and the details panel; padName(id) names a
// multiqueue pad.
export function queueRows(queue, unit, padName) {
  if (queue.kind === "appsrc" || queue.kind === "appsink")
    return appRows(queue, unit);
  const rows = [];
  queue.levels.forEach((level, i) => {
    const prefix = level.pad ? `${padName(level.pad)} ` : "";
    for (const [key] of LIMITS) {
      const max = queue.limits[key];
      // With a limit: the level, or how full it is.
      rows.push([`${prefix}${key}`, `${amount(key, level[key], unit)} / ` +
        (max ? amount(key, max, unit) : "no limit"), undefined,
      [key, ...max ? [`${key}_pct`] : []].map((f) =>
        chartKey("queue", queue.path, i, f)).join("\n")]);
    }
  });
  rows.push(["overruns", String(queue.overruns)]);
  rows.push(["underruns", String(queue.underruns)]);
  if (queue.buffering !== null)
    rows.push(["buffering", `${queue.buffering} %`]);
  if (queue.leaky && queue.leaky !== "no")
    rows.push(["leaky", `${queue.leaky} (drops instead of blocking)`]);
  return rows;
}

// A pair of sinks measured with the A/V sync test signal ("sync", since
// 0.23, with the tracer's sync-test=on): the text, its explanation and its
// chart keys, seen from the sink with this path.
// named: the other sink in the text too (a sink with several pairs).
export function syncRow(pair, path, unit, named = false) {
  const name = (p) => p.split("/").pop();
  const other = named
    ? ` · ${name(pair.video === path ? pair.audio : pair.video)}` : "";
  const which = `Video at ${name(pair.video)}, audio at ${name(pair.audio)}`;
  const keys = chartKey("sync", `${pair.video}+${pair.audio}`, 0, "mean");
  if (pair.status === "no-signal")
    return { text: `no test signal${other}`, keys, title:
      `${which}: no A/V sync test signal (pmsyncsrc) at one of them, or ` +
      "none for 6 s." };
  if (pair.status === "unpaired")
    return { text: `can't pair flash and beep${other}`, keys, title:
      `${which}: the test signal at both, but no flash and beep of the ` +
      "same moment within 56 s of each other." };
  const span = (ns) => formatSpan(Math.abs(ns), unit);
  const side = (ns) => Math.abs(ns) < 1e6 ? "in sync"
    : `audio ${span(ns)} ${ns > 0 ? "late" : "early"}`;
  const stamped = pair.basis === "timestamps";
  // The average of the last pairs: single ones jump by a camera's frame.
  const text = side(pair.mean ?? pair.offset) +
    (stamped ? " in the timestamps" : "") + other;
  // Numbers only, and only those that say something.
  const lines = [which, `Average of the last ${pair.pairs}: ${side(pair.mean)} ` +
    `(spread ${span(pair.spread)})`, `Last: ${side(pair.offset)}`];
  if (stamped)
    lines.push("By the timestamps: a sink does not wait for the clock");
  else if (Math.abs(pair.stamped - pair.offset) >= 1e6)
    lines.push(`Last, in the timestamps: ${side(pair.stamped)}`);
  if (pair.video_late >= 1e6)
    lines.push(`Last video drawn ${span(pair.video_late)} late`);
  return { text, keys, title: lines.join("\n") };
}

// A sink's timing against the pipeline clock, from "sinks" (since 0.15),
// and its A/V sync pairs. Rows are [label, value, tooltip, chart keys].
export function sinkRows(sink, unit, pairs = []) {
  const when = (ns) => `${formatSpan(Math.abs(ns), unit)} ${ns >= 0
    ? "early" : "late"}`;
  const arrives = "When buffers reach the sink, against their time on the " +
    "pipeline clock. Early: it waits. Late: shown late or dropped.";
  const rows = [];
  const m = sink.margin;
  if (sink.pulls)
    rows.push(["arrives", "not timed", "It pulls its data."]);
  else if (!sink.sync)
    rows.push(["arrives", "not timed", "sync is off: shown as they come."]);
  else if (!m)
    rows.push(["arrives", "not measured yet", "No clock or no buffers."]);
  else {
    // The worst one: the least early (min), or the latest (max).
    rows.push(["arrives", `avg ${when(m.avg)} · ${m.min >= 0 ? "min" : "max"} ` +
      `${when(m.min)}`, arrives, ["avg", "min"].map((f) =>
      chartKey("sink", sink.path, 0, f)).join("\n")]);
    rows.push(["late", `${m.late} of ${m.buffers}`, "In the last second.",
      chartKey("sink", sink.path, 0, "late")]);
  }
  rows.push(["rendered", String(sink.rendered), "Shown so far.",
    chartKey("sink", sink.path, 0, "rendered")]);
  rows.push(["dropped", String(sink.dropped),
    "Too late to show (past max-lateness).",
    chartKey("sink", sink.path, 0, "dropped")]);
  if (sink.ts_offset)
    rows.push(["ts-offset", formatSpan(sink.ts_offset, unit),
      `Shown that much ${sink.ts_offset > 0 ? "later" : "earlier"}.`]);
  if (sink.render_delay)
    rows.push(["render-delay", formatSpan(sink.render_delay, unit),
      "Taken off its time: rendering starts that much earlier."]);
  if (sink.max_lateness >= 0)
    rows.push(["max-lateness", formatSpan(sink.max_lateness, unit),
      "Later than this, it drops them."]);
  for (const pair of pairs) {
    const row = syncRow(pair, sink.path, unit, pairs.length > 1);
    rows.push(["A/V sync", row.text, row.title, row.keys]);
  }
  return rows;
}

// An element's QoS totals (since 0.15): what it dropped instead of passing
// on, as it says in its QoS messages.
export function qosRows(qos) {
  const total = qos.processed === null ? null : qos.processed + qos.dropped;
  return [["dropped", total === null ? String(qos.dropped)
    : `${qos.dropped} of ${total}`,
  "Buffers, in its QoS messages: dropped before the sink.",
  chartKey("qos", qos.path, 0, "dropped")]];
}

// A webrtcbin (since 0.17): the connection, its route, and a row per
// stream and direction.
function webrtcRows(t) {
  const known = (v) => v !== null && v !== undefined;
  const ms = (v) => (known(v) ? `${v < 10 ? v.toFixed(1) : Math.round(v)} ms`
    : "—");
  const rows = [
    ["state", [t.connection, t.ice && `ICE ${t.ice}`,
      t.dtls && `DTLS ${t.dtls}`].filter(Boolean).join(" · ") || "—",
    "The connection, its ICE path and its encryption (DTLS)."],
  ];
  const r = t.route ?? {};
  if (r.local || r.remote)
    rows.push(["route", `${r.local ?? "?"} ↔ ${r.remote ?? "?"}` +
      (r.protocol ? `, ${r.protocol.toUpperCase()}` : ""),
    "This side ↔ the far side. host: direct; srflx: through NAT (STUN); " +
      "relay: through a TURN server."]);
  if (known(t.rtt_ms))
    rows.push(["round trip", ms(t.rtt_ms), "From the far end's reports."]);
  for (const s of t.streams ?? []) {
    const send = s.direction === "send";
    const parts = [s.codec || s.media];
    if (known(s.packets))
      parts.push(`${s.packets} packets`);
    if (known(s.bitrate))
      parts.push(`${Math.round(s.bitrate / 1000)} kbit/s`);
    if (send && known(s.fraction_lost))
      parts.push(`lost ${(s.fraction_lost * 100).toFixed(1)} %`);
    else if (!send && known(s.lost))
      parts.push(`lost ${s.lost}`);
    if (known(s.jitter_ms))
      parts.push(`jitter ${ms(s.jitter_ms)}`);
    const keyframes = (s.pli ?? 0) + (s.fir ?? 0);
    if (s.nack)
      parts.push(`NACK ${s.nack}`);
    if (keyframes)
      parts.push(`keyframe requests ${keyframes}`);
    if (s.discarded)
      parts.push(`discarded ${s.discarded}`);
    if (s.duplicated)
      parts.push(`duplicated ${s.duplicated}`);
    rows.push([`${s.media || "stream"} ${send ? "sent" : "received"}`,
      parts.join(" · "), send
        ? "Loss and jitter as the far end reports them; requests are " +
          "from the far end (NACK: send again; keyframe: a whole picture)."
        : "Loss and jitter as they arrive; requests are this side's."]);
  }
  return { title: "WebRTC", rows };
}

// An SRT element's or a jitter buffer's own counts (since 0.15): a
// section title and its rows; an SRT listener, rows per caller.
export function transportRows(t, unit) {
  const n = (v) => (v === null || v === undefined ? "—" : String(v));
  if (t.kind === "webrtc")
    return webrtcRows(t);
  if (t.kind === "rtp") {
    const k = (field) => chartKey("rtp", t.path, 0, field);
    const rows = [
      ["pushed", n(t.pushed), "Packets passed on so far.", k("pushed")],
      ["lost", n(t.lost), "Never arrived.", k("lost")],
      ["late", n(t.late), "Arrived after their time: dropped.", k("late")],
      ["duplicates", n(t.duplicates), "Arrived more than once.",
        k("duplicates")],
      ["jitter", formatSpan(t.jitter, unit), "Average variation in when " +
        "packets arrive.", k("jitter")],
    ];
    if (t.rtx_requests)
      rows.push(["retransmission", `${t.rtx_success} of ${t.rtx_requests}` +
        ` · RTT ${formatSpan(t.rtx_rtt, unit)}`,
      "Packets asked for again, and how many came."]);
    return { title: "RTP", rows };
  }
  const receive = t.kind === "srt-receive";
  const rows = [];
  t.links.forEach((l, i) => {
    const p = t.links.length > 1 ? `caller ${i + 1} ` : "";
    const k = (field) => chartKey("srt", t.path, i, field);
    rows.push(
      [`${p}packets`, n(l.packets), receive ? "Received so far."
        : "Sent so far.", k("packets")],
      [`${p}lost`, n(l.lost), receive ? "Missing on arrival; asked for " +
        "again." : "Reported missing by the receiver.", k("lost")],
      [`${p}retransmitted`, n(l.retransmitted), receive
        ? "Arrived again after being asked for." : "Sent again.",
      k("retransmitted")],
      [`${p}dropped`, n(l.dropped), "Not through within the latency: gone.",
        k("dropped")],
      [`${p}RTT`, l.rtt_ms === null ? "—" : `${l.rtt_ms} ms`,
        "Round trip time.", k("rtt_ms")],
      [`${p}rate`, l.rate_mbps === null ? "—" : `${l.rate_mbps} Mbit/s`,
        receive ? "Receiving now." : "Sending now.", k("rate_mbps")],
      [`${p}latency`, l.latency_ms === null ? "—" : `${l.latency_ms} ms`,
        "Agreed with the other side.", k("latency_ms")]);
  });
  if (!t.links.length)
    rows.push(["connection", "none yet", "No caller connected."]);
  return { title: "SRT", rows };
}

// H:MM:SS.mmm, short enough for the header.
function clockTime(ns) {
  if (ns === null || ns === undefined)
    return "—";
  const s = Math.floor(ns / 1e9);
  const ms = String(Math.floor(ns / 1e6) % 1000).padStart(3, "0");
  return `${Math.floor(s / 3600)}:${String(Math.floor(s / 60) % 60)
    .padStart(2, "0")}:${String(s % 60).padStart(2, "0")}.${ms}`;
}

// The header line for a pipeline, and the details for its hover text.
export function pipelineTimes(p, unit) {
  const provider = p.clock_provider ? p.clock_provider.split("/").pop()
    : null;
  const clock = p.clock ? `clock ${p.clock}${provider ? ` (${provider})` : ""}`
    : "no clock";
  const position = `position ${clockTime(p.position)}` +
    (p.duration !== null ? ` / ${clockTime(p.duration)}` : "");
  const latency = p.latency
    ? `latency ${formatSpan(p.latency.min, unit)}${p.latency.live ? " live"
      : ""}` : "latency —";
  // The clock's name only in the tooltip: the header has little room.
  const text = [`running ${clockTime(p.running_time)}`, position, latency]
    .join(" · ");
  const title = [
    clock,
    `clock type: ${p.clock_type || "—"}`,
    `clock provider: ${p.clock_provider || "system"}`,
    `clock time: ${formatStamp(p.clock_time, unit)}`,
    `base time: ${formatStamp(p.base_time, unit)}`,
    `running time: ${formatStamp(p.running_time, unit)}`,
    p.latency ? `latency: min ${formatSpan(p.latency.min, unit)}, max ` +
      `${p.latency.max === null ? "none" : formatSpan(p.latency.max, unit)}`
      : "latency: not answered",
  ].join("\n");
  return { text, title };
}
