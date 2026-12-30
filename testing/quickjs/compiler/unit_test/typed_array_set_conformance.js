// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

function assert(cond, message) {
  if (!cond) throw new Error(message);
}

function assertSame(actual, expected, message) {
  if (!Object.is(actual, expected)) {
    throw new Error(message + ": expected " + String(expected) + ", got " +
                    String(actual));
  }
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

const numberCtors = [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array,
                     Uint16Array, Int32Array, Uint32Array, Float32Array,
                     Float64Array];
const bigintCtors = [BigInt64Array, BigUint64Array];

// Reflect.set with a canonical numeric key that is not a valid integer index
// never creates an own property on the typed array and returns true.
for (const TA of numberCtors.concat(bigintCtors)) {
  const one = bigintCtors.includes(TA) ? 1n : 1;
  const a = new TA(1);
  for (const key of ["-0", "1.5", "-1", "5", "NaN", "Infinity", "-Infinity",
                     "4294967296"]) {
    assertSame(Reflect.set(a, key, one), true, TA.name + " Reflect.set " + key);
    assertSame(a.hasOwnProperty(key), false, TA.name + " own " + key);
  }
  assertSame(JSON.stringify(Object.keys(a)), '["0"]', TA.name + " keys");
  assertSame(Reflect.set(a, "0", one), true, TA.name + " valid index");
  assertSame(a[0], one, TA.name + " valid index value");
  // A key that is not numeric is an ordinary property.
  assertSame(Reflect.set(a, "foo", one), true, TA.name + " foo");
  assertSame(a.foo, one, TA.name + " foo value");
}

// The value is still converted for an invalid index when the typed array is
// the receiver.
{
  let calls = 0;
  const v = { valueOf() { calls++; return 1; } };
  assertSame(Reflect.set(new Int8Array(1), "5", v), true, "converted oob");
  assertSame(calls, 1, "valueOf called once");
  assertThrows(TypeError, () => Reflect.set(new BigInt64Array(1), "5", 1),
               "BigInt conversion of oob value");
}

// With another receiver and an invalid index, the prototype chain is not
// consulted, nothing is written and the result is true.
{
  let setterCalls = 0;
  Object.defineProperty(Object.prototype, "1.5", {
    set() { setterCalls++; },
    configurable: true,
  });
  Object.defineProperty(Object.prototype, "7", {
    set() { setterCalls++; },
    configurable: true,
  });
  try {
    const receiver = {};
    assertSame(Reflect.set(new Int8Array(1), "1.5", 1, receiver), true,
               "other receiver 1.5");
    assertSame(Reflect.set(new Int8Array(1), "7", 1, receiver), true,
               "other receiver 7");
    assertSame(setterCalls, 0, "prototype setters not called");
    assertSame(Object.keys(receiver).length, 0, "receiver unchanged");
  } finally {
    delete Object.prototype["1.5"];
    delete Object.prototype["7"];
  }
  let calls = 0;
  const v = { valueOf() { calls++; return 1; } };
  assertSame(Reflect.set(new Int8Array(1), 100, v, {}), true,
             "no conversion with another receiver");
  assertSame(calls, 0, "valueOf not called with another receiver");
  assertSame(Reflect.set(new Int8Array(1), 100, 1, "not an object"), true,
             "primitive receiver");
}

// With another receiver and a valid index, OrdinarySet defines the property
// on the receiver; a typed array receiver rejects an out-of-range index.
{
  const shorter = new Int8Array(1);
  assertSame(Reflect.set(new Int8Array(4), 2, 1, shorter), false,
             "shorter receiver");
  assertSame(JSON.stringify(Object.keys(shorter)), '["0"]',
             "shorter receiver keys");
  const longer = new Int8Array(4);
  assertSame(Reflect.set(new Int8Array(1), 0, 9, longer), true,
             "longer receiver");
  assertSame(longer[0], 9, "longer receiver value");
  const obj = {};
  assertSame(Reflect.set(new Int8Array(1), 0, 9, obj), true, "object receiver");
  assertSame(obj[0], 9, "object receiver value");
  assertSame(Reflect.set(new Int8Array(1), 0, 9, "str"), false,
             "primitive receiver with valid index");
  assertSame(Reflect.set({}, "5", 1, new Int8Array(1)), false,
             "typed array receiver of an ordinary target");
  // Heap values on the paths that return early: the value must be released
  // (checked by the leak sanitizer in reference counting builds).
  const str = ["a", "b"].join("");
  assertSame(Reflect.set(new Int8Array(1), 0, {}, "str"), false,
             "object value, primitive receiver");
  assertSame(Reflect.set(new Int8Array(1), 0, str, "str"), false,
             "string value, primitive receiver");
  assertSame(Reflect.set({ a: 1 }, "a", {}, 1), false,
             "ordinary target, primitive receiver");
  const revoked = Proxy.revocable({}, {});
  revoked.revoke();
  assertThrows(TypeError,
               () => Reflect.set({ a: 1 }, "a", {}, revoked.proxy),
               "revoked proxy receiver");
  assertThrows(TypeError,
               () => Reflect.set(new Int8Array(1), 0, str, revoked.proxy),
               "revoked proxy receiver of a typed array");
}

// A typed array on the prototype chain of an ordinary object.
{
  const ta = new Int8Array(2);
  const o = Object.create(ta);
  o[5] = 1;
  o["1.5"] = 1;
  assertSame(o.hasOwnProperty("5"), false, "proto oob");
  assertSame(o.hasOwnProperty("1.5"), false, "proto non integer");
  o[0] = 3;
  assertSame(o.hasOwnProperty("0"), true, "proto valid index");
  assertSame(ta[0], 0, "proto valid index leaves the typed array");
  assertSame(Reflect.set(o, "5", 1), true, "Reflect.set through proto");
  assertSame(o.hasOwnProperty("5"), false, "Reflect.set through proto oob");
}

// Proxy without a set trap forwards to the typed array.
{
  const ta = new Int8Array(1);
  const p = new Proxy(ta, {});
  p["1.5"] = 1;
  p[3] = 1;
  assertSame(JSON.stringify(Object.keys(ta)), '["0"]', "proxy forwarding");
}

// Plain assignment: "NaN" is a numeric key like "Infinity".
{
  const ta = new Int8Array(1);
  ta.NaN = 1;
  ta.Infinity = 1;
  ta["-Infinity"] = 1;
  ta["-NaN"] = 1;
  ta["-"] = 1;
  assertSame(ta.NaN, undefined, "NaN");
  assertSame(ta.Infinity, undefined, "Infinity");
  assertSame(ta["-Infinity"], undefined, "-Infinity");
  assertSame(ta["-NaN"], 1, "-NaN is not canonical");
  assertSame(ta["-"], 1, "- is not numeric");
  assertSame(JSON.stringify(Object.keys(ta)), '["0","-NaN","-"]', "NaN keys");
  assertSame(Object.defineProperty(new Int8Array(1), "Nab", { value: 1 }).Nab,
             1, "Nab is not numeric");
  assertSame(Reflect.defineProperty(new Int8Array(1), "NaN", { value: 1 }),
             false, "defineProperty NaN");
  assertSame("NaN" in new Int8Array(1), false, "NaN in");
}

// Writing an out-of-range element is ignored, also in strict mode.
{
  const ta = new Float64Array(1);
  const strictSet = function () { "use strict"; ta[5] = 1; ta[-1] = 1; };
  strictSet();
  assertSame(JSON.stringify(Object.keys(ta)), '["0"]', "strict oob");
}

// The TypedArray constructor does not read the source buffer's species.
{
  const source = new Uint8Array(4);
  let speciesRead = false;
  source.buffer.constructor = {
    get [Symbol.species]() {
      speciesRead = true;
      return ArrayBuffer;
    },
  };
  const copy = new Uint8Array(source);
  assertSame(speciesRead, false, "species not read");
  assertSame(Object.getPrototypeOf(copy.buffer), ArrayBuffer.prototype,
             "buffer is an ArrayBuffer");
  const other = new Int16Array(source);
  assertSame(speciesRead, false, "species not read for another type");
  assertSame(other.length, 4, "converted length");
}

// slice into a species result that views the same buffer copies byte by
// byte in ascending order.
{
  const source = new Uint8Array([1, 2, 3, 4]);
  source.constructor = {
    [Symbol.species]: function (length) {
      return new Uint8Array(source.buffer, 1, length);
    },
  };
  source.slice(0, 3);
  assertSame(source.join(","), "1,1,1,1", "overlapping slice");

  const source2 = new Uint8Array([1, 2, 3, 4]);
  source2.constructor = {
    [Symbol.species]: function (length) {
      return new Uint8Array(source2.buffer, 0, length);
    },
  };
  source2.slice(1, 4);
  assertSame(source2.join(","), "2,3,4,4", "overlapping slice backwards");

  const source3 = new Uint8Array([1, 2, 3, 4]);
  const copy = source3.slice(1, 3);
  assertSame(copy.join(","), "2,3", "plain slice");
}

// sort orders -0 before +0.
for (const TA of [Float32Array, Float64Array]) {
  const a = new TA([1, 0, -0, 2, 0, -0, NaN, -1]);
  a.sort();
  const s = Array.from(a, (x) => (Object.is(x, -0) ? "-0" : String(x)));
  assertSame(s.join(","), "-1,-0,-0,0,0,1,2,NaN", TA.name + " sort");
}

// Mixing BigInt and Number typed arrays throws even when the source is empty.
for (const N of numberCtors) {
  for (const B of bigintCtors) {
    assertThrows(TypeError, () => new N(new B(0)), N.name + " from " + B.name);
    assertThrows(TypeError, () => new B(new N(0)), B.name + " from " + N.name);
    assertThrows(TypeError, () => new N(new B(2)),
                 N.name + " from non-empty " + B.name);
    assertThrows(TypeError, () => new N(1).set(new B(0)),
                 N.name + ".set empty " + B.name);
    assertThrows(TypeError, () => new B(1).set(new N(0)),
                 B.name + ".set empty " + N.name);
  }
}
assertSame(new BigInt64Array(new BigUint64Array(0)).length, 0,
           "BigInt to BigInt");
assertSame(new Int8Array(new Float64Array(0)).length, 0, "Number to Number");
assertSame(new BigInt64Array(1).set(new BigUint64Array(0)), undefined,
           "set BigInt to BigInt");
assertSame(new Int8Array(1).set(new Float64Array(0)), undefined,
           "set Number to Number");
assertThrows(RangeError, () => new Uint8Array(1).set(new BigInt64Array(0), 2),
             "set checks bounds before content type");

print("typed_array_set_conformance passed");
