// Development server for the browser build on the test machine (Tools/web/testlib.sh): a Node port
// of Source/Web/serve.py, for machines without Python. It serves ROOT with the cross-origin
// isolation headers the page needs, the game library, captures uploads and the remote-control queue.
// Usage: node serve.mjs ROOT [port] [--library DIR]   (listens on 127.0.0.1 only)
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';

const args = process.argv.slice(2);
let library = null;
const li = args.indexOf('--library');
if (li >= 0) { library = path.resolve(args[li + 1]); args.splice(li, 2); }
const root = path.resolve(args[0]);
const port = Number(args[1] || 8080);

const types = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript', '.wasm': 'application/wasm',
  '.data': 'application/octet-stream', '.json': 'application/json', '.png': 'image/png', '.css': 'text/css' };
const commands = [];
const results = new Map();

function headers(extra) {
  return { 'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp',
    'Cross-Origin-Resource-Policy': 'same-origin', 'Cache-Control': 'no-store', ...extra };
}
function json(res, value, status = 200) {
  const body = Buffer.from(JSON.stringify(value));
  res.writeHead(status, headers({ 'Content-Type': 'application/json', 'Content-Length': body.length }));
  res.end(body);
}
function body(req, limit) {
  return new Promise((resolve) => {
    const chunks = []; let n = 0;
    req.on('data', (c) => { n += c.length; if (n <= limit) chunks.push(c); });
    req.on('end', () => resolve(n > 0 && n <= limit ? Buffer.concat(chunks) : null));
  });
}

http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://localhost');
  const q = url.searchParams;
  try {
    if (req.method === 'GET' && url.pathname === '/control') {
      const after = Number(q.get('after') ?? -1), since = Number(q.get('since') ?? 0), channel = q.get('channel') ?? '';
      return json(res, commands.filter((c) => c.id > after && c.time >= since && c.channel === channel)
        .map(({ id, op, args }) => ({ id, op, args })));
    }
    if (req.method === 'GET' && url.pathname === '/control/result') {
      const id = Number(q.get('id') ?? -1);
      return results.has(id) ? json(res, results.get(id)) : json(res, { pending: true }, 404);
    }
    if (req.method === 'POST' && url.pathname === '/control') {
      if (req.headers['x-dolphin-control'] !== '1') { res.writeHead(403, headers()); return res.end(); }
      const b = await body(req, 1 << 20); if (!b) { res.writeHead(400, headers()); return res.end(); }
      const c = JSON.parse(b);
      const id = commands.length;
      commands.push({ id, op: c.op, args: c.args ?? {}, time: Date.now() / 1000, channel: c.channel ?? '' });
      return json(res, { id });
    }
    if (req.method === 'POST' && url.pathname === '/control/result') {
      const b = await body(req, 1 << 20); if (!b) { res.writeHead(400, headers()); return res.end(); }
      results.set(Number(q.get('id') ?? -1), JSON.parse(b));
      return json(res, {});
    }
    if (req.method === 'POST' && url.pathname === '/capture') {
      let name = (q.get('name') ?? 'screenshot').replace(/[^A-Za-z0-9_.-]/g, '_').slice(0, 80).replace(/^\.+/, '') || 'screenshot';
      if (!name.includes('.')) name += '.png';
      const b = await body(req, 256 << 20); if (!b) { res.writeHead(400, headers()); return res.end(); }
      const dir = path.join(root, 'captures'); fs.mkdirSync(dir, { recursive: true });
      fs.writeFileSync(path.join(dir, name), b);
      return json(res, { path: path.join(dir, name) });
    }
    if (req.method !== 'GET' && req.method !== 'HEAD') { res.writeHead(404, headers()); return res.end(); }
    let file;
    const p = decodeURIComponent(url.pathname);
    if (library && p.startsWith('/library/')) {
      const name = path.basename(p.slice(9));
      file = name && !name.startsWith('.') ? path.join(library, name) : null;
    } else {
      file = path.join(root, path.normalize(p === '/' ? '/index.html' : p));
      if (!file.startsWith(root)) file = null;
    }
    let st = null;
    try { st = file && fs.statSync(file); } catch {}
    if (st && st.isDirectory()) { file = path.join(file, 'index.html'); try { st = fs.statSync(file); } catch { st = null; } }
    if (!st) { res.writeHead(404, headers()); return res.end(); }
    res.writeHead(200, headers({ 'Content-Type': types[path.extname(file)] ?? 'application/octet-stream', 'Content-Length': st.size }));
    if (req.method === 'HEAD') return res.end();
    fs.createReadStream(file).pipe(res);
  } catch (e) {
    if (!res.headersSent) res.writeHead(500, headers());
    res.end();
  }
}).listen(port, '127.0.0.1', () => console.log(`Serving ${root} at http://localhost:${port}/`));
