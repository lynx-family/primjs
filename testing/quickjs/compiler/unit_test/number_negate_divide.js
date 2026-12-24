// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Numbers are stored either as int32 or as float64. Negation and division have
// fast paths for both, which must agree on -0, NaN and the int32 boundaries.

function check(actual, expected, message) {
  if (!Object.is(actual, expected)) {
    const show = (v) => (Object.is(v, -0) ? "-0" : String(v));
    throw new Error(`${message}: ${show(actual)} !== ${show(expected)}`);
  }
}

function neg(x) {
  return -x;
}

function div(a, b) {
  return a / b;
}

// Zeros computed as float64 rather than int32.
const floatZeros = [
  0.5 - 0.5, 1.5 * 0, 0.1 + -0.1, new Float64Array(1)[0], -neg(0),
];
for (const zero of floatZeros) {
  check(zero, 0, "float64 zero");
  check(neg(zero), -0, "-(+0)");
  check(neg(neg(zero)), 0, "-(-0)");
  check(1 / neg(zero), -Infinity, "1 / -(+0)");
  check(Math.atan2(neg(zero), -1), -Math.PI, "atan2(-(+0), -1)");
}

const negateCases = [
  [0, -0], [-0, 0], [1, -1], [-1, 1], [1.5, -1.5], [-1.5, 1.5],
  [2147483647, -2147483647], [-2147483648, 2147483648],
  [2147483648, -2147483648], [NaN, NaN], [Infinity, -Infinity],
  [-Infinity, Infinity], [Number.MIN_VALUE, -Number.MIN_VALUE],
  [Number.MAX_VALUE, -Number.MAX_VALUE],
];
for (const [input, expected] of negateCases) {
  check(neg(input), expected, `-(${input})`);
}

const divideCases = [
  [0, 5, 0], [0, -5, -0], [6, 3, 2], [-6, 3, -2], [6, -3, -2], [-6, -3, 2],
  [7, 2, 3.5], [-7, 2, -3.5], [1, 3, 0.3333333333333333], [1, -2, -0.5],
  [1, 0, Infinity], [-1, 0, -Infinity], [0, 0, NaN],
  [2147483647, 1, 2147483647], [2147483647, -1, -2147483647],
  [-2147483648, 1, -2147483648], [-2147483648, -1, 2147483648],
  [-2147483648, 2, -1073741824], [-2147483648, -2147483648, 1],
  [1, 2147483647, 4.656612875245797e-10],
];
for (const [a, b, expected] of divideCases) {
  check(div(a, b), expected, `${a} / ${b}`);
}

// An exact quotient must behave like any other integer.
const array = [10, 20, 30, 40];
for (let i = 0; i < array.length; i++) {
  const index = div(i * 6, 6);
  check(index, i, "exact quotient");
  check(array[index], array[i], "exact quotient as an index");
  check(index + 1, i + 1, "exact quotient + 1");
  check(index | 0, i, "exact quotient | 0");
}
check(div(-2147483648, 1) - 1, -2147483649, "INT32_MIN quotient - 1");
check(div(2147483647, 1) + 1, 2147483648, "INT32_MAX quotient + 1");
check(neg(div(0, 5)), -0, "-(0 / 5)");
