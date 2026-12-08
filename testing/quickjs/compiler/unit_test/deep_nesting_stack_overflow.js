// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Deeply nested input must end in a catchable stack overflow, not a fault.

const N = 100000;

function overflowsOrRuns(f, what) {
  try {
    f();
  } catch (e) {
    if (e.message !== "stack overflow") {
      throw new Error(what + ": unexpected " + e);
    }
  }
}

overflowsOrRuns(() => JSON.parse("[".repeat(N) + "]".repeat(N)),
                "JSON.parse arrays");
overflowsOrRuns(() => JSON.parse('{"a":'.repeat(N) + "1" + "}".repeat(N)),
                "JSON.parse objects");

// Unlinks a chain one level at a time: with reference counting, dropping a
// long chain at once frees it recursively.
function release(chain, key) {
  while (chain) {
    const next = chain[key];
    chain[key] = null;
    chain = next;
  }
}

let nested = [1];
for (let i = 0; i < N; i++) nested = [nested];
overflowsOrRuns(() => nested.flat(Infinity), "flat");
overflowsOrRuns(() => nested.flatMap(x => x).flat(Infinity), "flatMap");
overflowsOrRuns(() => JSON.stringify(nested), "JSON.stringify arrays");
release(nested, 0);
nested = null;

let obj = {};
for (let i = 0; i < N; i++) obj = { a: obj };
overflowsOrRuns(() => JSON.stringify(obj), "JSON.stringify objects");
release(obj, "a");
obj = null;

// The engine still works after the overflows.
if (JSON.stringify(JSON.parse('[{"a":[1,{"b":2}]}]')) !== '[{"a":[1,{"b":2}]}]') {
  throw new Error("JSON round trip");
}
if ([[1, [2]], [3]].flat(Infinity).join() !== "1,2,3") {
  throw new Error("flat");
}
