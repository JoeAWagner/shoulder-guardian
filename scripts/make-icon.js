/**
 * make-icon.js
 * Generates build/icon.png (512×512, for macOS/electron) AND build/icon.ico
 * (multi-resolution, for Windows) — the "Argus radar-eye" emblem.
 *
 * The emblem is rendered NATIVELY at each icon size (16/24/32/48/64/128/256)
 * rather than downscaling one large image, so it stays crisp in the Windows 11
 * taskbar (24px @100%, up to 48px @200%).  Geometry is bold and simple with
 * transparent padding to match Win 11's Fluent icon style.
 *
 * Run:  node scripts/make-icon.js
 * Deps: pngjs (devDependency)
 */

'use strict';

const fs   = require('fs');
const path = require('path');
const { PNG } = require('pngjs');

const RUN_AS_SCRIPT = require.main === module;

function hex(h) {
  return [parseInt(h.slice(1,3),16), parseInt(h.slice(3,5),16), parseInt(h.slice(5,7),16)];
}
const BG    = hex('#0e141c');  // dark lens (carries contrast on light OR dark taskbars)
const CYAN  = hex('#5ad4ff');  // eye / iris (bright)
const RIM   = hex('#2b7d99');  // lens edge + accent ring (dim cyan)
const GLINT = hex('#eaf6ff');
const PUPIL = hex('#05080c');

const cl = v => v < 0 ? 0 : v > 1 ? 1 : v;
const mix = (r, g, b, col, a) => [r + (col[0]-r)*a, g + (col[1]-g)*a, b + (col[2]-b)*a];

// Render the emblem at an arbitrary pixel size → PNG object.
function drawEmblem(SIZE) {
  const png = new PNG({ width: SIZE, height: SIZE, filterType: -1 });
  const CX = SIZE / 2, CY = SIZE / 2;
  const R  = SIZE / 2 - SIZE * 0.06;      // dark lens radius (leaves transparent padding)
  const feather = Math.max(0.6, SIZE / 512 * 0.8);

  // Bold, simple geometry (fractions of the lens radius)
  const EYE_RX = R * 0.66, EYE_RY = R * 0.42;
  const EYE_W  = Math.max(1.1, R * 0.05);
  const IRIS_R = R * 0.28, PUPIL_R = R * 0.14, GLINT_R = R * 0.065;
  const showRing = SIZE >= 48;            // the accent ring only survives at larger sizes

  for (let y = 0; y < SIZE; y++) {
    for (let x = 0; x < SIZE; x++) {
      const idx = (y * SIZE + x) * 4;
      const d = Math.hypot(x - CX, y - CY);

      // Transparent outside the lens
      if (d > R + feather) { png.data[idx+3] = 0; continue; }

      let [r, g, b] = BG;
      let a = cl((R - d) / feather + 0.5);   // soft lens edge → icon alpha

      // Lens rim
      const rim = cl(Math.max(1.0, R*0.03) + 0.5 - Math.abs(d - (R - R*0.03)));
      if (rim > 0) [r,g,b] = mix(r,g,b, RIM, rim * 0.8);

      // Accent ring (larger sizes only)
      if (showRing) {
        const ring = cl(Math.max(1.0, R*0.03) + 0.5 - Math.abs(d - R*0.80));
        if (ring > 0) [r,g,b] = mix(r,g,b, RIM, ring * 0.7);
      }

      // Eye almond outline
      const e     = Math.hypot((x - CX) / EYE_RX, (y - CY) / EYE_RY);
      const eDist = Math.abs(e - 1) * ((EYE_RX + EYE_RY) / 2);
      const eCov  = cl(EYE_W + feather - eDist);
      if (eCov > 0) [r,g,b] = mix(r,g,b, CYAN, eCov);

      // Iris / pupil / glint
      const irisCov = cl(IRIS_R + feather - d);
      if (irisCov > 0) [r,g,b] = mix(r,g,b, CYAN, irisCov);
      const pupilCov = cl(PUPIL_R + feather - d);
      if (pupilCov > 0) [r,g,b] = mix(r,g,b, PUPIL, pupilCov);
      const gd = Math.hypot(x - (CX - R*0.09), y - (CY - R*0.12));
      const glintCov = cl(GLINT_R + feather - gd);
      if (glintCov > 0) [r,g,b] = mix(r,g,b, GLINT, glintCov);

      png.data[idx]   = Math.round(r);
      png.data[idx+1] = Math.round(g);
      png.data[idx+2] = Math.round(b);
      png.data[idx+3] = Math.round(a * 255);
    }
  }
  return png;
}

// Pack PNG buffers into a multi-resolution .ico (PNG-compressed entries).
function buildIco(entries) {   // entries: [{ size, buf }]
  const n = entries.length;
  const header = Buffer.alloc(6);
  header.writeUInt16LE(0, 0); header.writeUInt16LE(1, 2); header.writeUInt16LE(n, 4);
  const dir = Buffer.alloc(16 * n);
  let offset = 6 + 16 * n;
  entries.forEach((e, i) => {
    const o = i * 16;
    dir.writeUInt8(e.size >= 256 ? 0 : e.size, o);      // width  (0 = 256)
    dir.writeUInt8(e.size >= 256 ? 0 : e.size, o + 1);  // height
    dir.writeUInt8(0, o + 2);                            // palette
    dir.writeUInt8(0, o + 3);                            // reserved
    dir.writeUInt16LE(1, o + 4);                         // planes
    dir.writeUInt16LE(32, o + 6);                        // bpp
    dir.writeUInt32LE(e.buf.length, o + 8);              // size
    dir.writeUInt32LE(offset, o + 12);                   // offset
    offset += e.buf.length;
  });
  return Buffer.concat([header, dir, ...entries.map(e => e.buf)]);
}

module.exports = { drawEmblem };
if (!RUN_AS_SCRIPT) return;

const outDir = path.join(__dirname, '..', 'build');
if (!fs.existsSync(outDir)) fs.mkdirSync(outDir, { recursive: true });

// 512px master → icon.png (macOS / electron default)
fs.writeFileSync(path.join(outDir, 'icon.png'), PNG.sync.write(drawEmblem(512)));

// Multi-resolution icon.ico for Windows
const icoSizes = [16, 24, 32, 48, 64, 128, 256];
const entries  = icoSizes.map(size => ({ size, buf: PNG.sync.write(drawEmblem(size)) }));
fs.writeFileSync(path.join(outDir, 'icon.ico'), buildIco(entries));

console.log(`✓ icon.png (512) + icon.ico (${icoSizes.join('/')}) written → ${outDir}`);
