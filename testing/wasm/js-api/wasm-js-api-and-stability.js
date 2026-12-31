// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

load("test/mjsunit.js");
load("test/wasm-module-builder.js");

(function testTableImportDeclaredMaximum() {
  const {Table, Module, Instance, LinkError} = WebAssembly;
  function importing(maximum) {
    const builder = new WasmModuleBuilder();
    builder.addImportedTable("m", "t", 1, maximum);
    return new Module(builder.toBuffer());
  }
  const bounded = importing(100000);
  const unbounded = importing();
  const descriptor = {element: "anyfunc", initial: 1};
  const exact = new Table({...descriptor, maximum: 100000});
  new Instance(bounded, {m: {t: exact}});
  for (const t of [new Table({...descriptor, maximum: 2 ** 31}),
                   new Table(descriptor)]) {
    assertThrows(() => new Instance(bounded, {m: {t}}), LinkError);
    new Instance(unbounded, {m: {t}});
    assertThrows(() => t.grow(100000), RangeError);
    assertEquals(1, t.length);
  }
})();
