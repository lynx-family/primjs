// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

function check(source, expected) {
  const actual = (0, eval)(source);
  if (actual !== expected) {
    throw new Error(source + ": expected " + expected + ", got " + actual);
  }
}

function valid(source) {
  (0, eval)(source);
}

function syntaxError(source) {
  try {
    (0, eval)(source);
  } catch (error) {
    if (error instanceof SyntaxError) return;
    throw error;
  }
  throw new Error("Expected SyntaxError for " + source);
}

// An ArrowFunction is an AssignmentExpression: a block body ends it, so a
// semicolon is inserted before a token on the next line that can't follow it.
for (const arrow of ["() => {}", "(x) => {}", "x => {}", "async () => {}",
                     "async x => {}", "var f = () => {}"]) {
  check(arrow + "\n[1, 2].length", 2);
  check(arrow + "\n(function () { return 'called'; })()", "called");
  check(arrow + "\n`text`", "text");
  check(arrow + "\n+1", 1);
  check(arrow + "\n/a/.source", "a");
  check("var q = 1; " + arrow + "\n++q", 2);
  for (const next of ["()", "[0]", ".x", "`text`", " + 1", " || 1", " ? 1 : 2",
                      " in {}", " = 1"]) {
    syntaxError(arrow + next);
  }
}
syntaxError("typeof () => {}");
syntaxError("1 || () => {}");

// Arrow functions are still parsed in every AssignmentExpression.
check("(() => 3)()", 3);
check("((x, y = 2) => x + y)(1)", 3);
check("(x => y => x + y)(1)(2)", 3);
check("(true ? x => x : 0)(4)", 4);
check("[x => x][0](5)", 5);
check("({ f: ({ a }) => a }).f({ a: 6 })", 6);
check("var g = x => x; g.name", "g");
check("typeof (async x => x)", "function");
check("typeof (async (x) => x)", "function");
check("(x => x\n(7))(x => x)", 7);
// "async" is still an identifier.
check("var async = (x) => x; async(8)", 8);
check("async\n(9)", 9);
check("async = 10; async", 10);

// The left side of for-of can't start with "async of".
syntaxError("for (async of []);");
valid("for (\\u0061sync of []);");
valid("for ((async) of []);");
valid("for (async in {});");
valid("for (async of => {}; false;);");
valid("for (let async of []);");
valid("var async = {}; for (async.x of []);");
valid("(async function () { for await (async of []); })");

// A private getter and setter are a pair only if both are static or neither is.
for (const [a, b] of [["get #a() {}", "set #a(v) {}"],
                      ["set #a(v) {}", "get #a() {}"]]) {
  syntaxError(`(class { static ${a} ${b} })`);
  syntaxError(`(class { ${a} static ${b} })`);
  valid(`(class { ${a} ${b} })`);
  valid(`(class { static ${a} static ${b} })`);
}

// A SuperCall can't be the operand of "new".
function inConstructor(statement) {
  return `(class extends Object { constructor() { super(); ${statement} } })`;
}
for (const operand of ["super()", "super()()", "new super()", "super().x"]) {
  syntaxError(inConstructor(`new ${operand};`));
}
valid(inConstructor("new super.x();"));
valid(inConstructor("new super['x'];"));
