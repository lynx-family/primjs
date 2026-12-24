// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// An integral index may be stored as float64, for example after 0.5 + 0.5. It
// must name the same property as the int, and other float64 keys must not be
// mistaken for an index.

function check(actual, expected, message) {
  if (!Object.is(actual, expected)) {
    throw new Error(`${message}: ${String(actual)} !== ${String(expected)}`);
  }
}

function checkThrows(callback, type, message) {
  try {
    callback();
  } catch (error) {
    check(error instanceof type, true, message);
    return error.message;
  }
  throw new Error(`${message}: did not throw`);
}

// Float64Array elements are always read as float64.
const box = new Float64Array(1);
function f64(value) {
  box[0] = value;
  return box[0];
}

function get(object, key) {
  return object[key];
}

function set(object, key, value) {
  object[key] = value;
}

function call(object, key) {
  return object[key]();
}

// Arrays: read, write, append, sparse write and out-of-range read.
const array = [10, 20, 30];
check(get(array, f64(0)), 10, "array[0]");
check(get(array, f64(-0)), 10, "array[-0]");
check(get(array, f64(2)), 30, "array[2]");
check(get(array, f64(3)), undefined, "array[3]");
set(array, f64(1), 21);
check(array[1], 21, "array[1] = 21");
set(array, f64(-0), 11);
check(array[0], 11, "array[-0] = 11");
set(array, f64(3), 40);
check(array.length, 4, "append");
check(array[3], 40, "appended value");
set(array, f64(10), 100);
check(array.length, 11, "sparse write");
check(Object.keys(array).join(), "0,1,2,3,10", "sparse keys");

// Keys that are not an array index stay ordinary properties.
const names = [
  [1.5, "1.5"], [-1, "-1"], [NaN, "NaN"], [Infinity, "Infinity"],
  [-Infinity, "-Infinity"], [4294967295, "4294967295"], [1e21, "1e+21"],
  [5e-324, "5e-324"], [2 ** 53, "9007199254740992"],
];
for (const [key, name] of names) {
  const target = [1, 2];
  check(get(target, f64(key)), undefined, `missing ${name}`);
  set(target, f64(key), name);
  check(target.length, 2, `length after ${name}`);
  check(target[name], name, `target["${name}"]`);
  check(get(target, f64(key)), name, `target[${name}]`);
}

// Indices around the int32 limit.
for (const key of [2147483646, 2147483647, 2147483648, 4294967294]) {
  const target = [];
  set(target, f64(key), key);
  check(target.length, key + 1, `length after index ${key}`);
  check(target[String(key)], key, `index ${key}`);
  check(get(target, f64(key)), key, `float64 index ${key}`);
}

// Array elements that are not plain writable data.
const frozen = Object.freeze([1]);
checkThrows(() => { "use strict"; frozen[f64(0)] = 2; }, TypeError, "frozen");
check(frozen[0], 1, "frozen element");
const accessor = [0];
Object.defineProperty(accessor, 0, {
  get() { return this === accessor ? "getter" : "wrong this"; },
});
check(get(accessor, f64(0)), "getter", "accessor element");
check(call([function () { return this.length; }], f64(0)), 1, "method call");

// Typed arrays ignore writes that are not a valid index.
for (const Type of [
  Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array,
  Int32Array, Uint32Array, Float32Array, Float64Array,
]) {
  const typed = new Type([1, 2, 3]);
  check(get(typed, f64(2)), 3, `${Type.name} read`);
  set(typed, f64(1), 7);
  check(typed[1], 7, `${Type.name} write`);
  for (const key of [3, 1.5, -1, NaN, 4294967296]) {
    set(typed, f64(key), 9);
    check(get(typed, f64(key)), undefined, `${Type.name}[${key}]`);
  }
  check(typed.join(), "1,7,3", `${Type.name} contents`);
  check(Object.keys(typed).join(), "0,1,2", `${Type.name} keys`);
}
const big = new BigInt64Array(2);
set(big, f64(1), 5n);
check(get(big, f64(1)), 5n, "BigInt64Array");

// Strings, arguments, plain objects and proxies.
check(get("abc", f64(1)), "b", "string character");
check(get("abc", f64(3)), undefined, "string out of range");
check(get("abc", f64(0.5)), undefined, "string fraction");
(function () {
  check(get(arguments, f64(1)), "y", "arguments read");
  set(arguments, f64(1), "z");
  check(arguments[1], "z", "arguments write");
})("x", "y");
const plain = { 1: "one", 1.5: "fraction" };
check(get(plain, f64(1)), "one", "object integer key");
check(get(plain, f64(1.5)), "fraction", "object fraction key");
set(plain, f64(2), "two");
check(plain["2"], "two", "object write");
const seen = [];
const proxy = new Proxy([], {
  get(target, key) { seen.push(key); return key; },
  set(target, key) { seen.push(key); return true; },
});
get(proxy, f64(4));
set(proxy, f64(-0), 1);
check(seen.every((key) => typeof key === "string"), true, "proxy key type");
check(seen.join(), "4,0", "proxy keys");

// A null or undefined receiver still throws.
for (const receiver of [null, undefined]) {
  checkThrows(() => get(receiver, f64(1)), TypeError, "read");
  checkThrows(() => set(receiver, f64(1), 1), TypeError, "write");
}
