// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// The escapes \8 and \9 are allowed only in sloppy mode strings. They are a
// SyntaxError in strict mode strings and in untagged templates, and make the
// cooked string of a tagged template undefined.

function check(source, expected) {
  const actual = (0, eval)(source);
  if (actual !== expected) {
    throw new Error(source + ": expected " + expected + ", got " + actual);
  }
}

function syntaxError(source) {
  try {
    (0, eval)(source);
  } catch (error) {
    if (error instanceof SyntaxError) return;
    throw error;
  }
  throw new Error("Expected SyntaxError for " + source);
}

for (const digit of ["8", "9"]) {
  const escape = "\\" + digit;

  check(`'${escape}'`, digit);
  check(`'a${escape}b'`, "a" + digit + "b");
  check(`(function () { '${escape}'; return 1; })()`, 1);

  syntaxError(`'use strict'; '${escape}'`);
  syntaxError(`'use strict'; 'a${escape}b'`);
  syntaxError(`(function () { '${escape}'; 'use strict'; })`);
  syntaxError(`(class { '${escape}'() {} })`);

  syntaxError("`" + escape + "`");
  syntaxError("`a${1}" + escape + "`");

  check("((strings) => strings[0])`" + escape + "`", undefined);
  check("((strings) => strings.raw[0])`" + escape + "`", escape);
  check("((strings) => strings[1])`a${1}" + escape + "`", undefined);
}

// \0 not followed by a digit is still allowed everywhere.
check("'use strict'; '\\0'", "\0");
check("`\\0`", "\0");
syntaxError("'use strict'; '\\08'");
syntaxError("`\\08`");
