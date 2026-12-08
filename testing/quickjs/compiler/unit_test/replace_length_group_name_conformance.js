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

// RegExp.prototype[Symbol.replace] keeps the captures in a List, so setters
// on Array.prototype are not called, with a string or a function replacement.
{
  let poisoned = 0;
  for (let i = 0; i < 6; i++) {
    Object.defineProperty(Array.prototype, i, {
      set() { poisoned++; },
      configurable: true,
    });
  }
  try {
    assertSame(/a/[Symbol.replace]("1a2", "b"), "1b2", "string replacement");
    assertSame("xay".replace(/(a)(b)?/, "[$1$2]"), "x[a]y", "captures");
    assertSame("a-a".replace(/(a)/g, "<$1>"), "<a>-<a>", "global");
    assertSame("xay".replace(/(?<n>a)/, (...args) => args.length), "x5y",
               "function replacement");
  } finally {
    for (let i = 0; i < 6; i++) delete Array.prototype[i];
  }
  assertSame(poisoned, 0, "Array.prototype setters called");
}

// With a replacement string, a groups value other than undefined is
// converted with ToObject.
{
  const re = /./;
  re.exec = () => ({ length: 1, 0: "", index: 0, groups: null });
  assertThrows(TypeError, () => re[Symbol.replace]("bar", ""),
               "groups: null");
  re.exec = () => ({ length: 1, 0: "b", index: 0, groups: "xy" });
  assertSame(re[Symbol.replace]("bar", "[$<length>]"), "[2]ar",
             "groups: string");
  re.exec = () => ({ length: 1, 0: "b", index: 0, groups: null });
  assertSame(re[Symbol.replace]("bar", (...args) => args.length), "4ar",
             "a function replacement gets groups as is");
}

// After an empty match, lastIndex is set from ToLength(lastIndex) + 1 as a
// Number, in Symbol.replace and in the matchAll iterator.
{
  const re = /./g;
  let calls = 0;
  re.exec = function() {
    if (calls++) return null;
    re.lastIndex = { valueOf: () => 2 ** 54 };
    return { length: 1, 0: "", index: 0 };
  };
  re[Symbol.replace]("", "");
  assertSame(re.lastIndex, 2 ** 53, "Symbol.replace lastIndex");

  const savedExec = RegExp.prototype.exec;
  let matcher;
  let calls2 = 0;
  RegExp.prototype.exec = function() {
    matcher = this;
    if (calls2++) return null;
    this.lastIndex = 2 ** 54;
    return { length: 1, 0: "", index: 0 };
  };
  try {
    const it = /./g[Symbol.matchAll]("");
    it.next();
  } finally {
    RegExp.prototype.exec = savedExec;
  }
  assertSame(matcher.lastIndex, 2 ** 53, "matchAll lastIndex");

  assertSame("\u{1F600}\u{1F600}".replace(/(?:)/gu, "-"), "-\u{1F600}-\u{1F600}-",
             "unicode advance");
  assertSame("\u{1F600}".replace(/(?:)/g, "-").length, 5,
             "code unit advance");
}

// padStart and padEnd return the string unchanged when the filler is empty,
// whatever the length.
{
  assertSame("abc".padStart(Infinity, ""), "abc", "padStart Infinity");
  assertSame("abc".padEnd(Infinity, ""), "abc", "padEnd Infinity");
  assertSame("abc".padStart(2 ** 31, ""), "abc", "padStart 2^31");
  assertSame("abc".padStart(6, "12"), "121abc", "padStart");
  assertSame("abc".padEnd(5), "abc  ", "padEnd");
  assertThrows(Error, () => "abc".padEnd(Infinity, "x"), "too long");
}

// FinalizationRegistry.prototype.register has one optional parameter.
assertSame(FinalizationRegistry.prototype.register.length, 2,
           "register.length");

// The array iterator reads its index before the length, whose getter can
// call next() on the same iterator.
{
  let iterator;
  let nested = false;
  let nestedKey;
  const arrayLike = {
    get length() {
      if (!nested) {
        nested = true;
        nestedKey = iterator.next().value;
      }
      return 2;
    },
  };
  iterator = Array.prototype.keys.call(arrayLike);
  const outerKey = iterator.next().value;
  assertSame(nestedKey, 0, "nested key");
  assertSame(outerKey, 0, "outer key");
  assertSame(iterator.next().value, 1, "next key");
  assertSame(JSON.stringify([...[5, 6].entries()]), "[[0,5],[1,6]]",
             "entries");
}

// An invalid length throws a RangeError before the read-only check.
{
  const array = Object.defineProperty([1, 2, 3], "length", { writable: false });
  assertThrows(RangeError, () => Object.defineProperty(array, "length", {
    value: Number.MAX_SAFE_INTEGER, writable: true }), "writable: true");
  assertThrows(RangeError, () => Reflect.defineProperty(array, "length", {
    value: -1 }), "Reflect.defineProperty");
  assertThrows(TypeError, () => Object.defineProperty(array, "length", {
    value: 2 }), "a valid length is still read-only");
  assertSame(Reflect.defineProperty(array, "length", { value: 2 }), false,
             "Reflect.defineProperty valid length");
  Object.defineProperty(array, "length", { value: { valueOf: () => 3 } });
  assertSame(array.length, 3, "same length");
  assertThrows(TypeError, () => { "use strict"; array.length = 1; },
               "assignment");
  assertThrows(TypeError, () => array.push(4), "push");
}

// A group name accepts \u{...} and surrogate pairs without the u flag.
{
  const sources = [
    "(?<\u{1d453}>x)", "(?<\\u{1d453}>x)", "(?<\\ud835\\udc53>x)",
    "(?<a\u{1d453}>x)", "(?<a\\u{1d453}>x)",
  ];
  const names = ["\u{1d453}", "\u{1d453}", "\u{1d453}", "a\u{1d453}",
                 "a\u{1d453}"];
  for (let i = 0; i < sources.length; i++) {
    for (const flags of ["", "u"]) {
      const groups = new RegExp(sources[i], flags).exec("x").groups;
      assertSame(JSON.stringify(Object.keys(groups)),
                 JSON.stringify([names[i]]), sources[i] + " /" + flags);
    }
  }
  assertSame(new RegExp("(?<\\u{1d453}>x)\\k<\\ud835\\udc53>").exec("xx")[0],
             "xx", "back reference");
  assertSame("x".replace(new RegExp("(?<\\u{1d453}>x)"), "[$<\u{1d453}>]"),
             "[x]", "named replacement");
}

console.log("replace_length_group_name_conformance passed");
