// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Host-only HTTPS peer. Require real HTTP/2, TLS 1.3 and per-request GPC.
// A successful screenshot needs both compressed subresources to arrive.
const fs = require("node:fs");
const http2 = require("node:http2");
const { gzipSync } = require("node:zlib");

const resources = new Map([
  ["/", ["text/html",
    '<!doctype html><link rel="stylesheet" href="/style.css">' +
    '<body><canvas></canvas><script src="/paint.js"></script>']],
  ["/style.css", ["text/css", "body { margin: 0; background: #254277; }"]],
  ["/paint.js", ["text/javascript",
    'if (isSecureContext && navigator.globalPrivacyControl) {' +
    'const ctx = document.querySelector("canvas").getContext("2d");' +
    'ctx.fillStyle = "#60c280"; ctx.fillRect(0, 0, 100, 100); }']],
]);

const server = http2.createSecureServer({
  key: fs.readFileSync("site.key"),
  cert: fs.readFileSync("site.crt"),
  minVersion: "TLSv1.3",
  allowHTTP1: false,
});
server.on("stream", (stream, headers) => {
  const path = headers[":path"];
  if (!resources.has(path) || headers[":method"] !== "GET" || headers["sec-gpc"] !== "1") {
    stream.respond({ ":status": 404 });
    stream.end();
    return;
  }
  const [mime, body] = resources.get(path);
  fs.appendFileSync("streams", path + "\n");
  stream.respond({ "content-type": mime, "content-encoding": "gzip" });
  stream.end(gzipSync(body));
});
server.listen(0, "127.0.0.1", () => console.log(server.address().port));
