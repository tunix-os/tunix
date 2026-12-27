// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Each worker has a separate runtime but shares the process's executable
// memory allocator. Keep one batch of code live over compaction, invalidate
// shape assumptions, then drop the batch while other runtimes are publishing.
function churn(id) {
  for (let epoch = 0; epoch < 5; ++epoch) {
    const batch = [];
    for (let n = 0; n < 500; ++n) {
      const f = new Function("obj", "x", `return (obj.a.x + obj.b + ${n} + x) | 0;`);
      const obj = {a: {x: id}, b: epoch};
      for (let i = 0; i < 250; ++i) {
        assertEq(f(obj, i), id + epoch + n + i);
      }
      batch.push([f, obj]);
    }
    gc(undefined, "shrinking");
    batch.forEach(([f, obj], n) => {
      obj.a = {y: 3, x: id + 2};
      assertEq(f(obj, 3), id + epoch + n + 5);
    });
    batch.length = 0;
    gc();
  }
}

const workers = 3;
const status = new Int32Array(new SharedArrayBuffer(Int32Array.BYTES_PER_ELEMENT * workers));
setSharedObject(status.buffer);
for (let id = 0; id < workers; ++id) {
  evalInWorker(`
    const view = new Int32Array(getSharedObject());
    try {
      (${churn})(${id});
      Atomics.store(view, ${id}, 1);
    } catch (error) {
      print(error + "\\n" + error.stack);
      Atomics.store(view, ${id}, -1);
    } finally {
      Atomics.notify(view, ${id});
    }
  `);
}
churn(workers);
for (let id = 0; id < workers; ++id) {
  Atomics.wait(status, id, 0, 120000);
  assertEq(Atomics.load(status, id), 1);
}
print("SpiderMonkey concurrent JIT pressure passed");
