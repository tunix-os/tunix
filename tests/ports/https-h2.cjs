// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

// Don't send either response until both requests are active on one TLS
// connection. Sequential HTTP/1.1 or two independent sockets cannot pass.
const fs = require('node:fs');
const http2 = require('node:http2');
const peer = http2.createSecureServer({
    key: fs.readFileSync('peer.key'),
    cert: fs.readFileSync('peer.pem'),
    allowHTTP1: false,
});
// The Cargo test uses an offline sparse registry over the same HTTP/2-only
// transport. An accidental switch to HTTP/1.1 must fail before the first GET.
function registry(stream, path) {
    let data;
    if (path === '/index/config.json') {
        data = JSON.stringify({dl: 'https://10.0.2.2:' + peer.address().port + '/crates'});
    } else if (path === '/index/tu/ni/tunix-example') {
        data = fs.readFileSync('index.json');
    } else if (path === '/crates/tunix-example/0.1.0/download') {
        data = fs.readFileSync('example.crate');
    }
    stream.respond({':status': data ? 200 : 404,
                    'content-type': path.startsWith('/index/') ? 'application/json' : 'application/octet-stream',
                    'etag': '"test-1"'});
    stream.end(data);
}

peer.on('session', session => {
    const requests = new Map();
    session.setTimeout(10000, () => session.destroy());
    session.on('stream', (stream, headers) => {
        const path = headers[':path'];
        if (process.argv.includes('--registry') && headers[':method'] === 'GET') {
            registry(stream, path);
            return;
        }
        if (headers[':method'] !== 'GET' || !['/one', '/two'].includes(path) ||
            requests.has(path)) {
            stream.respond({':status': 400});
            stream.end();
            return;
        }
        requests.set(path, stream);
        if (requests.size === 2) {
            for (const [name, response] of requests) {
                response.respond({':status': 200});
                response.end('h2' + name + '\n');
            }
        }
    });
});
peer.listen(0, '127.0.0.1', () => console.log(peer.address().port));
