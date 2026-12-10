// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Regression cases for break inside labelled statements, cyclic jumps, and the
// evaluation order of super(), null[key] and delete super[key].

function check(name, actual, expected) {
  if (!Object.is(actual, expected))
    throw new Error(`${name}: got ${actual}, expected ${expected}`);
}

function errorName(f) {
  try {
    f();
  } catch (e) {
    return e.name;
  }
  return "none";
}

// An unlabelled break leaves the enclosing loop or switch, not a labelled
// statement.
(function () {
  let n = 0;
  while (n < 5) {
    n++;
    label: break;
  }
  check("labelled break", n, 1);

  let i = 0, rounds = 0;
  while (i < 3 && rounds < 100) {
    rounds++;
    label: {
      if (i > 0) break;
      i++;
    }
  }
  check("break in labelled block", rounds, 2);

  const log = [];
  outer: for (let j = 0; j < 3; j++) {
    block: {
      for (let k = 0; k < 5; k++) {
        inner: { break; }
        log.push("not reached");
      }
      if (j === 1) break;
      if (j === 0) break block;
      log.push("not reached");
    }
    log.push(j);
  }
  check("nested labels", log.join(), "0");

  let count = 0;
  for (const x of [1, 2, 3]) {
    label: try {
      count++;
      break;
    } finally {
      count += 10;
    }
  }
  check("break with finally", count, 11);

  let after = false;
  switch (1) {
    case 1:
      label: { if (count) break; }
      after = true;
  }
  check("break in switch", after, false);

  count = 0;
  while (count < 5) {
    count++;
    label: { continue; }
    count += 100;
  }
  check("continue in labelled block", count, 5);

  check("break outside a loop",
        errorName(() => new Function("label: { break; }")), "SyntaxError");
})();

// Jumps that form a cycle.
for (let k = 1; k <= 12; k++) {
  const b = "l: break l;".repeat(k);
  const infinite = ["for (;;) {B}", "for (;;) {B} return 1;",
                    "while (1) {B if (x) {B continue;} else {B}}"];
  for (const src of infinite) {
    check(src + k, errorName(() => new Function("x", src.replace(/B/g, b))),
          "none");
  }
  const finite = ["for (;;) {if (n++ > 3) return 7; B}",
                  "for (;;) {B if (n++ > 3) return 7;}",
                  "while (n < 5) {n++; B} return 7;",
                  "do {B n++;} while (n < 5); return 7;"];
  for (const src of finite)
    check(src + k, new Function("let n = 0;" + src.replace("B", b))(), 7);
}

// super() evaluates its arguments before it checks the parent constructor.
for (const parent of [parseInt, null, {}, () => 1]) {
  for (const spread of [false, true]) {
    let evaluated = false;
    class C extends Object {
      constructor() {
        if (spread) super(...[evaluated = true]);
        else super(evaluated = true);
      }
    }
    Object.setPrototypeOf(C, parent);
    check("super() error", errorName(() => new C()), "TypeError");
    check("super() arguments", evaluated, true);
  }
}
(function () {
  // The parent constructor is read before the arguments are evaluated.
  class C extends Object {
    constructor() {
      super(Object.setPrototypeOf(C, parseInt));
    }
  }
  check("super() reads the parent first", errorName(() => new C()), "none");
  class N extends null {
    constructor() {
      super();
    }
  }
  check("extends null", errorName(() => new N()), "TypeError");
})();

// A null or undefined base throws before the key is converted.
(function () {
  const key = { toString() { throw new EvalError("key converted"); } };
  for (const base of [null, undefined]) {
    check("get", errorName(() => base[key]), "TypeError");
    check("call", errorName(() => base[key]()), "TypeError");
    check("set", errorName(() => { base[key] = 1; }), "TypeError");
    check("compound", errorName(() => { base[key] += 1; }), "TypeError");
    check("delete", errorName(() => delete base[key]), "TypeError");
    check("optional", base?.[key], undefined);
  }
  check("object base", errorName(() => ({})[key]), "EvalError");
  check("delete object base", errorName(() => delete ({})[key]), "EvalError");
  let message;
  try {
    null["a"];
  } catch (e) {
    message = e.message;
  }
  check("message", message, "cannot read property 'a' of null");
})();

// delete super[key] evaluates the key but does not convert it.
(function () {
  let converted = false, evaluated = 0;
  const key = { toString() { converted = true; return "x"; } };
  const obj = {
    a() { delete super[(evaluated++, key)]; },
    b() { delete super.x; },
    c() { return 1 ? delete super[key] : 2; },
  };
  for (const name of ["a", "b", "c"])
    check("delete super", errorName(() => obj[name]()), "ReferenceError");
  check("key evaluated", evaluated, 1);
  check("key converted", converted, false);
  Object.setPrototypeOf(obj, null);
  check("delete super, null base", errorName(() => obj.a()), "ReferenceError");
})();
