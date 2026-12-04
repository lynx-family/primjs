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

// Object.isFrozen and Object.isSealed check IsExtensible before reading the
// own keys, and stop there when the object is extensible.
{
  const log = [];
  const handler = {
    isExtensible(t) { log.push("isExtensible"); return Reflect.isExtensible(t); },
    ownKeys(t) { log.push("ownKeys"); return Reflect.ownKeys(t); },
    getOwnPropertyDescriptor(t, k) {
      log.push("gOPD " + String(k));
      return Reflect.getOwnPropertyDescriptor(t, k);
    },
  };
  const p = new Proxy({ x: 1 }, handler);
  assert(Object.isFrozen(p) === false && Object.isSealed(p) === false,
         "extensible proxy is not frozen or sealed");
  assert(log.join() === "isExtensible,isExtensible", "extensible: " + log);

  log.length = 0;
  const frozen = new Proxy(Object.freeze({ x: 1 }), handler);
  assert(Object.isFrozen(frozen) === true, "frozen proxy");
  assert(log.join() === "isExtensible,ownKeys,gOPD x", "frozen: " + log);

  log.length = 0;
  const sealed = new Proxy(Object.seal({ x: 1 }), handler);
  assert(Object.isSealed(sealed) === true, "sealed proxy is sealed");
  assert(Object.isFrozen(sealed) === false, "sealed proxy is not frozen");

  assert(Object.isFrozen(Object.preventExtensions({})) === true, "empty");
  assert(Object.isSealed(Object.preventExtensions({ y: 1 })) === false,
         "non-extensible with a configurable property");
  assert(Object.isFrozen(1) === true && Object.isSealed("s") === true,
         "primitives");
  const error = new Error("isExtensible");
  assertThrows(Error, () => Object.isFrozen(new Proxy({}, {
    isExtensible() { throw error; },
    ownKeys() { throw new TypeError("ownKeys must not be called"); },
  })), "isExtensible error");
}

// The Array constructor defines its elements; it does not call setters on
// Array.prototype.
{
  let setterArg = "not called";
  Object.defineProperty(Array.prototype, 0, {
    set(v) { setterArg = v; },
    configurable: true,
  });
  try {
    const a = new Array("x", "y");
    assert(setterArg === "not called", "Array.prototype setter was called");
    assert(a.hasOwnProperty(0) && a[0] === "x" && a[1] === "y" &&
           a.length === 2, "new Array elements");
    const b = Array(1, 2, 3);
    assert(setterArg === "not called" && b.hasOwnProperty(0) &&
           b.join() === "1,2,3", "Array() elements");
  } finally {
    delete Array.prototype[0];
  }
  class MyArray extends Array {}
  const m = new MyArray(4, 5);
  assert(m instanceof MyArray && m.length === 2 && m[1] === 5, "subclass");
  assert(new Array(3).length === 3 && !new Array(3).hasOwnProperty(0),
         "new Array(length)");
}

// A rest parameter, whatever its binding, does not count toward length.
assert(((a, ...b) => {}).length === 1, "length (a, ...b)");
assert(((a, ...[b]) => {}).length === 1, "length (a, ...[b])");
assert(((a, ...{ b }) => {}).length === 1, "length (a, ...{b})");
assert(((...[a, b]) => {}).length === 0, "length (...[a, b])");
assert((function (a, ...[b]) {}).length === 1, "length function (a, ...[b])");
assert(((a, [b], ...[c]) => {}).length === 2, "length (a, [b], ...[c])");
assert(((a, b = 1, ...[c]) => {}).length === 1, "length (a, b = 1, ...[c])");
assert(((a, ...[b]) => a + b)(1, 2) === 3, "destructured rest value");

// Proxy invariants call IsExtensible on the target, which may be a Proxy.
{
  const target = { a: 1 };
  Object.preventExtensions(target);
  const proxyTarget = new Proxy(target, {});
  assertThrows(TypeError, () => "a" in new Proxy(proxyTarget, {
    has: () => false,
  }), "has invariant");
  assertThrows(TypeError, () => Object.getOwnPropertyDescriptor(
    new Proxy(proxyTarget, { getOwnPropertyDescriptor: () => undefined }), "a"),
    "getOwnPropertyDescriptor invariant (undefined)");
  assertThrows(TypeError, () => Object.getOwnPropertyDescriptor(
    new Proxy(proxyTarget, {
      getOwnPropertyDescriptor: () => ({ value: 1, configurable: true }),
    }), "b"), "getOwnPropertyDescriptor invariant (new property)");
  assertThrows(TypeError, () => Object.defineProperty(
    new Proxy(proxyTarget, { defineProperty: () => true }), "b",
    { value: 1, configurable: true }), "defineProperty invariant");

  // An extensible Proxy target still allows these trap results.
  const open = new Proxy({ a: 1 }, {});
  assert(!("a" in new Proxy(open, { has: () => false })), "has extensible");
  assert(Object.getOwnPropertyDescriptor(
    new Proxy(open, { getOwnPropertyDescriptor: () => undefined }), "a") ===
    undefined, "getOwnPropertyDescriptor extensible");
  Object.defineProperty(new Proxy(open, { defineProperty: () => true }), "b",
                        { value: 1, configurable: true });

  // The target's isExtensible trap is called, and its error propagates.
  const error = new Error("isExtensible");
  const throwing = new Proxy({ a: 1 }, {
    isExtensible() { throw error; },
  });
  for (const op of [
    () => "a" in new Proxy(throwing, { has: () => false }),
    () => Object.getOwnPropertyDescriptor(
      new Proxy(throwing, { getOwnPropertyDescriptor: () => undefined }), "a"),
    () => Object.defineProperty(
      new Proxy(throwing, { defineProperty: () => true }), "b", { value: 1 }),
  ]) {
    try {
      op();
      throw new Error("no exception");
    } catch (e) {
      assert(e === error, "isExtensible error: " + e);
    }
  }
}

// ToPropertyDescriptor returns an error thrown while reading a field.
{
  const error = new Error("thrown by a field");
  for (const field of ["enumerable", "configurable", "value", "writable",
                       "get", "set"]) {
    const desc = {};
    Object.defineProperty(desc, field, { get() { throw error; } });
    try {
      Object.defineProperty({}, "p", desc);
      throw new Error("no exception for " + field);
    } catch (e) {
      assert(e === error, field + ": " + e);
    }
  }
  const hasError = new Error("thrown by has");
  try {
    Object.defineProperty({}, "p", new Proxy({}, {
      has() { throw hasError; },
    }));
    throw new Error("no exception for has");
  } catch (e) {
    assert(e === hasError, "has: " + e);
  }
  assertThrows(TypeError, () => Object.defineProperty({}, "p", { get: 1 }),
               "invalid getter");
  assertThrows(TypeError, () => Object.defineProperty({}, "p", { set: 1 }),
               "invalid setter");
}

// ToPropertyDescriptor reads enumerable, configurable, value, writable, get
// and set, in that order.
{
  const log = [];
  const descriptor = new Proxy({
    enumerable: true, configurable: true, value: 1, writable: true,
  }, {
    has(target, key) { log.push("has " + key); return key in target; },
    get(target, key) { log.push("get " + key); return target[key]; },
  });
  const o = {};
  Object.defineProperty(o, "p", descriptor);
  assert(log.join(", ") === "has enumerable, get enumerable, " +
         "has configurable, get configurable, has value, get value, " +
         "has writable, get writable, has get, has set", log.join(", "));
  const d = Object.getOwnPropertyDescriptor(o, "p");
  assert(d.value === 1 && d.writable && d.enumerable && d.configurable,
         "defined descriptor");

  log.length = 0;
  Object.defineProperties({}, { q: descriptor });
  assert(log[0] === "has enumerable" && log[2] === "has configurable",
         "defineProperties order");
  log.length = 0;
  Object.create(null, { q: descriptor });
  assert(log[0] === "has enumerable", "Object.create order");
}

console.log("integrity_descriptor_conformance passed");
