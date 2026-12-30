// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

import { setCounter } from "./dock.js";
import { tip } from "./tooltip.js";
import { DotError, dotToRecording, factories, looksLikeDot } from "./dot.js";

const COMMANDS = ["record-start", "record-stop", "snapshot", "record-delete"];

function add(parent, tag, text, cls) {
  const node = document.createElement(tag);
  if (text !== undefined)
    node.textContent = text;
  if (cls)
    node.className = cls;
  parent.append(node);
  return node;
}

function size(bytes) {
  if (bytes < 1024)
    return `${bytes} B`;
  if (bytes < 1024 * 1024)
    return `${(bytes / 1024).toFixed(0)} KB`;
  if (bytes < 1024 * 1024 * 1024)
    return `${(bytes / 1024 / 1024).toFixed(1)} MB`;
  return `${(bytes / 1024 / 1024 / 1024).toFixed(1)} GB`;
}

// µs to m:ss (h:mm:ss from an hour).
function duration(us) {
  const s = Math.max(0, Math.round(us / 1e6));
  const two = (n) => String(n).padStart(2, "0");
  return s < 3600 ? `${Math.floor(s / 60)}:${two(s % 60)}`
    : `${Math.floor(s / 3600)}:${two(Math.floor(s / 60) % 60)}:${two(s % 60)}`;
}

// A file's name without the usual "pipeline-monitor-" and ".jsonl"; the
// whole name in its tooltip.
function nameCell(row, name) {
  const short = name.replace(/^pipeline-monitor-/, "").replace(/\.jsonl$/, "");
  return tip(add(row, "span", short || name, "rec-name"), name);
}

// A recording's kind; one saved around a problem names it in its tooltip.
function kindCell(row, kind, reason) {
  const cell = add(row, "span", kind ?? "?", "rec-kind");
  if (typeof reason === "string")
    tip(cell, `Saved around: ${reason}`);
  return cell;
}

// Where shared links point: the published viewer (a link to this computer's
// page would mean nothing to someone else).
const SITE = "https://imaginarybit.com/pipeline-monitor/";

export function shareLink(url) {
  return `${SITE}#file=${encodeURIComponent(url)}`;
}

// A recording compressed with gzip (.gz, as many hosts take them): the
// file as it is inside; any other file as it is.
export async function gunzipped(file) {
  const head = new Uint8Array(await file.slice(0, 2).arrayBuffer());
  if (head[0] !== 0x1f || head[1] !== 0x8b)
    return file;
  const blob = await new Response(file.stream().pipeThrough(
    new DecompressionStream("gzip"))).blob();
  return new File([blob], file.name.replace(/\.gz$/i, ""),
    { lastModified: file.lastModified });
}

// What a file holds, from its first and last lines: {kind, reason, started,
// last}, or null if it is not a recording.
async function readSummary(file) {
  const head = (await file.slice(0, 1024 * 1024).text()).split("\n")[0];
  let header;
  try {
    header = JSON.parse(head);
  } catch {
    return null;
  }
  if (header?.format !== "pipeline-monitor-recording" ||
      header.version !== 1 || !Number.isFinite(header.started))
    return null;
  let last = header.started;
  const tail = await file.slice(Math.max(0, file.size - 65536)).text();
  for (const line of tail.split("\n")) {
    try {
      const time = JSON.parse(line)?.time;
      if (Number.isFinite(time))
        last = Math.max(last, time);
    } catch {
      // The first line of the tail is cut; a crash may cut the last.
    }
  }
  return { kind: header.kind, reason: header.reason, started: header.started,
    last };
}

// The recordings panel: Record/Stop, Snapshot, Add file… and the list: the
// recordings in the folder of the program's machine, and files added from
// this computer (kept in this tab only, never sent anywhere).
// handlers: send(command), view() -> what this page shows (saved with a
// recording), open(name), openFile(File), openDemo(demo); viewer: true in
// a viewer tab, where added files open without a server; site: true on
// the published site (no server at all, demo recordings instead).
export class RecordingsView {
  constructor(nodes, handlers) {
    this.nodes = nodes;
    this.handlers = handlers;
    // The added file being shared, and what its share area shows.
    this.sharing = null;
    this.shareState = null;
    this.list = [];
    this.files = [];
    // The site's demo recordings: {title, url, kind, started, last, size}.
    this.demos = [];
    // The recording this tab shows: {name} or {file}, or null.
    this.shown = null;
    // Recordings saved around a problem: the names known (null before the
    // first list; those count as seen), and the ones not looked at yet.
    this.problems = null;
    this.unseen = new Set();
    this.connected = false;
    nodes.record.addEventListener("click", () => {
      this.showError(null);
      this.handlers.send(this.running()?.kind === "recording"
        ? { type: "record-stop" }
        : { type: "record-start", view: this.handlers.view() });
    });
    nodes.addFile.addEventListener("click", () => nodes.fileInput.click());
    nodes.fileInput.addEventListener("change", () => {
      this.addFiles([...nodes.fileInput.files]);
      nodes.fileInput.value = "";
    });
    nodes.snapshot.addEventListener("click", () => {
      this.showError(null);
      this.handlers.send({ type: "snapshot", view: this.handlers.view() });
    });
  }

  // Adds a file to the top of the list (once): from this computer, or
  // from a link (its URL). The file as listed (a .dot read as a
  // recording), or false if it is not one this page can open.
  async addFile(file, link = null) {
    this.showError(null);
    if (!this.filesUsable()) {
      this.showError("Files can be added when the program runs.");
      return false;
    }
    this.dotRefused = null;
    const added = await this.add(file, link);
    if (!added) {
      this.showError(this.dotRefused ??
        `${file.name} is not a recording this page can open.`);
      return false;
    }
    this.render();
    return added;
  }

  // Several files (chosen or dropped together): the first on top; the
  // ones that are not recordings named in one message.
  async addFiles(files) {
    if (files.length === 1)
      return this.addFile(files[0]);
    this.showError(null);
    if (!this.filesUsable()) {
      this.showError("Files can be added when the program runs.");
      return;
    }
    const refused = [];
    for (const file of [...files].reverse())
      if (!(await this.add(file, null)))
        refused.unshift(file.name);
    this.render();
    if (refused.length)
      this.showError("Not recordings this page can open: " +
        `${refused.join(", ")}.`);
  }

  async add(file, link) {
    file = await gunzipped(file).catch(() => null);
    if (!file)
      return false;
    // A GStreamer .dot file: read as a snapshot of one moment.
    const head = await file.slice(0, 256).text().catch(() => "");
    let dot = false;
    if (/\.dot$/i.test(file.name) || looksLikeDot(head)) {
      try {
        const text = await file.text();
        file = new File([dotToRecording(text, file.name, await factories(),
          file.lastModified * 1000)], file.name,
        { lastModified: file.lastModified });
        dot = true;
      } catch (e) {
        if (e instanceof DotError)
          this.dotRefused = `${file.name} is not a GStreamer pipeline ` +
            `graph (${e.message}).`;
        return false;
      }
    }
    const summary = await readSummary(file).catch(() => null);
    if (!summary)
      return false;
    this.files = this.files.filter((f) => f.file.name !== file.name ||
      f.file.size !== file.size || f.file.lastModified !== file.lastModified);
    this.files.unshift({ file, link, ...summary, dot });
    return file;
  }

  setDemos(demos) {
    this.demos = demos;
    this.render();
  }

  setShown(source) {
    this.shown = source ?? null;
    this.render();
  }

  // Marks the row of the recording this tab shows: its Open reads it
  // again (a recording still being written shows its newer part).
  markShown(row, open, shown) {
    if (!shown)
      return;
    row.classList.add("shown");
    row.setAttribute("aria-current", "true");
    open.textContent = "Reload";
    open.title = "Read it again";
  }

  // A live page opens added files in a viewer tab, which needs the
  // program's server; a viewer shows them itself.
  filesUsable() {
    return this.connected || Boolean(this.handlers.viewer);
  }

  running() {
    return this.list.find((r) => r.running);
  }

  // The panel was opened: problem recordings are seen.
  seen() {
    if (this.unseen.size) {
      this.unseen.clear();
      this.render();
    }
  }

  setConnected(connected) {
    this.connected = connected;
    // The program is gone: what it was writing stops there (the file keeps
    // what was written). The list comes from it again when it runs.
    if (!connected)
      for (const r of this.list)
        r.running = false;
    this.render();
  }

  // A "recordings" message.
  apply(message) {
    this.list = message.recordings;
    const saved = this.list.filter((r) => r.kind === "problem" && !r.running)
      .map((r) => r.name);
    if (this.problems === null)
      this.problems = new Set(saved);
    for (const name of saved) {
      if (!this.problems.has(name) && !this.handlers.isOpen?.())
        this.unseen.add(name);
      this.problems.add(name);
    }
    for (const name of this.unseen)
      if (!saved.includes(name))
        this.unseen.delete(name);
    this.folder = message.folder;
    this.fileMax = message.file_max;
    this.totalMax = message.total_max;
    // Why the last recording ended early (e.g. the disk is full).
    if (message.failure && message.failure !== this.failure)
      this.showError(message.failure);
    this.failure = message.failure;
    this.render();
  }

  // An "error" answer: shown if it is about recordings. True if it was.
  applyError(message) {
    if (!COMMANDS.includes(message.command))
      return false;
    this.showError(message.reason);
    return true;
  }

  showError(text) {
    this.nodes.error.textContent = text ?? "";
    this.nodes.error.hidden = !text;
  }

  // A file added from this computer: Open, and Remove (from the list only).
  fileRow(fragment, f) {
    const row = add(fragment, "div", undefined, "rec-row added");
    row.dataset.file = f.file.name;
    add(add(row, "span", undefined, "rec-source"), "span", "file", "rec-tag");
    kindCell(row, f.dot ? ".dot" : f.kind, f.reason);
    nameCell(row, f.file.name);
    tip(add(row, "span", new Date(f.started / 1000).toLocaleString(),
      "rec-time"), f.link ? `${f.file.name}, opened from ${f.link}`
      : `${f.file.name}, added from this computer (not uploaded)`);
    add(row, "span", f.kind === "snapshot" ? "–"
      : duration(f.last - f.started), "rec-duration");
    add(row, "span", size(f.file.size), "rec-size");
    const actions = add(row, "span", undefined, "rec-actions");
    const open = add(actions, "button", "Open", "rec-open");
    open.disabled = !this.filesUsable();
    open.addEventListener("click", () => this.handlers.openFile(f.file));
    this.markShown(row, open, this.shown?.file === f.file);
    if (!f.dot) {
      const share = add(actions, "button", "Share", "rec-share-button");
      share.title = "A link that opens it for anyone";
      share.disabled = !this.filesUsable();
      share.addEventListener("click", () => {
        this.sharing = this.sharing === f ? null : f;
        this.shareState = { typed: "", error: null };
        if (this.sharing && f.link)
          this.copyLink(shareLink(f.link));
        this.render();
      });
    }
    const remove = add(actions, "button", "Remove", "rec-remove");
    remove.disabled = !this.filesUsable();
    remove.title = f.link ? "Remove from the list"
      : "Remove from the list (the file stays on your computer)";
    remove.addEventListener("click", () => {
      this.files = this.files.filter((x) => x !== f);
      this.render();
    });
  }

  // Sharing an added file: its link, or (a file from this computer) where
  // it was put, checked, then its link.
  shareRow(fragment, f) {
    const row = add(fragment, "div", undefined, "rec-share");
    const state = this.shareState;
    if (f.link) {
      const link = add(row, "input", undefined, "rec-share-link");
      link.readOnly = true;
      link.value = shareLink(f.link);
      link.addEventListener("focus", () => link.select());
      const copy = add(row, "button", "Copy", "rec-share-copy");
      copy.addEventListener("click", () => this.copyLink(link.value));
      if (state.copied)
        add(row, "span", "Copied", "rec-share-note");
      return;
    }
    add(row, "span", "Put the file where anyone can read it (a gist, a " +
      "GitHub file; .gz too), then its link:", "rec-share-note");
    const where = add(row, "input", undefined, "rec-share-where");
    where.type = "url";
    where.placeholder = "https://gist.githubusercontent.com/…/run.jsonl";
    where.value = state.typed;
    where.addEventListener("input", () => { state.typed = where.value; });
    const check = add(row, "button", "Get link", "rec-share-check");
    check.addEventListener("click", () => this.checkWhere(f, where.value));
    where.addEventListener("keydown", (e) => {
      if (e.key === "Enter")
        this.checkWhere(f, where.value);
    });
    if (state.error)
      add(row, "span", state.error, "rec-share-note rec-error");
  }

  // Where a file was put: readable by other pages, and the same recording.
  async checkWhere(f, url) {
    const state = this.shareState;
    state.typed = url;
    state.error = null;
    let found = null;
    try {
      const r = await fetch(new URL(url).href, { cache: "no-store" });
      if (!r.ok)
        throw new Error(r.statusText);
      const file = await gunzipped(new File([await r.blob()], "shared"));
      found = await readSummary(file);
    } catch {
      state.error = "Cannot read it from another page: its site does not " +
        "let other pages read it (a gist's or a GitHub file's raw link does).";
    }
    if (found === null && !state.error)
      state.error = "That is not a recording.";
    else if (found && (found.started !== f.started || found.last !== f.last))
      state.error = "That is another recording.";
    else if (found)
      f.link = new URL(url).href;
    if (f.link)
      this.copyLink(shareLink(f.link));
    this.render();
  }

  copyLink(text) {
    navigator.clipboard?.writeText(text).then(() => {
      if (this.shareState) {
        this.shareState.copied = true;
        this.render();
      }
    }, () => {});
  }

  // A demo recording on the site: Open and Download.
  demoRow(fragment, d) {
    const row = add(fragment, "div", undefined, "rec-row demo");
    row.dataset.demo = d.url;
    add(add(row, "span", undefined, "rec-source"), "span", "demo", "rec-tag");
    add(row, "span", d.kind ?? "?", "rec-kind");
    tip(add(row, "span", d.title, "rec-title"), d.title);
    add(row, "span", d.kind === "snapshot" ? "–"
      : d.started && d.last ? duration(d.last - d.started) : "",
    "rec-duration");
    add(row, "span", d.size ? size(d.size) : "", "rec-size");
    const actions = add(row, "span", undefined, "rec-actions");
    const open = add(actions, "button", "Open", "rec-open");
    open.addEventListener("click", () => this.handlers.openDemo(d));
    add(actions, "button", "Download", "rec-download")
      .addEventListener("click", () => {
        const link = document.createElement("a");
        link.href = d.url;
        link.download = d.url.split("/").pop();
        link.click();
      });
    this.markShown(row, open, this.shown?.url === d.url);
  }

  render() {
    const { counter, record, snapshot, rows, note } = this.nodes;
    const running = this.running();
    const recording = running?.kind === "recording";
    setCounter(counter, "Recordings", recording
      ? `● ${duration(running.last - running.started)} · ${size(running.size)}`
      : running ? "saving…" : this.unseen.size ? String(this.unseen.size)
        : null, recording || running ? "recording" : "warning");
    counter.title = this.unseen.size && !running
      ? `${this.unseen.size} saved around a problem since you last looked`
      : "";
    record.textContent = recording ? "■ Stop" : "● Record";
    // A snapshot takes a moment; nothing else starts meanwhile.
    record.disabled = !this.connected || (Boolean(running) && !recording);
    snapshot.disabled = !this.connected || Boolean(running);
    record.title = this.connected ? "Space" : "Needs the program to be running";

    const fragment = document.createDocumentFragment();
    this.nodes.addFile.disabled = !this.filesUsable();
    if (this.handlers.site)
      add(fragment, "div", "Demo recordings, and files you add: they are " +
        "read in this browser and never uploaded.", "rec-offline");
    else if (!this.connected && (this.list.length || this.files.length))
      add(fragment, "div", this.handlers.viewer
        ? "The pipeline-monitor command is not running: its recordings can " +
          "be opened, downloaded and deleted again when it runs. Added " +
          "files open now."
        : "The program is not running: the list works again when it runs. " +
          "To open recordings without it, use the pipeline-monitor " +
          "command.", "rec-offline");
    if (!this.list.length && !this.files.length && !this.demos.length)
      add(fragment, "div", "No recordings yet.", "log-empty");
    else {
      const head = add(fragment, "div", undefined, "rec-columns");
      for (const name of ["", "kind", "name", "started", "length", "size", ""])
        add(head, "span", name);
    }
    for (const f of this.files) {
      this.fileRow(fragment, f);
      if (this.sharing === f)
        this.shareRow(fragment, f);
    }
    for (const d of this.demos)
      this.demoRow(fragment, d);
    for (const r of this.list) {
      const row = add(fragment, "div", undefined,
        `rec-row${r.running ? " running" : ""}`);
      row.dataset.name = r.name;
      add(row, "span", undefined, "rec-source");
      kindCell(row, r.kind, r.reason);
      nameCell(row, r.name);
      add(row, "span", r.started
        ? new Date(r.started / 1000).toLocaleString() : "?", "rec-time");
      add(row, "span", r.kind === "snapshot" ? "–"
        : duration(r.last - r.started), "rec-duration");
      add(row, "span", size(r.size), "rec-size");
      const actions = add(row, "span", undefined, "rec-actions");
      if (r.running) {
        add(actions, "span", r.kind === "snapshot" ? "saving…" : "recording…",
          "muted");
        continue;
      }
      // The files are on the program's machine, served by the program.
      const open = add(actions, "button", "Open", "rec-open");
      open.disabled = !this.connected;
      open.addEventListener("click", () => this.handlers.open(r.name));
      this.markShown(row, open, this.shown?.name === r.name);
      const download = add(actions, "button", "Download", "rec-download");
      download.disabled = !this.connected;
      download.addEventListener("click", () => {
        const link = document.createElement("a");
        link.href = `api/recordings/${encodeURIComponent(r.name)}`;
        link.download = r.name;
        link.click();
      });
      // A second click within 3 s deletes; kept here, as the list is redrawn
      // every second while recording.
      const armed = this.armed?.name === r.name &&
        this.armed.until > Date.now();
      const remove = add(actions, "button", armed ? "Delete?" : "Delete",
        "rec-delete");
      remove.disabled = !this.connected;
      remove.addEventListener("click", () => {
        if (this.armed?.name === r.name && this.armed.until > Date.now()) {
          this.armed = null;
          this.handlers.send({ type: "record-delete", name: r.name });
          return;
        }
        this.armed = { name: r.name, until: Date.now() + 3000 };
        this.render();
        setTimeout(() => this.render(), 3100);
      });
    }
    rows.replaceChildren(fragment);
    note.textContent = this.folder ? `Saved in ${this.folder} on the ` +
      `program's machine. Up to ${size(this.fileMax)} per recording and ` +
      `${size(this.totalMax)} in total; the oldest are removed first. ` +
      "Passwords in addresses and secret properties are hidden; element " +
      "names, caps, properties and messages are in the file." : "";
  }
}
