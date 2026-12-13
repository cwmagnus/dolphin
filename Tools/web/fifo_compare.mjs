// Compares frame dumps of FIFO logs played with two video backends, e.g. WebGL against the
// software renderer, to find rendering differences.
//
//   node Tools/web/fifo_compare.mjs A.png B.png [SIDE_BY_SIDE.png]
//   node Tools/web/fifo_compare.mjs --dir FRAMES_DIR OUT_DIR
//
// Frames come from Dolphin's frame dumping (Dolphin.Movie.DumpFrames=True with
// Graphics.Settings.DumpFramesAsImages=True and Dolphin.FifoPlayer.LoopReplay=False); the web
// page's remote "uploadDumps" command copies them to the development server. With --dir, every
// <log>-OGL-framedump_N.png is compared with <log>-SW-framedump_N.png and one line per log is
// printed, largest difference first: the worst frame's share of pixels that differ by more than
// 24 in a channel, and the mean difference. OUT_DIR gets each log's worst frame side by side
// (first | second | difference, red where it is over the threshold).
//
// The software renderer is not always right (it draws some effects differently or not at all),
// so a large difference is a place to look, not a verdict.
import path from 'node:path';
import fs from 'node:fs';
import zlib from 'node:zlib';

function decode(file) {
  const buf = fs.readFileSync(file);
  let pos = 8, width, height, bitDepth, colorType;
  const idat = [];
  while (pos < buf.length) {
    const len = buf.readUInt32BE(pos), type = buf.toString('latin1', pos + 4, pos + 8);
    const data = buf.subarray(pos + 8, pos + 8 + len);
    if (type === 'IHDR') {
      width = data.readUInt32BE(0); height = data.readUInt32BE(4);
      bitDepth = data[8]; colorType = data[9];
    } else if (type === 'IDAT') idat.push(data);
    else if (type === 'IEND') break;
    pos += 12 + len;
  }
  if (bitDepth !== 8 || (colorType !== 2 && colorType !== 6)) throw new Error(`${file}: unsupported PNG`);
  const bpp = colorType === 6 ? 4 : 3, stride = width * bpp;
  const raw = zlib.inflateSync(Buffer.concat(idat));
  const out = Buffer.alloc(width * height * 3);
  let prev = Buffer.alloc(stride), cur = Buffer.alloc(stride);
  for (let y = 0; y < height; y++) {
    const f = raw[y * (stride + 1)], line = raw.subarray(y * (stride + 1) + 1, (y + 1) * (stride + 1));
    for (let x = 0; x < stride; x++) {
      const a = x >= bpp ? cur[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0;
      let v = line[x];
      if (f === 1) v += a;
      else if (f === 2) v += b;
      else if (f === 3) v += (a + b) >> 1;
      else if (f === 4) {
        const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
        v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
      }
      cur[x] = v & 255;
    }
    for (let x = 0; x < width; x++) for (let k = 0; k < 3; k++) out[(y * width + x) * 3 + k] = cur[x * bpp + k];
    [prev, cur] = [cur, prev];
  }
  return { width, height, data: out };
}

function encode(file, width, height, rgb) {
  const raw = Buffer.alloc((width * 3 + 1) * height);
  for (let y = 0; y < height; y++) rgb.copy(raw, y * (width * 3 + 1) + 1, y * width * 3, (y + 1) * width * 3);
  const crcTable = Array.from({ length: 256 }, (_, n) => {
    let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0;
  });
  const crc = (b) => { let c = 0xffffffff; for (const x of b) c = crcTable[(c ^ x) & 255] ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };
  const chunk = (type, data) => {
    const len = Buffer.alloc(4); len.writeUInt32BE(data.length);
    const td = Buffer.concat([Buffer.from(type, 'latin1'), data]);
    const c = Buffer.alloc(4); c.writeUInt32BE(crc(td));
    return Buffer.concat([len, td, c]);
  };
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0); ihdr.writeUInt32BE(height, 4); ihdr[8] = 8; ihdr[9] = 2;
  fs.writeFileSync(file, Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]),
    chunk('IHDR', ihdr), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]));
}

function compare(fa, fb, diffOut) {
  const a = decode(fa), b = decode(fb);
  const w = Math.min(a.width, b.width), h = Math.min(a.height, b.height);
  let sum = 0, bad = 0;
  const diff = Buffer.alloc(w * h * 3);
  for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) {
    let m = 0;
    for (let k = 0; k < 3; k++) {
      const d = Math.abs(a.data[(y * a.width + x) * 3 + k] - b.data[(y * b.width + x) * 3 + k]);
      sum += d; if (d > m) m = d;
    }
    if (m > 24) bad++;
    const v = Math.min(255, m * 4);
    diff[(y * w + x) * 3] = v; diff[(y * w + x) * 3 + 1] = m > 24 ? 0 : v; diff[(y * w + x) * 3 + 2] = m > 24 ? 0 : v;
  }
  if (diffOut) {
    const W = w * 3, side = Buffer.alloc(W * h * 3);
    for (let y = 0; y < h; y++) {
      for (let x = 0; x < w; x++) for (let k = 0; k < 3; k++) {
        side[(y * W + x) * 3 + k] = a.data[(y * a.width + x) * 3 + k];
        side[(y * W + w + x) * 3 + k] = b.data[(y * b.width + x) * 3 + k];
        side[(y * W + 2 * w + x) * 3 + k] = diff[(y * w + x) * 3 + k];
      }
    }
    encode(diffOut, W, h, side);
  }
  return { size: `${a.width}x${a.height} vs ${b.width}x${b.height}`, mean: sum / (w * h * 3), badPct: 100 * bad / (w * h) };
}

function compareDir(dir, out) {
  fs.mkdirSync(out, { recursive: true });
  const files = fs.readdirSync(dir);
  const logs = new Map();
  for (const f of files) {
    const m = /^(.*)-OGL-framedump_(\d+)\.png$/.exec(f);
    if (!m) continue;
    const sw = `${m[1]}-SW-framedump_${m[2]}.png`;
    if (!files.includes(sw)) continue;
    if (!logs.has(m[1])) logs.set(m[1], []);
    logs.get(m[1]).push([path.join(dir, f), path.join(dir, sw), Number(m[2])]);
  }
  const rows = [];
  for (const [name, frames] of logs) {
    let worst = null;
    for (const [a, b, n] of frames) {
      try {
        const r = compare(a, b);
        if (!worst || r.badPct > worst.badPct) worst = { ...r, n, a, b };
      } catch (e) {
        worst = { badPct: 999, mean: 0, size: String(e.message).slice(0, 60), n, a, b };
      }
    }
    if (worst.badPct < 999) compare(worst.a, worst.b, path.join(out, `${name}.png`));
    rows.push({ name, frames: frames.length, ...worst });
  }
  rows.sort((x, y) => y.badPct - x.badPct);
  for (const r of rows) {
    console.log(`${r.badPct.toFixed(2).padStart(7)}%  mean ${r.mean.toFixed(1).padStart(5)}  ` +
                `frame ${r.n}/${r.frames}  ${r.name}  ${r.size}`);
  }
  const names = (kind) => new Set(files.filter((f) => f.includes(`-${kind}-`))
    .map((f) => f.replace(new RegExp(`-${kind}-.*`), '')));
  const missing = [...new Set([...names('OGL'), ...names('SW')])].filter((n) => !logs.has(n));
  if (missing.length) console.log('No pair of frames:', missing.join(' '));
}

if (process.argv[2] === '--dir') {
  compareDir(process.argv[3], process.argv[4]);
} else {
  const r = compare(process.argv[2], process.argv[3], process.argv[4]);
  console.log(`${r.size}  mean ${r.mean.toFixed(2)}  differing ${r.badPct.toFixed(2)}%`);
}
