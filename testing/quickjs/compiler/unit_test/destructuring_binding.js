// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// 'var' and parameter bindings in object patterns are stored directly, except
// inside a 'with' statement. Every case compares against the result required
// by ECMAScript.

function check(name, actual, expected) {
  const a = JSON.stringify(actual);
  const e = JSON.stringify(expected);
  if (a !== e) throw new Error(`${name}: got ${a}, expected ${e}`);
}

function errorName(f) {
  try {
    f();
  } catch (e) {
    return e.name;
  }
  return "none";
}

function syntax(src) {
  return errorName(() => new Function(src));
}

// Parameters.
check("parameter", (({ a, b }) => [a, b])({ a: 1, b: 2 }), [1, 2]);
check("parameter default",
      (({ a, b = a + 1 }) => [a, b])({ a: 1 }), [1, 2]);
check("parameter pattern default",
      (({ a = 3, b } = { b: 4 }) => [a, b])(), [3, 4]);
check("nested parameter",
      (({ a: { b, c: [d] }, ...e }) => [b, d, e])(
          { a: { b: 1, c: [2] }, f: 3 }),
      [1, 2, { f: 3 }]);
check("parameter and body var",
      (function ({ a }, b) { var a; var { b } = { b: a + 1 }; return [a, b]; })(
          { a: 1 }, 5),
      [1, 2]);
check("captured parameter",
      (({ a }) => { const inc = () => ++a; inc(); return [inc(), a]; })(
          { a: 1 }),
      [3, 3]);
check("mapped arguments are not used",
      (function ({ a }) { a = 2; return arguments[0].a; })({ a: 1 }), 1);

// var.
check("var", (() => { var { a, b } = { a: 1, b: 2 }; return [a, b]; })(),
      [1, 2]);
check("duplicate var", (() => { var { a, a } = { a: 1 }; return a; })(), 1);
check("captured var",
      (() => { const get = () => a; var { a } = { a: 1 }; return get(); })(),
      1);
check("var in a loop",
      (() => {
        const seen = [];
        for (var { a, b = a } of [{ a: 1 }, { a: 2, b: 3 }]) seen.push([a, b]);
        for (var { length } in { xy: 0 }) seen.push(length);
        return [seen, a, b, length];
      })(),
      [[[1, 1], [2, 3], 2], 2, 3, 2]);
check("function name of a default",
      (() => { var { f = function () {} } = {}; return f.name; })(), "f");
check("getter order",
      (() => {
        const log = [];
        var { a, b = log.push("default") } = {
          get a() { log.push("a"); return 1; },
          get b() { log.push("b"); },
        };
        return [log, a, b];
      })(),
      [["a", "b", "default"], 1, 3]);
check("yield in a default",
      (() => {
        const g = (function* () { var { a = yield 1, b } = { b: 2 };
                                  return [a, b]; })();
        return [g.next().value, g.next(5).value];
      })(),
      [1, [5, 2]]);
check("var shares the name of the catch parameter",
      new Function(`
        var inner;
        try { throw 1; } catch (e) { var { e } = { e: 2 }; inner = e; }
        return [inner, typeof e];`)(),
      [2, "undefined"]);
check("contextual keywords",
      new Function("var { let, yield } = { let: 1, yield: 2 };" +
                   "return [let, yield];")(),
      [1, 2]);

// Global scope.
(0, eval)("var { destructuredGlobal } = { destructuredGlobal: 1 };");
check("global var", globalThis.destructuredGlobal, 1);
check("strict eval var",
      [(0, eval)("'use strict'; var { evalLocal } = { evalLocal: 2 };" +
                 "evalLocal"),
       typeof evalLocal],
      [2, "undefined"]);

// A 'with' object that has the property receives the value.
const withVar = new Function("o", `
  with (o) { var { x } = { x: 1 }; }
  return [o.x, typeof x];`);
check("with object has the name", withVar({ x: 0 }), [1, "undefined"]);
check("with object lacks the name", withVar({}), [null, "number"]);
check("with object is chosen before the value is read",
      new Function("o", `
        with (o) { var { x } = { get x() { delete o.x; return 2; } }; }
        return [o.x, typeof x];`)({ x: 0 }),
      [2, "undefined"]);
check("function inside with",
      new Function("o", `
        with (o) {
          return (function ({ x }) { var { y } = { y: 2 }; return [x, y, o]; })(
              { x: 1 });
        }`)({ x: 0, y: 0 }),
      [1, 2, { x: 0, y: 0 }]);
check("eval inside with",
      new Function("o", `
        with (o) { eval("var { x } = { x: 1 };"); }
        return [o.x, typeof x];`)({ x: 0 }),
      [1, "undefined"]);

// Assignment patterns still resolve the target before the value.
check("undeclared target in strict mode",
      errorName(() => {
        "use strict";
        ({ undeclaredTarget } = { undeclaredTarget: 1 });
      }),
      "ReferenceError");
check("undeclared target created by the value",
      errorName(() => {
        "use strict";
        ({ lateTarget } = {
          get lateTarget() { globalThis.lateTarget = 1; return 2; },
        });
      }),
      "ReferenceError");

// Early errors.
check("duplicate parameter", syntax("return ({ a, a }) => a;"), "SyntaxError");
check("eval in strict mode",
      syntax("'use strict'; var { eval } = {};"), "SyntaxError");
check("arguments in strict mode",
      syntax("'use strict'; (function ({ arguments }) {});"), "SyntaxError");
check("conflict with let", syntax("let a; var { a } = {};"), "SyntaxError");
