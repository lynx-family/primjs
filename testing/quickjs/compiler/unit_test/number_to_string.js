// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Number::toString must produce the shortest decimal representation that
// converts back to the same Number, including at normal powers of two where
// the rounding interval below the value is half as wide as the interval above.

function assertEq(actual, expected, label) {
  if (actual !== expected) {
    throw new Error(`${label}: got ${JSON.stringify(actual)}, expected ${JSON.stringify(expected)}`);
  }
}

// Explicit regression cases covering exact ties, non-ties, trailing zeros
// before increment (-778), and trailing zeros produced by increment (-645, -569).
const exactCases = [
  [-24, "5.960464477539063e-8"],
  [-44, "5.684341886080802e-14"],
  [-569, "5.17526350329881e-172"],
  [-645, "6.84940421565126e-195"],
  [-778, "6.290184345309701e-235"],
  [-791, "7.678447687145631e-239"],
  [-1017, "7.120236347223045e-307"],
  [-1022, "2.2250738585072014e-308"],
  [-1074, "5e-324"],
];

for (const [e, expected] of exactCases) {
  const v = 2 ** e;
  assertEq(String(v), expected, `String(2 ** ${e})`);
  assertEq(String(-v), "-" + expected, `String(-(2 ** ${e}))`);
  assertEq(v.toExponential(), expected, `(2 ** ${e}).toExponential()`);
  assertEq(JSON.stringify(v), expected, `JSON.stringify(2 ** ${e})`);
  assertEq(Number(expected), v, `Number(${expected}) === 2 ** ${e}`);
}

function parseSignificantDigits(s) {
  let mant = s;
  let exp = 0;
  const eIdx = s.indexOf("e");
  if (eIdx !== -1) {
    mant = s.slice(0, eIdx);
    exp = Number(s.slice(eIdx + 1));
  }
  const dotIdx = mant.indexOf(".");
  let digits;
  if (dotIdx !== -1) {
    exp -= mant.length - dotIdx - 1;
    digits = mant.slice(0, dotIdx) + mant.slice(dotIdx + 1);
  } else {
    digits = mant;
  }
  digits = digits.replace(/^0+/, "");
  while (digits.length > 1 && digits.endsWith("0")) {
    digits = digits.slice(0, -1);
    exp++;
  }
  return [digits, exp];
}

// Verify all 2,098 finite powers of two round-trip and have no shorter
// decimal representation that converts back to the same Number.
for (let e = -1074; e <= 1023; e++) {
  const v = 2 ** e;
  const s = String(v);
  assertEq(Number(s), v, `round-trip String(2 ** ${e})`);
  assertEq(Number(v.toExponential()), v, `round-trip (2 ** ${e}).toExponential()`);
  assertEq(Number(String(-v)), -v, `round-trip String(-(2 ** ${e}))`);

  const [digits, exp] = parseSignificantDigits(s);
  if (digits.length > 1) {
    const lo = digits.slice(0, -1);
    const hi = String(BigInt(lo) + 1n);
    const nextExp = exp + 1;
    const loStr = `${lo}e${nextExp}`;
    const hiStr = `${hi}e${nextExp}`;
    if (Number(loStr) === v) {
      throw new Error(`2 ** ${e}: ${s} is not shortest; ${loStr} also converts back`);
    }
    if (Number(hiStr) === v) {
      throw new Error(`2 ** ${e}: ${s} is not shortest; ${hiStr} also converts back`);
    }
  }
}
