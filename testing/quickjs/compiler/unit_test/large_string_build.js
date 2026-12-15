// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Strings of 64 Ki characters or more whose length is known up front are
// written in place; each must hold exactly the characters asked for.

const n = 70000;

function check(name, actual, length, charAt) {
  if (actual.length !== length) {
    throw new Error(`${name}: length ${actual.length}, expected ${length}`);
  }
  for (let i = 0; i < length; i++) {
    if (actual.charCodeAt(i) !== charAt(i)) throw new Error(`${name}: at ${i}`);
  }
}

check('repeat one char', 'x'.repeat(n), n, () => 0x78);
check('repeat wide', '中a'.repeat(n), 2 * n, i => (i % 2 ? 0x61 : 0x4e2d));

const holes = Array.from({ length: n }, (_, i) => (i % 2 ? null : 'ab'));
check('join with null', holes.join(','), 2 * n - 1, i => 'ab,,'.charCodeAt(i % 4));
check('join wide separator', Array(n).fill('a').join('中'), 2 * n - 1,
      i => (i % 2 ? 0x4e2d : 0x61));
const digits = Array.from({ length: n }, (_, i) => i % 10);
check('join numbers', digits.join(''), n, i => 0x30 + (i % 10));

let rope = '';
for (let i = 0; i < n; i++) rope += i % 2 ? '中' : 'a';
rope.indexOf('q');
check('flatten deep rope', rope, n, i => (i % 2 ? 0x4e2d : 0x61));
const halves = 'a'.repeat(n) + '中'.repeat(n);
halves.indexOf('q');
check('flatten halves', halves, 2 * n, i => (i < n ? 0x61 : 0x4e2d));
