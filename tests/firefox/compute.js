// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Keep computation, regexp, and JS -> wasm dispatch measurable separately.
// Verify actual data from every pass. Time includes tier selection, never boot.
function measure(name, run) {
  const times = [];
  const expected = run();
  assertEq(Number.isFinite(expected), true);
  for (let round = 0; round < 5; round++) {
    const start = performance.now();
    assertEq(run(), expected);
    times.push((performance.now() - start).toFixed(2));
  }
  print("JS: " + name + " check=" + expected + " ms=" + times.join(","));
}
const index = Array.from({length: 256}, (_, i) => ({key: i, value: i * i}));
measure("properties", () => {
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
measure("regexp", () => {
  let count = 0;
  for (let n = 0; n < 48; n++) {
    for (const u of urls) {
      if (/^https:\/\/[a-z]+\.[a-z]+:\d+\/resource\/\d+$/.test(u)) count++;
    }
  }
  assertEq(count, urls.length * 48);
  return count;
});
const square = new WebAssembly.Instance(new WebAssembly.Module(wasmTextToBinary(
  '(module (func (export "square") (param i32) (result i32) local.get 0 local.get 0 i32.mul))'
))).exports.square;
measure("wasm-calls", () => {
  let total = 0;
  for (let n = 0; n < 8192; n++) total += square(n);
  return total;
});
