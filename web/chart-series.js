// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// What can be charted: a series is named by a key,
// "kind|path|index|field", and read from the messages the page gets (live)
// or a recording holds; nothing new is asked of the program.

// A counter's change over more than this is no rate: the values stopped
// in between (recordings keep one a second, live is 4 a second).
export const COUNT_GAP_US = 2.5e6;
// What each kind of series reads: the message type, where the entry is,
// and per field its label, unit and whether it is a count (charted per
// second).
const FIELDS = {
  queue: { type: "levels", fields: {
    buffers: ["buffers", "buffers"], bytes: ["bytes", "bytes"],
    time: ["time", "ms"], buffers_pct: ["buffers, of its limit", "%"],
    bytes_pct: ["bytes, of its limit", "%"],
    time_pct: ["time, of its limit", "%"] } },
  sink: { type: "levels", fields: {
    avg: ["arrives early (−: late)", "ms"],
    min: ["arrives, the latest (−: late)", "ms"], late: ["late", "%"],
    rendered: ["rendered", "/s", true], dropped: ["dropped", "/s", true] } },
  qos: { type: "levels", fields: { dropped: ["QoS dropped", "/s", true] } },
  // With sync-test (since 0.23); the path is "VIDEO+AUDIO".
  // Its own lane (around 0, beside other times in ms); the sign in its name.
  sync: { type: "levels", fields: {
    offset: ["A/V offset, audio late +", "ms", false, "sync"] } },
  srt: { type: "levels", fields: {
    rtt_ms: ["RTT", "ms"], rate_mbps: ["rate", "Mbit/s"],
    latency_ms: ["latency", "ms"], packets: ["packets", "/s", true],
    lost: ["lost", "/s", true], retransmitted: ["retransmitted", "/s", true],
    dropped: ["dropped", "/s", true] } },
  rtp: { type: "levels", fields: {
    pushed: ["pushed", "/s", true], lost: ["lost", "/s", true],
    late: ["late", "/s", true], duplicates: ["duplicates", "/s", true],
    jitter: ["jitter", "ms"] } },
  pad: { type: "pads", fields: {
    buffers_per_s: ["buffers/s", "/s"], bytes_per_s: ["bytes/s", "bytes/s"],
    gap_min: ["gap min", "ms"], gap_avg: ["gap avg", "ms"],
    gap_max: ["gap max", "ms"], delay: ["delay (late)", "ms"],
    pts: ["PTS", "s"], dts: ["DTS", "s"], running_time: ["running time", "s"],
    duration: ["duration", "ms"], size: ["buffer size", "bytes"],
    buffers: ["buffers in total", "buffers"],
    bytes: ["bytes in total", "bytes"] } },
  audio: { type: "audio", fields: { peak: ["peak", "dBFS"],
    rms: ["RMS", "dBFS"] } },
  video: { type: "video", fields: {
    brightness_avg: ["brightness avg", "%"],
    brightness_max: ["brightness max", "%"] } },
  pipeline: { type: "levels", fields: { latency: ["latency", "ms"],
    position: ["position", "s"] } },
  latency: { type: "latency", fields: { min: ["latency min", "ms"],
    avg: ["latency avg", "ms"], max: ["latency max", "ms"] } },
  process: { type: "performance", fields: {
    cpu: ["CPU", "% of a core"], memory: ["memory", "bytes"] } },
  thread: { type: "performance", fields: { cpu: ["CPU", "% of a core"] } },
};

export function chartKey(kind, path, index, field) {
  return [kind, path ?? "", index ?? "", field].join("|");
}

export function parse(key) {
  const [kind, path, index, field] = key.split("|");
  return { kind, path, index: index === "" ? 0 : Number(index), field };
}

// The channel names of audio pads, by pad path (from their format).
export const channelNames = new Map();

export function seriesInfo(key) {
  const k = parse(key);
  // A pinned element's property, or a field of one ("stats.dropped"); index
  // 1: a time in ns. Properties have no common unit: each its own lane.
  if (k.kind === "prop")
    return { label: `${k.path.split("/").pop()} ${k.field}`, unit:
      k.index === 1 ? "ms" : "", lane: key, count: false,
    type: "properties" };
  const f = FIELDS[k.kind]?.fields[k.field];
  if (!f)
    return null;
  let where = k.kind === "process" ? "program"
    : k.kind === "thread" ? `thread ${k.path}`
    : k.kind === "latency" && k.path.includes(">")
      ? k.path.split(">").map((p) => p.split("/").pop()).join(" → ")
      : k.path.split("/").pop();
  // A/V sync: both sinks.
  if (k.kind === "sync")
    where = k.path.split("+").map((p) => p.split("/").pop()).join(" + ");
  // An audio channel: its element (and pad, unless sink or src) and name.
  if (k.kind === "audio") {
    const [element, pad] = where.split(":");
    where = (pad === "sink" || pad === "src" ? element : where) + " " +
      (channelNames.get(k.path)?.[k.index] ?? String(k.index + 1));
  }
  return { label: `${where}${k.kind === "sync" ? ":" : ""} ${f[0]}`,
    unit: f[1], lane: f[3] ?? f[1],
    count: Boolean(f[2]), type: FIELDS[k.kind].type };
}

const ms = (ns) => (ns === null || ns === undefined ? null : ns / 1e6);

// The value of key in message, or null when it has none.
export function read(key, m) {
  const k = parse(key);
  switch (k.kind) {
  case "queue": {
    const q = m.queues?.find((e) => e.path === k.path);
    const level = q?.levels?.[k.index];
    if (!level)
      return null;
    if (k.field.endsWith("_pct")) {
      const what = k.field.slice(0, -4);
      const max = q.limits?.[what];
      return max && level[what] !== null ? 100 * level[what] / max : null;
    }
    return k.field === "time" ? ms(level.time) : level[k.field] ?? null;
  }
  case "sync": {
    const p = m.sync?.find((e) => `${e.video}+${e.audio}` === k.path);
    return p && p.status === "measured" ? ms(p[k.field]) : null;
  }
  case "sink": {
    const s = m.sinks?.find((e) => e.path === k.path);
    if (!s)
      return null;
    if (k.field === "avg" || k.field === "min")
      return s.margin ? ms(s.margin[k.field]) : null;
    if (k.field === "late")
      return s.margin?.buffers ? 100 * s.margin.late / s.margin.buffers : null;
    return s[k.field] ?? null;
  }
  case "qos":
    return m.qos?.find((e) => e.path === k.path)?.dropped ?? null;
  case "srt": {
    const t = m.transport?.find((e) => e.path === k.path);
    return t?.links?.[k.index]?.[k.field] ?? null;
  }
  case "rtp": {
    const t = m.transport?.find((e) => e.path === k.path);
    if (!t)
      return null;
    return k.field === "jitter" ? ms(t.jitter) : t[k.field] ?? null;
  }
  case "pad": {
    const p = m.pads?.find((e) => e.pad_path === k.path);
    if (!p || p.gone)
      return null;
    if (["pts", "dts", "running_time"].includes(k.field))
      return p.last?.[k.field] == null ? null : p.last[k.field] / 1e9;
    if (["delay", "duration"].includes(k.field))
      return p.last ? ms(p.last[k.field]) : null;
    if (k.field === "size")
      return p.last?.size ?? null;
    if (k.field === "buffers" || k.field === "bytes")
      return p[k.field] ?? null;
    if (k.field.startsWith("gap_"))
      return ms(p.window?.[k.field]);
    return p.window?.[k.field] ?? null;
  }
  case "audio": {
    // Live one window per message; a recording keeps the loudest of each
    // second.
    const e = m.audio?.find((x) => x.pad_path === k.path);
    if (e?.positions)
      channelNames.set(k.path, e.positions);
    const l = e?.levels?.[k.index];
    const values = (l?.[k.field] ?? []).filter((v) => v !== null);
    return values.length ? Math.max(...values) : null;
  }
  case "video": {
    const p = m.video?.find((e) => e.pad_path === k.path)?.picture;
    return typeof p?.[k.field] === "number" ? 100 * p[k.field] : null;
  }
  case "pipeline": {
    const p = m.pipelines?.find((e) => e.path === k.path);
    if (!p)
      return null;
    return k.field === "latency" ? ms(p.latency?.min)
      : p.position == null ? null : p.position / 1e9;
  }
  case "latency": {
    const e = [...m.elements || [], ...m.paths || []].find((x) =>
      x.path === k.path || `${x.from_path}>${x.to_path}` === k.path);
    return ms(e?.measured?.[k.field]);
  }
  case "process":
    if (!m.process)
      return null;
    return k.field === "cpu" ? (m.process.cpu === null ? null
      : 100 * m.process.cpu) : m.process.memory;
  case "prop": {
    const [name, field] = k.field.split(".");
    const p = m.elements?.find((e) => e.path === k.path)?.properties
      ?.find((e) => e.name === name);
    const value = field ? p?.value?.fields?.[field] : p?.value;
    if (typeof value !== "number")
      return null;
    return k.index === 1 ? value / 1e6 : value;
  }
  case "thread": {
    // Named ones by name; others by their system id ("#12417").
    const t = m.threads?.find((e) => (e.name || `#${e.os}`) === k.path);
    return t && t.cpu !== null ? 100 * t.cpu : null;
  }
  default:
    return null;
  }
}

// A series' points from a list of messages, oldest first; counts become
// their change per second.
export function pointsFrom(key, info, messages) {
  const out = [];
  let prev = null;
  for (const m of messages) {
    const raw = read(key, m);
    if (raw === null || raw === undefined || Number.isNaN(raw))
      continue;
    if (!info.count) {
      out.push([m.time, raw]);
      continue;
    }
    if (prev && m.time > prev[0] && raw >= prev[1] &&
        m.time - prev[0] <= COUNT_GAP_US)
      out.push([m.time, (raw - prev[1]) * 1e6 / (m.time - prev[0])]);
    prev = [m.time, raw];
  }
  return out;
}
