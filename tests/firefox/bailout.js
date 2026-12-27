// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A getter inlined into an optimized caller needs additional physical
// returns when a bailout reconstructs the Baseline stack. Qualification
// also requires the engine's inline-bailout event from this invocation.
let value = 0;
const cell = {
  get next() {
    const saved = value + 1;
    bailout();
    return saved;
  }
};
function apply() {
  return cell.next * 2;
}
for (let i = 0; i < 300; ++i) {
  value = i;
  assertEq(apply(), 2 * (i + 1));
}
print("SpiderMonkey inlined returns passed");
