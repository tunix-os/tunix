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

// Only the two named test origins have A records. Record which resolver
// queried each one. A successful screenshot alone cannot prove the path.
function dnsReply(stream, path, query) {
  const labels = [];
  let pos = 12;
  while (pos < query.length && query[pos] && query[pos] <= 63) {
    const length = query[pos++];
    labels.push(query.toString("ascii", pos, pos + length));
    pos += length;
  }
  if (pos + 5 > query.length || query[pos++] !== 0 || query.readUInt16BE(4) !== 1) {
    stream.respond({ ":status": 400 });
    stream.end();
    return;
  }
  const name = labels.join(".").toLowerCase();
  const type = query.readUInt16BE(pos);
  const known = name === path.slice(1) + ".tunix-http.test";
  fs.appendFileSync("lookups", path + " " + name + " " + type + "\n");
  const answer = known && type === 1;
  const head = Buffer.alloc(12);
  head.writeUInt16BE(query.readUInt16BE(0), 0);
  head.writeUInt16BE(known ? 0x8180 : 0x8183, 2);
  head.writeUInt16BE(1, 4);
  head.writeUInt16BE(answer ? 1 : 0, 6);
  stream.respond({ "content-type": "application/dns-message" });
  stream.end(Buffer.concat([head, query.subarray(12, pos + 4),
    Buffer.from(answer ? "c00c000100010000001e00040a000202" : "", "hex")]));
}

server.on("stream", (stream, headers) => {
  const path = headers[":path"];
  if ((path === "/native" || path === "/trr") && headers[":method"] === "POST" &&
      headers["content-type"] === "application/dns-message") {
    const body = [];
    stream.on("data", bytes => body.push(bytes));
    stream.on("end", () => dnsReply(stream, path, Buffer.concat(body)));
    return;
  }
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
