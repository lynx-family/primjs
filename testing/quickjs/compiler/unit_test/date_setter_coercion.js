// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// The Date setters convert every argument with ToNumber, in order, before they
// look at the time value: when the date is invalid, and after an argument that
// isn't finite.

function check(name, actual, expected) {
  const a = JSON.stringify(actual);
  const e = JSON.stringify(expected);
  if (a !== e) throw new Error(`${name}: got ${a}, expected ${e}`);
}

const setters = {
  setMilliseconds: 1, setSeconds: 2, setMinutes: 3, setHours: 4,
  setDate: 1, setMonth: 2,
  setUTCMilliseconds: 1, setUTCSeconds: 2, setUTCMinutes: 3, setUTCHours: 4,
  setUTCDate: 1, setUTCMonth: 2,
};

function logged(log, name) {
  return { valueOf() { log.push(name); return 1; } };
}

// An invalid date still converts every argument, and stays invalid.
for (const [name, count] of Object.entries(setters)) {
  const log = [];
  const args = [];
  for (let i = 0; i < count; i++) args.push(logged(log, "arg" + i));
  const date = new Date(NaN);
  const result = date[name](...args);
  const expectedLog = args.map((_, i) => "arg" + i);
  check(name + " on an invalid date",
        [log, Number.isNaN(result), Number.isNaN(date.getTime())],
        [expectedLog, true, true]);
}

// The time value is read before the arguments are converted, and an invalid
// date is left as the arguments left it.
for (const name of Object.keys(setters)) {
  const date = new Date(NaN);
  const result = date[name]({ valueOf() { date.setTime(0); return 1; } });
  check(name + " reads the date first", [Number.isNaN(result), date.getTime()],
        [true, 0]);
}

// An argument that isn't finite doesn't stop the conversion of the rest.
(() => {
  const log = [];
  const date = new Date(2020, 0, 1);
  const result = date.setHours(NaN, logged(log, "min"), logged(log, "sec"),
                               logged(log, "ms"));
  check("setHours after NaN",
        [log, Number.isNaN(result), Number.isNaN(date.getTime())],
        [["min", "sec", "ms"], true, true]);
})();

// Valid dates are unchanged.
(() => {
  const date = new Date(2020, 0, 1);
  date.setHours(5, 6, 7, 8);
  check("setHours", [date.getHours(), date.getMinutes(), date.getSeconds(),
                     date.getMilliseconds()], [5, 6, 7, 8]);
  const utc = new Date(Date.UTC(2020, 0, 31));
  utc.setUTCMonth(1, 15);
  check("setUTCMonth", [utc.getUTCMonth(), utc.getUTCDate()], [1, 15]);
  // setFullYear treats an invalid date as +0.
  const year = new Date(NaN);
  year.setFullYear(2000);
  check("setFullYear on an invalid date", year.getFullYear(), 2000);
})();
