// SPDX-FileCopyrightText: 2026 Łukasz Huńczak
// SPDX-License-Identifier: LGPL-2.1-or-later

// The few canvas calls a chart is drawn with, written as SVG: the same
// drawing becomes a picture that stays sharp at any size.

const n = (v) => Math.round(v * 10) / 10;
const esc = (t) => String(t).replace(/&/g, "&amp;").replace(/</g, "&lt;")
  .replace(/>/g, "&gt;").replace(/"/g, "&quot;");

export class SvgContext {
  constructor(width, height) {
    this.width = width;
    this.height = height;
    this.canvas = null;
    this.parts = [];
    this.d = "";
    this.fillStyle = "#000";
    this.strokeStyle = "#000";
    this.lineWidth = 1;
    this.globalAlpha = 1;
    this.textAlign = "left";
    this.font = "11px system-ui, sans-serif";
    // Text is measured as the browser would draw it.
    this.measurer = document.createElement("canvas").getContext("2d");
  }

  opacity() {
    return this.globalAlpha < 1 ? ` opacity="${this.globalAlpha}"` : "";
  }

  setTransform() {}

  clearRect() {}

  beginPath() {
    this.d = "";
  }

  moveTo(x, y) {
    this.d += `M${n(x)} ${n(y)}`;
  }

  lineTo(x, y) {
    this.d += `L${n(x)} ${n(y)}`;
  }

  // Whole circles only (the dots), each after a moveTo to its right edge.
  arc(x, y, r) {
    this.d += `A${r} ${r} 0 1 0 ${n(x - r)} ${n(y)}` +
      `A${r} ${r} 0 1 0 ${n(x + r)} ${n(y)}Z`;
  }

  stroke() {
    if (this.d)
      this.parts.push(`<path d="${this.d}" fill="none" stroke="${
        esc(this.strokeStyle)}" stroke-width="${this.lineWidth}" ` +
        `stroke-linejoin="round"${this.opacity()}/>`);
  }

  fill() {
    if (this.d)
      this.parts.push(`<path d="${this.d}" fill="${esc(this.fillStyle)}"${
        this.opacity()}/>`);
  }

  fillRect(x, y, w, h) {
    this.parts.push(`<rect x="${n(x)}" y="${n(y)}" width="${n(w)}" ` +
      `height="${n(h)}" fill="${esc(this.fillStyle)}"${this.opacity()}/>`);
  }

  strokeRect(x, y, w, h) {
    this.parts.push(`<rect x="${n(x)}" y="${n(y)}" width="${n(w)}" ` +
      `height="${n(h)}" fill="none" stroke="${esc(this.strokeStyle)}"${
        this.opacity()}/>`);
  }

  fillText(text, x, y) {
    const anchor = { left: "start", center: "middle", right: "end" }[
      this.textAlign] ?? "start";
    this.parts.push(`<text x="${n(x)}" y="${n(y)}" text-anchor="${anchor}" ` +
      `fill="${esc(this.fillStyle)}"${this.opacity()}>${esc(text)}</text>`);
  }

  measureText(text) {
    this.measurer.font = this.font;
    return this.measurer.measureText(text);
  }

  // The SVG file, on background (a colour).
  svg(background) {
    return `<svg xmlns="http://www.w3.org/2000/svg" width="${this.width}" ` +
      `height="${this.height}" viewBox="0 0 ${this.width} ${this.height}" ` +
      `font-family="system-ui, sans-serif" font-size="11">` +
      `<rect width="100%" height="100%" fill="${esc(background)}"/>` +
      `${this.parts.join("")}</svg>\n`;
  }
}
