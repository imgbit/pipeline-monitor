// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// The charts' axes: numbers with their units, round steps, time ticks; and
// helpers on a series' points ([time µs, value], oldest first).

// Units shown with a scale: bytes in KB, MB…
export function scaled(unit, v) {
  if (unit === "bytes" || unit === "bytes/s") {
    const steps = ["", "K", "M", "G"];
    let i = 0;
    while (Math.abs(v) >= 1024 && i < steps.length - 1) {
      v /= 1024;
      i++;
    }
    const n = Math.abs(v) >= 100 || i === 0 ? Math.round(v) : v.toFixed(1);
    return `${n} ${steps[i]}B${unit === "bytes/s" ? "/s" : ""}`;
  }
  const n = Math.abs(v) >= 100 ? Math.round(v)
    : Math.abs(v) >= 10 ? v.toFixed(1).replace(/\.0$/, "")
      : v.toFixed(2).replace(/\.?0+$/, "");
  return unit === "%" ? `${n} %` : unit === "% of a core" ? `${n} %`
    : unit ? `${n} ${unit}` : String(n);
}

// A span as M:SS, or H:MM:SS from an hour.
export function clock(us) {
  const s = Math.round(us / 1e6);
  const two = (n) => String(n).padStart(2, "0");
  return s >= 3600 ? `${Math.floor(s / 3600)}:${two(Math.floor(s / 60) % 60)}:${
    two(s % 60)}` : `${Math.floor(s / 60)}:${two(s % 60)}`;
}

// A length of time in words, rounded: "45 s", "4 min", "2 h 10 min".
export function duration(us) {
  const s = Math.round(us / 1e6);
  if (s < 90)
    return `${s} s`;
  const min = Math.round(s / 60);
  if (min < 90)
    return `${min} min`;
  return `${Math.floor(min / 60)} h${min % 60 ? ` ${min % 60} min` : ""}`;
}

// A round step near span / n: 1, 2 or 5 times a power of ten, or of 1024
// for bytes.
export function niceStep(span, n, binary) {
  const raw = span / Math.max(n, 1);
  if (binary && raw >= 1024) {
    const base = 1024 ** Math.floor(Math.log(raw) / Math.log(1024));
    return base * niceStep(raw / base, 1, false);
  }
  const p = 10 ** Math.floor(Math.log10(raw));
  const f = raw / p;
  return p * (f <= 1 ? 1 : f <= 2 ? 2 : f <= 5 ? 5 : 10);
}

const TIME_STEPS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600,
  7200, 10800, 21600, 43200].map((s) => s * 1e6);

// The time ticks between from and to (µs), about one per 100 px; offset:
// labels counted from this time (a recording), or wall clock (live).
export function timeTicks(from, to, width, offset) {
  const want = (to - from) / Math.max(width / 100, 1);
  const step = TIME_STEPS.find((s) => s >= want) ?? TIME_STEPS.at(-1);
  // From 0: no ticks before it.
  if (offset !== null && offset > from)
    from = offset;
  // Ticks fall on whole steps of the shown time: the time of day, or the
  // time since offset.
  const base = offset !== null ? -offset
    : new Date(from / 1000).getTimezoneOffset() * -60e6;
  const ticks = [];
  for (let t = Math.ceil((from + base) / step) * step - base; t <= to;
    t += step) {
    if (offset !== null) {
      ticks.push([t, clock(t - offset)]);
      continue;
    }
    ticks.push([t, timeOfDay(t, step < 60e6)]);
  }
  return ticks;
}

export function timeOfDay(us, seconds) {
  const d = new Date(us / 1000);
  const two = (n) => String(n).padStart(2, "0");
  return `${two(d.getHours())}:${two(d.getMinutes())}` +
    (seconds ? `:${two(d.getSeconds())}` : "");
}

// The usual time between a series' points: the median of up to 200 of
// its spacings.
export function usualSpacing(points) {
  const step = Math.max(1, Math.floor(points.length / 200));
  const gaps = [];
  for (let i = step; i < points.length; i += step)
    gaps.push(points[i][0] - points[i - 1][0]);
  if (!gaps.length)
    return 0;
  gaps.sort((a, b) => a - b);
  return gaps[gaps.length >> 1];
}

export function nearest(points, t) {
  let lo = 0;
  let hi = points.length - 1;
  if (hi < 0)
    return null;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (points[mid][0] < t)
      lo = mid + 1;
    else
      hi = mid;
  }
  const a = points[Math.max(lo - 1, 0)];
  const b = points[lo];
  return Math.abs(a[0] - t) < Math.abs(b[0] - t) ? a : b;
}
