// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Timings are milliseconds per complete workload. Retain first-call
// latency separately. Batch fast iterations so a timer tick is a small
// fraction of a sample, without changing the amount of work per iteration.
function measure(name, expected, run) {
  const times = [];
  const start = performance.now();
  assertEq(run(), expected);
  const first = performance.now() - start;
  // Portable Baseline counts invocations, not loop backedges. Even a
  // single slow invocation may exceed the length of a timing sample.
  // Cross the same warmup boundary in every configuration before timing.
  const threshold = getJitCompilerOptions()["pbl.warmup.threshold"];
  assertEq(Number.isInteger(threshold), true);
  for (let i = 0; i <= threshold; ++i) assertEq(run(), expected);
  let iterations = 1;
  for (let round = 0; round < 5; round++) {
    for (;;) {
      const before = performance.now();
      for (let i = 0; i < iterations; ++i) assertEq(run(), expected);
      const elapsed = performance.now() - before;
      if (elapsed >= 4) {
        times.push((elapsed / iterations).toFixed(5));
        break;
      }
      iterations *= 2;
    }
  }
  print("JS: " + name + " check=" + expected +
        " first=" + first.toFixed(5) + " ms=" + times.join(","));
}
const index = Array.from({length: 256}, (_, i) => ({key: i, value: i * i}));
measure("properties", 1431633920, () => {
  let total = 0;
  for (let j = 0; j < 256; j++) {
    for (let i = 0; i < index.length; i++) {
      const v = index[i];
      total += v.key + v.value;
    }
  }
  return total;
});
const urls = index.map(({key}) => "https://fixture.test:443/resource/" + key);
measure("regexp", 12288, () => {
  let count = 0;
  for (let n = 0; n < 48; n++) {
    for (const u of urls) {
      if (/^https:\/\/[a-z]+\.[a-z]+:\d+\/resource\/\d+$/.test(u)) count++;
    }
  }
  return count;
});
const square = new WebAssembly.Instance(new WebAssembly.Module(wasmTextToBinary(
  '(module (func (export "square") (param i32) (result i32) local.get 0 local.get 0 i32.mul))'
))).exports.square;
measure("wasm-calls", 183218384896, () => {
  let total = 0;
  for (let n = 0; n < 8192; n++) total += square(n);
  return total;
});
