#!/usr/bin/env node
// Crawl autopilot dashboard — zero-dependency static server.
//
// Serves the static page (index.html / dashboard.js / styles.css) from this
// directory and exposes /state.json by reading the live state.json the autopilot
// writes into CRAWL_AP_DEBUG_DIR on each handoff / Ctrl-D. We read the file fresh
// on every request so the polling page always sees the latest dump (no copy step).
//
// State-file path resolution (first hit wins):
//   1. CLI arg            node server.js [port] [stateFile]
//   2. env AP_DASHBOARD_STATE
//   3. default ../.debug/state.json  (relative to this dir)
//
// Usage:  node server.js [port] [stateFile]
//   PORT=8080 node server.js
//   AP_DASHBOARD_STATE=/abs/path/state.json node server.js 9000

const http = require('http');
const fs = require('fs');
const path = require('path');

const HERE = __dirname;
const args = process.argv.slice(2);

// QA-4: validate the port is a finite integer in [1, 65535]. The old parseInt() let a
// non-numeric arg become NaN -> listen(NaN) silently binds a random OS port (the printed
// URL then lies). A CLI arg takes precedence over $PORT over the 8080 default; whichever
// source we use, an out-of-range / non-numeric value is a hard error (don't guess a port).
function parsePort(raw) {
  const n = Number(raw);
  return (Number.isInteger(n) && n >= 1 && n <= 65535) ? n : null;
}
const rawPort = args[0] !== undefined ? args[0]
              : (process.env.PORT !== undefined ? process.env.PORT : '8080');
const PORT = parsePort(rawPort);
if (PORT === null) {
  console.error('dashboard: invalid port "' + rawPort + '" (expected an integer 1-65535)');
  process.exit(1);
}

const STATE_FILE = path.resolve(
  args[1] || process.env.AP_DASHBOARD_STATE || path.join(HERE, '..', '.debug', 'state.json')
);

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.ico': 'image/x-icon',
};

function sendFile(res, file) {
  fs.readFile(file, (err, buf) => {
    if (err) {
      res.writeHead(404, { 'Content-Type': 'text/plain' });
      res.end('Not found: ' + path.basename(file));
      return;
    }
    res.writeHead(200, { 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream' });
    res.end(buf);
  });
}

const server = http.createServer((req, res) => {
  // QA-11: this is a read-only static viewer; gate to GET/HEAD, reject everything else
  // with 405 (the old handler served 200 for POST/PUT/etc.).
  if (req.method !== 'GET' && req.method !== 'HEAD') {
    res.writeHead(405, { 'Content-Type': 'text/plain', 'Allow': 'GET, HEAD' });
    res.end('Method Not Allowed');
    return;
  }

  const url = req.url.split('?')[0];

  if (url === '/favicon.ico') { res.writeHead(204); res.end(); return; }

  // The live state document — read fresh from the debug dir each request.
  if (url === '/state.json') {
    fs.readFile(STATE_FILE, (err, buf) => {
      res.setHeader('Cache-Control', 'no-store');
      if (err) {
        // Not-yet-written / missing is normal before the first handoff. Report it
        // as a structured 200 so the page can show a friendly "waiting" state.
        res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
        res.end(JSON.stringify({ _dashboard_error: 'state.json not found', path: STATE_FILE }));
        return;
      }
      res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
      res.end(buf);
    });
    return;
  }

  // Static assets, restricted to this directory.
  let rel = url === '/' ? 'index.html' : url.replace(/^\/+/, '');
  const file = path.normalize(path.join(HERE, rel));
  if (!file.startsWith(HERE)) {
    res.writeHead(403, { 'Content-Type': 'text/plain' });
    res.end('Forbidden');
    return;
  }
  sendFile(res, file);
});

// QA-3: without an 'error' handler Node throws on a failed bind (EACCES on a privileged
// port, EADDRINUSE on a taken one) and crashes with a raw stack trace. Report it cleanly.
server.on('error', (e) => {
  console.error('dashboard: cannot listen on port ' + PORT + ': ' + (e.code || e.message));
  process.exit(1);
});

server.listen(PORT, () => {
  console.log('Crawl autopilot dashboard');
  console.log('  serving : http://localhost:' + PORT);
  console.log('  state   : ' + STATE_FILE);
  console.log('  (Ctrl-C to stop)');
});
