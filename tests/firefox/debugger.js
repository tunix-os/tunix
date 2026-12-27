// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Replace a live caller twice, collecting before either return. The
// debugger needs the new logical PC while CET checks the original one.
const target = newGlobal({newCompartment: true});
const debuggerObject = new Debugger();
let stops = 0;
target.hook = function() {};
target.eval(`
  function spin(depth) {
    if (depth > 0) return 1 + spin(depth - 1);
    hook();
    debugger;
    return 1;
  }
  for (let i = 0; i < 300; ++i) assertEq(spin(3), 4);
`);
target.hook = function() {
  debuggerObject.addDebuggee(target);
  gc();
};
debuggerObject.onDebuggerStatement = function(frame) {
  ++stops;
  assertEq(frame.callee.name, "spin");
  debuggerObject.removeDebuggee(target);
  gc();
};
for (let i = 0; i < 10; ++i) {
  target.eval("assertEq(spin(8), 9)");
  assertEq(stops, i + 1);
}
print("SpiderMonkey live debugger transitions passed");
