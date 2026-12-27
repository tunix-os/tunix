// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A successful script is insufficient. Distinguish code actually executing
// in Ion/Baseline from the shell's diagnostic strings for a disabled tier.
const mode = scriptArgs[0];
assertEq(["portable", "denied", "baseline", "ion"].includes(mode), true);
assertEq(getJitCompilerOptions()["write-protect-code"], 1);
const portable = mode === "denied" || mode === "portable";
assertEq(getJitCompilerOptions()["pbl.enable"], Number(portable));
// Switching a live process's IC calling convention is unsupported.
setJitCompilerOption("pbl.enable", Number(!portable));
assertEq(getJitCompilerOptions()["pbl.enable"], Number(portable));
assertEq(typeof WebAssembly, mode === "denied" ? "undefined" : "object");
if (mode === "ion") setJitCompilerOption("ion.forceinlineCaches", 1);

function tier(x) {
  return x + (inIon() === true ? 2 : inJit() === true ? 1 : 0);
}
const expected = mode === "ion" ? 2 : mode === "baseline" ? 1 : 0;
for (let i = 0; i < 4000; ++i) tier(i);
assertEq(tier(100), 100 + expected);

// Repeated return PCs cannot identify a stack depth. Cross the 255-entry
// hardware increment boundary and resume both a catch and a finally.
const marker = {};
let cleanup = 0;
function descend(n) {
  if (n === 0) throw marker;
  return 1 + descend(n - 1);
}
function catchAt(depth) {
  try {
    return descend(depth);
  } catch (ex) {
    assertEq(ex, marker);
    return depth;
  } finally {
    ++cleanup;
  }
}
for (let i = 0; i < 160; i++) assertEq(catchAt(4), 4);
assertEq(catchAt(520), 520);
assertEq(cleanup, 161);

// Keep references in optimized code and in IC stubs over a moving GC.
// Alternate the shape and generation while retaining the original object.
function reader(object) {
  return () => object.box.value;
}
const box = {value: 0};
const owner = {box};
const read = reader(owner);
for (let i = 0; i < 12; ++i) {
  owner.box = i % 2 ? {other: i, value: -i} : box;
  box.value = i;
  for (let n = 0; n < 400; ++n) assertEq(read(), i % 2 ? -i : i);
  gc(undefined, "shrinking");
  assertEq(read(), i % 2 ? -i : i);
}

// An active caller can lose its compiled code before the call returns.
function leaf(arg) {
  if (arg === 400) invalidate();
  return arg * 3;
}
function caller(arg) {
  return leaf(arg) + 1;
}
for (let i = 0; i < 800; ++i) assertEq(caller(i), 3 * i + 1);
if (mode === "ion") {
  // Exercise a native accessor through an Ion IC. The synthetic stub
  // link in its stack walk does not correspond to a hardware CALL.
  const object = Object.defineProperty({}, "item", {get: Map.prototype.get});
  function getItem(o) {
    try {
      return o.item;
    } catch (error) {
      return error instanceof TypeError;
    }
  }
  for (let i = 0; i < 300; ++i) assertEq(getItem(object), true);
}

print("SpiderMonkey checked tier " + mode);
