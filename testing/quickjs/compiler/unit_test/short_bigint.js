// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Small BigInts are stored in the value itself and the other ones in the heap.
// The limit is 32 or 64 bits depending on the platform. Check that the
// representation cannot be observed around both limits.

function assertEq(actual, expected, message) {
  if (actual !== expected || !(actual == expected) ||
      !Object.is(actual, expected)) {
    throw new Error(
        message + ': expected ' + String(expected) + ', got ' + String(actual));
  }
}

function assertThrows(errorType, fn, message) {
  try {
    fn();
  } catch (e) {
    if (e instanceof errorType) return;
    throw new Error(message + ': unexpected ' + e);
  }
  throw new Error(message + ': did not throw');
}

// 'big' never fits in a short BigInt, so big + x and big + y are computed on
// the heap and only the final result can become short again.
const big = 2n ** 200n;

const values = [0n, 1n, 2n, 3n, 7n, 10n, 31n, 32n, 33n, 63n, 64n, 65n, 255n];
for (const bits of [31n, 32n, 33n, 62n, 63n, 64n, 65n]) {
  for (const delta of [-2n, -1n, 0n, 1n, 2n]) values.push(2n ** bits + delta);
}
for (const v of values.slice(1)) values.push(-v);

function floorShift(a, n) {
  // a >> n computed without shifts
  const d = 2n ** n;
  const q = a / d;
  return a % d < 0n ? q - 1n : q;
}

for (const a of values) {
  // round trips through strings, numbers, typed arrays and serialization
  for (const radix of [2, 3, 10, 16, 36]) {
    const digits = a.toString(radix);
    let parsed = 0n;
    for (const c of digits.replace('-', '')) {
      parsed = parsed * BigInt(radix) + BigInt(parseInt(c, radix));
    }
    assertEq(a < 0n ? -parsed : parsed, a, 'radix ' + radix);
  }
  assertEq(BigInt(a.toString()), a, 'BigInt(string)');
  assertEq(BigInt(Object(a)), a, 'BigInt(object)');
  assertEq(typeof a, 'bigint', 'typeof');
  assertEq(!!a, a !== 0n, 'ToBoolean');
  assertEq(a ? 1 : 0, a === 0n ? 0 : 1, 'branch');
  assertEq(Number(a), Number(a.toString()), 'Number()');
  assertEq(a == a.toString(), true, '== string');
  assertEq(a.toString() == a, true, 'string ==');
  if (a >= -(2n ** 53n) && a <= 2n ** 53n) {
    assertEq(BigInt(Number(a)), a, 'BigInt(number)');
    assertEq(a == Number(a), true, '== number');
    assertEq(a < Number(a) + 0.5, true, '< float');
    assertEq(a > Number(a) - 0.5, true, '> float');
    assertEq(a === Number(a), false, '=== number');
  }
  assertEq(new BigInt64Array([a])[0], BigInt.asIntN(64, a), 'BigInt64Array');
  assertEq(new BigUint64Array([a])[0], BigInt.asUintN(64, a), 'BigUint64Array');

  // unary operators
  assertEq(-a, (big - a) - big, 'neg');
  assertEq(-(-a), a, 'neg neg');
  assertEq(~a, -a - 1n, 'not');
  let x = a;
  assertEq(x++, a, 'post inc');
  assertEq(x, (big + a + 1n) - big, 'inc');
  assertEq(--x, a, 'dec');
  assertEq(--x, (big + a - 1n) - big, 'dec 2');
  assertThrows(TypeError, () => +a, 'unary plus');
  assertThrows(TypeError, () => a >>> 1n, '>>>');
  assertThrows(TypeError, () => a + 1, 'mixed types');
  assertThrows(RangeError, () => a / 0n, 'division by zero');
  assertThrows(RangeError, () => a % 0n, 'modulo by zero');

  for (const b of values) {
    // The operands reach these results through the heap representation.
    const heapA = big + a, heapB = big + b;
    assertEq(a + b, heapA + heapB - 2n * big, 'add');
    assertEq(a - b, heapA - heapB, 'sub');
    assertEq(a * b, heapA * heapB - big * big - big * a - big * b, 'mul');
    assertEq(a === b, heapA === heapB, '===');
    assertEq(a !== b, heapA !== heapB, '!==');
    assertEq(a == b, heapA == heapB, '==');
    assertEq(a < b, heapA < heapB, '<');
    assertEq(a <= b, heapA <= heapB, '<=');
    assertEq(a > b, heapA > heapB, '>');
    assertEq(a >= b, heapA >= heapB, '>=');
    if (b !== 0n) {
      const q = a / b, r = a % b;
      assertEq(q * b + r, a, 'div and mod');
      assertEq((r < 0n ? -r : r) < (b < 0n ? -b : b), true, 'mod range');
      assertEq(r === 0n || (r < 0n) === (a < 0n), true, 'mod sign');
    }
    // big is above all the bits of b >= 0
    if (a >= 0n && b >= 0n) {
      assertEq(a & b, (heapA & heapB) - big, 'and');
      assertEq(a | b, (heapA | heapB) - big, 'or');
      assertEq(a ^ b, heapA ^ heapB, 'xor');
    }
    assertEq((a & b) + (a | b), a + b, 'and or');
    assertEq((a ^ b) + 2n * (a & b), a + b, 'xor and');
    if (b >= -70n && b <= 70n) {
      const n = b < 0n ? -b : b;
      const left = a * 2n ** n, right = floorShift(a, n);
      assertEq(a << b, b < 0n ? right : left, 'shl');
      assertEq(a >> b, b < 0n ? left : right, 'sar');
      if (b >= 0n) {
        let p = 1n;
        for (let i = 0n; i < b; i++) p *= a;
        assertEq(a ** b, p, 'pow');
      }
    }
  }
}

// huge shift counts
for (const n of [2n ** 31n, 2n ** 40n, 2n ** 70n]) {
  assertEq(5n >> n, 0n, '5n >> huge');
  assertEq(-5n >> n, -1n, '-5n >> huge');
  assertEq(0n << n, 0n, '0n << huge');
  assertThrows(RangeError, () => 1n << n, '1n << huge');
}
assertThrows(RangeError, () => 2n ** -1n, 'negative exponent');

// asIntN and asUintN
for (const a of values) {
  for (const bits of [0, 1, 8, 31, 32, 33, 63, 64, 65, 100]) {
    const modulus = 2n ** BigInt(bits);
    const u = ((a % modulus) + modulus) % modulus;
    assertEq(BigInt.asUintN(bits, a), u, 'asUintN ' + bits);
    assertEq(
        BigInt.asIntN(bits, a), bits && u >= modulus / 2n ? u - modulus : u,
        'asIntN ' + bits);
  }
}

// collections compare BigInts by value
const map = new Map(), set = new Set();
const unique = [...new Set(values.map(String))];
for (const v of values) {
  map.set(v, String(v));
  set.add(v);
}
assertEq(map.size, unique.length, 'Map size');
assertEq(set.size, unique.length, 'Set size');
for (const v of values) {
  const viaHeap = (big + v) - big;
  assertEq(map.get(viaHeap), String(v), 'Map.get');
  assertEq(set.has(viaHeap), true, 'Set.has');
  assertEq(values.includes(viaHeap), true, 'includes');
  assertEq(values.indexOf(viaHeap) >= 0, true, 'indexOf');
}
assertEq(new BigInt64Array([5n, -6n]).indexOf(-6n), 1, 'typed array indexOf');
assertEq(
    new BigInt64Array([5n, -6n]).includes(5n), true, 'typed array includes');
assertEq(new Float64Array([5]).includes(5n), false, 'number is not a BigInt');

// property keys, prototype lookups and conversions
const obj = {
  1n: 'one'
};
obj[2n] = 'two';
assertEq(obj[1], 'one', 'literal key');
assertEq(obj['2'], 'two', 'computed key');
assertEq(['a', 'b'][1n], 'b', 'array index');
assertEq((1n).constructor, BigInt, 'constructor');
Object.defineProperty(BigInt.prototype, 'self', {
  get() {
    'use strict';
    return this;
  },
  configurable: true,
});
assertEq((5n).self, 5n, 'getter receiver');
assertEq((big).self, big, 'getter receiver on the heap');
delete BigInt.prototype.self;
assertEq(`${- 1n}` + 1n, '-11', 'string concatenation');
assertEq(
    [3n, 10n, -1n, 2n].sort((a, b) => (a < b ? -1 : 1)).join(), '-1,2,3,10',
    'sort');
assertEq('1' > 0n, true, 'string > BigInt');
assertEq(1n < 'x', false, 'BigInt < invalid string');
assertEq(1n == 'x', false, 'BigInt == invalid string');
assertEq(1n == true, true, 'BigInt == true');
assertEq(0n == '', true, 'BigInt == empty string');
assertEq(1n < NaN, false, 'BigInt < NaN');
assertEq(1n < Infinity, true, 'BigInt < Infinity');
assertEq(
    1n == {
      valueOf() {
        return 1n;
      }
    },
    true, 'BigInt == object');
assertEq(1n == null, false, 'BigInt == null');
switch (1n) {
  case 1:
    throw new Error('switch matched a number');
  case 1n:
    break;
  default:
    throw new Error('switch did not match');
}

console.log('short_bigint passed');
