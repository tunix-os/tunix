// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Launch each workload in a fresh shell. Retain the suite's own warmup,
// deterministic inputs and scoring, including Splay's latency component.
const [workload, mode] = scriptArgs;
assertEq(getJitCompilerOptions()["pbl.enable"], Number(mode === "portable"));
load("base.js", workload + ".js");
if (workload === "typescript") {
  load("typescript-input.js", "typescript-compiler.js");
}
assertEq(BenchmarkSuite.suites.length, 1);
let points;
BenchmarkSuite.RunSuites({
  NotifyError(name, error) {
    throw new Error(name + ": " + error);
  },
  NotifyScore(score) {
    points = Number(score);
  }
});
assertEq(Number.isFinite(points) && points > 0, true);
print(`SpiderMonkey Octane v${BenchmarkSuite.version} ${mode} ${workload} ${points}`);
