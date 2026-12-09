// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

function assertSame(actual, expected, message) {
  if (!Object.is(actual, expected)) {
    throw new Error(message + ": expected " + String(expected) + ", got " +
                    String(actual));
  }
}

function parses(source) {
  try {
    (0, eval)(source);
    return true;
  } catch (e) {
    if (e instanceof SyntaxError) return false;
    throw new Error(source + ": unexpected " + e);
  }
}

function assertSyntaxError(source) {
  assertSame(parses(source), false, source);
}

function assertParses(source) {
  assertSame(parses(source), true, source);
}

// An ArrowFunction is a whole AssignmentExpression, so a block body is not
// followed by a call, a member access, a template or a binary operator: the
// token on the next line gets an automatic semicolon.
{
  const out = [];
  const f = () => {}
  [1, 2].forEach((x) => out.push(x));
  assertSame(out.join(","), "1,2", "array literal after an arrow function");
  assertSame(typeof f, "function", "arrow function before an array literal");

  assertSame(eval("() => {}\n(function () { return 'called'; })()"), "called",
             "call after an arrow function");
  assertSame(eval("() => {}\n`text`"), "text",
             "template after an arrow function");
  assertSame(eval("() => {}\n+1"), 1, "'+' after an arrow function");
  assertSame(typeof eval("() => {}\n() => {}"), "function", "two arrows");
  assertSame(typeof eval("x => {}\n() => {}"), "function", "x => {}");
  assertSame(typeof eval("async () => {}\n() => {}"), "function",
             "async () => {}");
  assertSame(typeof eval("async x => {}\n() => {}"), "function",
             "async x => {}");

  // A concise body is an AssignmentExpression that continues on the next
  // line.
  assertSame(eval("var h = () => ({a: 1})\n['a']; h()"), 1, "concise body");

  for (const source of ["a || () => 1", "!() => 1", "() => {}.x",
                        "() => 1 = 2", "x => {} ? 1 : 2", "typeof () => 1"]) {
    assertSyntaxError(source);
  }

  // Function names, and 'async' as an identifier.
  const f1 = () => 1, f2 = async () => 1, f3 = x => x, f4 = async x => x;
  assertSame(f1.name + f2.name + f3.name + f4.name, "f1f2f3f4", "names");
  assertSame(eval("async => async")(1), 1, "'async' as a parameter");
  assertSame(eval("(async) => async")(2), 2, "'(async)' as a parameter");
  assertSame(eval("var async = (x) => x + 1; async(3)"), 4, "async(3)");
  assertSame(eval("async\n(4)"), 5, "'async' and a call on the next line");
  assertSame(typeof eval("async\nx => x"), "function",
             "'async' and an arrow function on the next line");
  assertSyntaxError("async\n() => 1");
  assertSame(true ? (() => 5)() : 0, 5, "arrow in a conditional");
  assertSame(((a = () => 6) => a())(), 6, "arrow as a default value");
}

// In a template, \8 and \9 are NotEscapeSequences: a tagged template's cooked
// string is undefined, an untagged template is a SyntaxError. In strict mode
// they are a SyntaxError in a string literal.
{
  const cooked = (strings) => strings[0];
  const raw = (strings) => strings.raw[0];
  assertSame(cooked`\8`, undefined, "cooked \\8");
  assertSame(cooked`\9`, undefined, "cooked \\9");
  assertSame(raw`\8`, "\\8", "raw \\8");
  assertSame(cooked`\1`, undefined, "cooked \\1");
  assertSame(cooked`\0`, "\0", "cooked \\0");
  assertSame(((strings) => strings[1])`a${1}\9`, undefined, "second part");
  assertSame(eval("'\\8\\9'"), "89", "sloppy mode string");

  for (const source of ['"use strict"; "\\8";', '"use strict"; "\\9";',
                        '"use strict"; "\\08";', "`\\8`;", "`\\9`;",
                        "`\\1`;", "function f() { '\\8'; 'use strict'; }"]) {
    assertSyntaxError(source);
  }
  assertParses('"use strict"; "\\0";');
  assertParses("`\\0`;");
}

// 'for (async of' could start an async arrow function.
{
  assertSyntaxError("for (async of []);");
  assertParses("var async; for ((async) of []);");
  assertParses("var async = {}; for (async.x of []);");
  assertParses("var async; for (async in {});");
  assertParses("var async; for (async; false;);");
  assertParses("async function f() { for await (async of []); }");
}

// A private getter and setter may share a name only if both are static or
// both are not.
{
  assertSyntaxError("(class { static get #a() {} set #a(v) {} });");
  assertSyntaxError("(class { get #a() {} static set #a(v) {} });");
  assertSyntaxError("(class { static set #a(v) {} get #a() {} });");
  assertSyntaxError("(class { set #a(v) {} static get #a() {} });");
  assertParses("(class { get #a() {} set #a(v) {} });");
  assertParses("(class { static get #a() {} static set #a(v) {} });");

  class A {
    static #v = 1;
    static get #a() { return A.#v; }
    static set #a(x) { A.#v = x; }
    static test() { A.#a = 2; return A.#a; }
  }
  assertSame(A.test(), 2, "static accessor pair");
}

// 'new super()' does not parse: SuperCall is not a MemberExpression.
{
  for (const body of ["new super();", "super(); new super(1, 2);",
                      "super(); new super;", "(() => new super())();"]) {
    assertSyntaxError(`(class extends Object { constructor() { ${body} } });`);
  }
  assertSyntaxError(
      "(class extends Object { constructor(a = new super()) {} });");

  class K {
    constructor(v) { this.v = v; }
  }
  class B {}
  B.prototype.K = K;
  class C extends B {
    constructor() {
      super();
      this.a = new super.K(1);
      this.b = new super["K"](2);
      this.c = new super.K;
    }
  }
  const c = new C();
  assertSame(c.a.v + c.b.v, 3, "new super.K()");
  assertSame(c.c instanceof K, true, "new super.K");
}

console.log("parser_arrow_asi_conformance passed");
