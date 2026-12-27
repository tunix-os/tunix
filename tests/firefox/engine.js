// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise GC, promise jobs and a helper thread independently of the browser.
const start = performance.now();
const values = new Map();
for (let n = 0; n < 50000; n++) values.set(n, BigInt(n) ** 2n);
gc();
assertEq(values.get(123), 15129n);
assertEq(JSON.parse(JSON.stringify({value: "α🌍"})).value, "α🌍");
const shared = new SharedArrayBuffer(4);
setSharedObject(shared);
evalInWorker('Atomics.store(new Int32Array(getSharedObject()), 0, 1);');
let ready = false;
Promise.resolve(17).then(value => { ready = value === 17; });
drainJobQueue();
assertEq(ready, true);
const view = new Int32Array(shared);
while (!Atomics.load(view, 0) && performance.now() - start < 10000) sleep(0.001);
assertEq(Atomics.load(view, 0), 1);
print("SpiderMonkey GC, BigInt, Unicode, jobs and shared worker passed in " +
      (performance.now() - start).toFixed(2) + " ms");
