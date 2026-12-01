// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

function assertEq(actual, expected, label) {
  if (!Object.is(actual, expected)) {
    throw new Error(`${label}: expected ${expected}, got ${actual}`);
  }
}

// ECMA-262 Date Time String Format (UTC / explicit offset)
const isoUtcCases = [
  // Omitted seconds with numeric timezone offset
  ["2020-03-04T05:06+01:30", "2020-03-04T03:36:00.000Z"],
  ["2020-03-04T05:06-05:00", "2020-03-04T10:06:00.000Z"],
  ["2020-03-04T05:06+00:00", "2020-03-04T05:06:00.000Z"],
  ["2020-03-04T05:06-00:00", "2020-03-04T05:06:00.000Z"],
  ["2020-03-04T05:06Z", "2020-03-04T05:06:00.000Z"],
  ["2020-03-04T05:06:00+01:30", "2020-03-04T03:36:00.000Z"],
  // Year-only and year-month forms followed by time
  ["2020T05:06Z", "2020-01-01T05:06:00.000Z"],
  ["2020-03T05:06Z", "2020-03-01T05:06:00.000Z"],
  ["2020T05:06+01:30", "2020-01-01T03:36:00.000Z"],
  ["2020-03T05:06-05:00", "2020-03-01T10:06:00.000Z"],
  ["2020T05:06:07Z", "2020-01-01T05:06:07.000Z"],
  ["2020-03T05:06:07.890+02:00", "2020-03-01T03:06:07.890Z"],
  // Date-only forms (always UTC)
  ["2020", "2020-01-01T00:00:00.000Z"],
  ["2020-03", "2020-03-01T00:00:00.000Z"],
  ["2020-03-04", "2020-03-04T00:00:00.000Z"],
  ["+002020-03-04", "2020-03-04T00:00:00.000Z"],
  ["+000000-01-01", "0000-01-01T00:00:00.000Z"],
  ["-000001-01-01", "-000001-01-01T00:00:00.000Z"],
  // 24:00 midnight special case and fractional seconds
  ["2020-03-04T24:00Z", "2020-03-05T00:00:00.000Z"],
  ["2020-03-04T24:00:00.000Z", "2020-03-05T00:00:00.000Z"],
  ["2020-03-04T05:06:07.1Z", "2020-03-04T05:06:07.100Z"],
  ["2020-03-04T05:06:07.12Z", "2020-03-04T05:06:07.120Z"],
  ["2020-03-04T05:06:07.123999Z", "2020-03-04T05:06:07.123Z"],
  // toUTCString / toString forms
  ["Tue, 02 Jan 2018 23:04:46 GMT", "2018-01-02T23:04:46.000Z"],
  ["Wed Jan 03 2018 00:05:22 GMT+0100 (CET)", "2018-01-02T23:05:22.000Z"],
];

for (const [input, expected] of isoUtcCases) {
  const d = new Date(input);
  assertEq(d.toISOString(), expected, `new Date(${JSON.stringify(input)})`);
  assertEq(Date.parse(input), d.getTime(), `Date.parse(${JSON.stringify(input)})`);
}

// Local date-time forms without timezone offset (timezone-independent checks)
const localCases = [
  ["2020-03-04T05:06", new Date(2020, 2, 4, 5, 6, 0, 0).getTime()],
  ["2020-07-04T05:06", new Date(2020, 6, 4, 5, 6, 0, 0).getTime()],
  ["2020T05:06", new Date(2020, 0, 1, 5, 6, 0, 0).getTime()],
  ["2020-03T05:06", new Date(2020, 2, 1, 5, 6, 0, 0).getTime()],
  ["2020/03/04", new Date(2020, 2, 4, 0, 0, 0, 0).getTime()],
  ["2020-03-04 05:06:07", new Date(2020, 2, 4, 5, 6, 7, 0).getTime()],
];

for (const [input, expected] of localCases) {
  assertEq(Date.parse(input), expected, `local Date.parse(${JSON.stringify(input)})`);
}

// Invalid ISO strings must produce NaN
const invalidCases = [
  "-000000-01-01T00:00:00.000Z",
  "2020-00-01",
  "2020-13-01",
  "2020-03-00",
  "2020-03-32",
  "2020-03-04T24:01Z",
  "2020-03-04T24:00:01Z",
  "2020-03-04T25:00Z",
  "2020-03-04T05:60Z",
  "2020-03-04T05:06:60Z",
  "2020-03-04T05:06+24:00",
  "2020-03-04T05:06+01:60",
  "2020-03-04T05:06+01",
  "2020-03-04T05:06Zextra",
  "2020-03-04\u0000extra",
];

for (const input of invalidCases) {
  assertEq(Date.parse(input), NaN, `invalid Date.parse(${JSON.stringify(input)})`);
}
