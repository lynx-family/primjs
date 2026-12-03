// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// '#name in obj' (ergonomic brand checks)

function assertEq(actual, expected, what) {
  if (actual !== expected) {
    throw new Error(what + ": expected " + expected + ", got " + actual);
  }
}

function assertThrows(ErrorType, f, what) {
  try {
    f();
  } catch (e) {
    if (!(e instanceof ErrorType)) {
      throw new Error(what + ": unexpected " + e);
    }
    return;
  }
  throw new Error(what + ": no exception");
}

// a private method is checked before any instance has its brand
class Lazy {
  #m() {}
  static has(o) { return #m in o; }
}
assertEq(Lazy.has({}), false, "method before any instance");
assertThrows(TypeError, () => Lazy.has(1), "primitive before any instance");

class A {
  #f = 1;
  #m() {}
  get #g() { return 1; }
  set #s(v) {}
  get #gs() { return 1; }
  set #gs(v) {}
  static #sf = 1;
  static #sm() {}
  static set #ss(v) {}
  static all(o) {
    return [#f in o, #m in o, #g in o, #s in o, #gs in o].join();
  }
  static statics(o) { return [#sf in o, #sm in o, #ss in o].join(); }
  static f(o) { return #f in o; }
  static chain(o, p) { return #f in o in p; }
  static nested(o) { return #f in (#m in o ? o : {}); }
  static count(list) {
    let n = 0;
    for (const o of list) if (#f in o) n++;
    return n;
  }
  static rhsThrows() {
    return #f in (() => { throw new RangeError("rhs"); })();
  }
  static *gen() {
    try {
      return 10 + (#f in (yield 1));
    } finally {
      A.finallyRan = true;
    }
  }
}

const a = new A();
assertEq(A.all(a), "true,true,true,true,true", "instance");
assertEq(A.all({}), "false,false,false,false,false", "plain object");
assertEq(A.all(new (class extends A {})()), "true,true,true,true,true",
         "subclass instance");
assertEq(A.statics(A), "true,true,true", "static on the class");
assertEq(A.statics(a), "false,false,false", "static on an instance");
assertEq(A.statics(class extends A {}), "false,false,false",
         "static on a subclass");

for (const v of [undefined, null, 1, "s", true, Symbol(), 1n]) {
  assertThrows(TypeError, () => A.f(v), "field on " + typeof v);
  assertThrows(TypeError, () => A.all(v), "elements on " + typeof v);
}
assertEq(A.f(function () {}), false, "function");
assertEq(A.f(Object.create(a)), false, "prototype chain");
const proxy = new Proxy(a, {
  has() { throw new Error("has trap called"); },
  getOwnPropertyDescriptor() { throw new Error("trap called"); },
});
assertEq(A.f(proxy), false, "proxy");

assertEq(A.chain(a, { true: 1 }), true, "#f in o in p");
assertEq(A.chain({}, { true: 1 }), false, "#f in o in p, false");
assertEq(A.nested(a), true, "nested");
assertEq(A.nested({}), false, "nested, false");
assertEq(A.count([a, {}, a, Object.create(a), new A()]), 3, "loop");
assertThrows(RangeError, () => A.rhsThrows(), "exception in the operand");

let g = A.gen();
g.next();
assertEq(g.next(a).value, 11, "generator");
g = A.gen();
g.next();
A.finallyRan = false;
assertEq(g.return(5).value, 5, "generator return");
assertEq(A.finallyRan, true, "generator finally");

// the brand of an object returned from a base constructor
class Base { constructor(o) { return o; } }
class Stamp extends Base {
  #p = 1;
  static has(o) { return #p in o; }
}
const frozen = Object.freeze({});
new Stamp(frozen);
assertEq(Stamp.has(frozen), true, "returned frozen object");

class Outer {
  #x = 1;
  static inner() {
    class Inner {
      #x = 2;
      static has(o) { return #x in o; }
    }
    return [Inner.has(new Outer()), Inner.has(new Inner())].join();
  }
}
assertEq(Outer.inner(), "false,true", "shadowed name");

function syntaxError(src) {
  try {
    (0, eval)(src);
  } catch (e) {
    return e instanceof SyntaxError;
  }
  return false;
}
assertEq(syntaxError("class C { static t(o) { return #y in o; } }"), true,
         "undeclared name");
assertEq(syntaxError("class C { #x; static t(o) { return 1 + #x in o; } }"),
         true, "additive operand");
assertEq(syntaxError("class C { #x; static t(o) { return #x in #x in o; } }"),
         true, "private name in the operand");
assertEq(syntaxError("class C { #x; static t(o) { for (#x in o;;) break; } }"),
         true, "for initializer");
assertEq(syntaxError("class C { #x; static t(o) { return (#x) in o; } }"),
         true, "parenthesized name");
assertEq(syntaxError("class C { #x; static t(o) { for (#x in o) break; } }"),
         true, "for-in head");
// the lexer reads 'in', so an escape or a longer name is not 'in'
assertEq(syntaxError("class C { #x; static t(o) { return #x in\\u0061 (o); } }"),
         true, "escaped name after the private name");
assertEq(syntaxError("class C { #x; static t(o) { return #x inא (o); } }"),
         true, "non-ASCII name after the private name");

// Unicode spaces around 'in'
for (const space of [" ", " ", " ", "　", "﻿"]) {
  const C = (0, eval)("(class { #x; static t(o) { return #x" + space + "in" +
                      space + "o; } })");
  assertEq(C.t(new C()) + "," + C.t({}), "true,false",
           "space U+" + space.charCodeAt(0).toString(16));
}

// the check reads neither the value nor the accessor
class Values {
  #u;
  get #g() { throw new Error("getter called"); }
  static has(o) { return [#u in o, #g in o].join(); }
}
assertEq(Values.has(new Values()), "true,true", "undefined field, getter");

// direct eval in a class body
class Evaluated {
  #f = 1;
  set #s(v) {}
  static has(o) { return [eval("#f in o"), eval("#s in o")].join(); }
}
assertEq(Evaluated.has(new Evaluated()), "true,true", "direct eval");
assertEq(Evaluated.has({}), "false,false", "direct eval, false");

// a TypeError caught in the same function does not change later checks
class Caught {
  #f = 1;
  static t(list) {
    const out = [];
    for (const o of list) {
      try {
        out.push(#f in o);
      } catch (e) {
        out.push(e instanceof TypeError ? "TypeError" : "other");
      }
    }
    return out.join();
  }
}
assertEq(Caught.t([1, new Caught(), "s", {}, null, new Caught()]),
         "TypeError,true,TypeError,false,TypeError,true", "caught TypeError");
