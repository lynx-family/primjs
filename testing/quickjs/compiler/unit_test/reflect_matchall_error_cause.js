// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

function assert(cond, message) {
  if (!cond) throw new Error(message);
}

function assertThrows(ErrorType, fn, message) {
  try {
    fn();
  } catch (e) {
    if (e instanceof ErrorType) return;
    throw new Error(message + ": unexpected " + e);
  }
  throw new Error(message + ": no exception");
}

// Reflect.apply requires an array-like arguments list.
let calls = 0;
const fn = () => ++calls;
assertThrows(TypeError, () => Reflect.apply(fn), "Reflect.apply(fn)");
assertThrows(TypeError, () => Reflect.apply(fn, null, null),
             "Reflect.apply(fn, null, null)");
assertThrows(TypeError, () => Reflect.apply(fn, null, undefined),
             "Reflect.apply(fn, null, undefined)");
assertThrows(TypeError, () => Reflect.apply(fn, null, 1),
             "Reflect.apply(fn, null, 1)");
assert(calls === 0, "Reflect.apply called the function");
assertThrows(TypeError, () => Reflect.apply(1, null, []),
             "Reflect.apply on a non-function");
assert(Reflect.apply(Math.max, null, [1, 3, 2]) === 3, "Reflect.apply result");
assert(Reflect.apply(function () { return this.x; }, { x: 5 }, []) === 5,
       "Reflect.apply this");
// Function.prototype.apply still accepts a missing arguments list.
assert(fn.apply(null) === 1 && fn.apply(null, null) === 2 &&
       fn.apply(null, undefined) === 3, "Function.prototype.apply");
class Base { constructor(...a) { this.n = a.length; } }
class Derived extends Base { constructor(...a) { super(...a); } }
assert(new Derived(1, 2).n === 2, "spread super call");
assert(Reflect.construct(Base, [1, 2, 3]).n === 3, "Reflect.construct");

// Reflect[Symbol.toStringTag]
assert(String(Reflect) === "[object Reflect]", "String(Reflect)");
const tag = Object.getOwnPropertyDescriptor(Reflect, Symbol.toStringTag);
assert(tag.value === "Reflect" && !tag.writable && !tag.enumerable &&
       tag.configurable, "Reflect[Symbol.toStringTag] attributes");

// String.prototype.matchAll requires the 'g' flag on a regular expression.
assertThrows(TypeError, () => "a".matchAll(/./), "matchAll(/./)");
assertThrows(TypeError, () => "a".matchAll(/./y), "matchAll(/./y)");
assert([..."aba".matchAll(/a/g)].length === 2, "matchAll(/a/g)");
assert([..."aba".matchAll("a")].length === 2, "matchAll(string)");
const noFlags = /./g;
Object.defineProperty(noFlags, "flags", { value: undefined });
assertThrows(TypeError, () => "a".matchAll(noFlags), "matchAll undefined flags");
const fakeGlobal = /./;
Object.defineProperty(fakeGlobal, "flags", { value: "g" });
assert([..."ab".matchAll(fakeGlobal)].length === 2, "matchAll reads flags");
// With Symbol.match set to false the flags are not checked;
// RegExp.prototype[Symbol.matchAll] then stops after the first match.
const notRegExp = /./;
notRegExp[Symbol.match] = false;
assert([..."ab".matchAll(notRegExp)].length === 1, "matchAll non-regexp");
// The flags check runs before Symbol.matchAll is read.
const order = [];
const custom = {
  get [Symbol.match]() { order.push("match"); return true; },
  get flags() { order.push("flags"); return "g"; },
  get [Symbol.matchAll]() {
    order.push("matchAll");
    return () => "custom";
  },
};
assert("x".matchAll(custom) === "custom", "matchAll custom matcher");
assert(order.join() === "match,flags,matchAll", "matchAll order: " + order);

// Error cause option.
const e1 = new Error("x", { cause: 1 });
const causeDesc = Object.getOwnPropertyDescriptor(e1, "cause");
assert(causeDesc.value === 1 && causeDesc.writable && !causeDesc.enumerable &&
       causeDesc.configurable, "Error cause attributes");
assert("cause" in new TypeError("x", { cause: 1 }), "TypeError cause");
assert(new RangeError("x", { cause: undefined }).hasOwnProperty("cause"),
       "cause: undefined is installed");
assert(!new Error("x", {}).hasOwnProperty("cause"), "no cause without option");
assert(!new Error("x").hasOwnProperty("cause"), "no cause without options");
assert(!new Error("x", 1).hasOwnProperty("cause"), "primitive options");
assert(Error("x", { cause: 2 }).cause === 2, "Error called as a function");
assert(new Error(undefined, { cause: 3 }).cause === 3, "cause without message");
const proto = { cause: 4 };
assert(new Error("x", Object.create(proto)).cause === 4, "inherited cause");
const agg = new AggregateError([1], "m", { cause: 5 });
assert(agg.cause === 5 && agg.errors.length === 1 && agg.message === "m",
       "AggregateError cause");
assert(!new AggregateError([], "m").hasOwnProperty("cause"),
       "AggregateError without options");
class MyError extends Error {}
assert(new MyError("x", { cause: 6 }).cause === 6, "subclass cause");
assertThrows(SyntaxError, () => new Error("x", {
  get cause() { throw new SyntaxError("getter"); },
}), "cause getter exception");
// The message is converted before the cause is read.
const steps = [];
new Error({ toString() { steps.push("message"); return "m"; } }, {
  get cause() { steps.push("cause"); return 0; },
});
assert(steps.join() === "message,cause", "Error order: " + steps);
