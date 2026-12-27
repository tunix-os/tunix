// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

assertEq(typeof WebAssembly, "object");
assertEq(wasmCompileMode() !== "none", true);
print("Wasm available with " + wasmCompileMode());
const code = wasmTextToBinary(`(module
  (memory (export "memory") 1)
  (func (export "add") (param i32 i32) (result i32)
    local.get 0 local.get 1 i32.add)
  (func (export "trap") (param i32) (result i32)
    local.get 0 i32.load))`);
const moduleObject = new WebAssembly.Module(code);
const instance = new WebAssembly.Instance(moduleObject);
print("Wasm linked");
for (let i = 0; i < 25000; i++) assertEq(instance.exports.add(i, 12), i + 12);
print("Wasm executed");
let trapped = false;
try { instance.exports.trap(65536); } catch (e) {
  trapped = e instanceof WebAssembly.RuntimeError;
}
assertEq(trapped, true);
assertEq(instance.exports.add(9, 2), 11);
print("Wasm trap recovered");

const nested = new WebAssembly.Module(wasmTextToBinary(`(module
  (import "env" "fail" (func $fail))
  (func $recurse (export "recurse") (param i32)
    local.get 0
    if
      local.get 0 i32.const 1 i32.sub call $recurse
    else
      call $fail
    end)
  (func $trap (export "trap") (param i32)
    local.get 0
    if
      local.get 0 i32.const 1 i32.sub call $trap
    else
      unreachable
    end))`));
const marker = new Error("sentinel");
for (let i = 0; i < 3; ++i) {
  const calls = new WebAssembly.Instance(nested, {env: {fail() { throw marker; }}}).exports;
  for (let depth of [1, 4, 257]) {
    let caught = false;
    try { calls.trap(depth); } catch (e) { caught = e instanceof WebAssembly.RuntimeError; }
    assertEq(caught, true);
    print("Wasm nested trap " + depth);
    caught = false;
    try { calls.recurse(depth); } catch (e) { caught = e === marker; }
    assertEq(caught, true);
    print("Wasm cross-runtime unwind " + depth);
  }
  gc();
}

const trappedInCode = new WebAssembly.Instance(new WebAssembly.Module(
    wasmTextToBinary(`(module
      (tag $tag)
      (func $nested (param i32)
        local.get 0
        if local.get 0 i32.const 1 i32.sub call $nested
        else throw $tag end)
      (func $catch (param i32) (result i32)
        (block $handler
          (try_table (catch $tag $handler)
            local.get 0 call $nested)
          i32.const 0 return)
        i32.const 15)
      (func (export "run") (param i32) (result i32)
        local.get 0 call $catch i32.const 4 i32.add))`)));
assertEq(trappedInCode.exports.run(27), 19);
print("Wasm inner catch passed");

function instantiate(source, imports = {}) {
  return new WebAssembly.Instance(new WebAssembly.Module(wasmTextToBinary(source)), imports).exports;
}
const first = instantiate(`(module (func (export "succ") (param i32) (result i32)
  local.get 0 i32.const 1 i32.add))`);
const second = instantiate(`(module
  (import "env" "succ" (func $succ (param i32) (result i32)))
  (func $invoke (param i32) (result i32) local.get 0 return_call $succ)
  (func (export "run") (param i32) (result i32) local.get 0 call $invoke i32.const 1 i32.add))`,
  {env: first});
for (let i = 0; i < 50; i++) assertEq(second.run(i), i + 2);
print("Wasm tail-call across instances passed");
