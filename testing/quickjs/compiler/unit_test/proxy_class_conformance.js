// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

// Regression cases for Proxy invariants, private method brands and the own
// 'name' property of class constructors. Every case compares against the
// result required by ECMAScript.

function check(name, actual, expected) {
  const a = JSON.stringify(actual);
  const e = JSON.stringify(expected);
  if (a !== e) throw new Error(`${name}: got ${a}, expected ${e}`);
}

function errorName(f) {
  try {
    f();
  } catch (e) {
    return e.name;
  }
  return "none";
}

function revokedProxy(target) {
  const r = Proxy.revocable(target, {});
  r.revoke();
  return r.proxy;
}

// A revoked proxy is a valid target or handler. Operations that reach it
// throw.
check("revoked target", typeof new Proxy(revokedProxy({}), {}), "object");
check("revoked function target",
      typeof new Proxy(revokedProxy(function () {}), {}), "function");
check("revoked handler", typeof new Proxy({}, revokedProxy({})), "object");
check("revocable with revoked target",
      typeof Proxy.revocable(revokedProxy({}), {}).proxy, "object");
check("revocable with revoked handler",
      typeof Proxy.revocable({}, revokedProxy({})).proxy, "object");
check("get through revoked target",
      errorName(() => new Proxy(revokedProxy({}), {}).x), "TypeError");
check("get through revoked handler",
      errorName(() => new Proxy({}, revokedProxy({})).x), "TypeError");
check("call through revoked target",
      errorName(() => new Proxy(revokedProxy(function () {}), {})()),
      "TypeError");
check("isArray through revoked target",
      errorName(() => Array.isArray(new Proxy(revokedProxy([]), {}))),
      "TypeError");

function writableNonConfigurable() {
  const t = {};
  Object.defineProperty(t, "x",
                        { value: 1, writable: true, configurable: false });
  return t;
}

// [[DefineOwnProperty]]: a trap can't make a writable non-configurable
// property non-writable.
(() => {
  const p = new Proxy(writableNonConfigurable(),
                      { defineProperty: () => true });
  check("defineProperty non-writable",
        errorName(() => Object.defineProperty(
            p, "x", { value: 1, writable: false, configurable: false })),
        "TypeError");
  check("Reflect.defineProperty non-writable",
        errorName(() => Reflect.defineProperty(p, "x", { writable: false })),
        "TypeError");
  check("defineProperty without writable",
        Reflect.defineProperty(p, "x", { value: 2 }), true);
  check("defineProperty writable",
        Reflect.defineProperty(p, "x", { value: 2, writable: true }), true);
  const q = new Proxy({ x: 1 }, { defineProperty: () => true });
  check("defineProperty configurable target",
        Reflect.defineProperty(q, "x", { writable: false }), true);
  const t = writableNonConfigurable();
  const r = new Proxy(t, {
    defineProperty: (target, key, desc) =>
        Reflect.defineProperty(target, key, desc),
  });
  check("defineProperty applied to the target",
        [Reflect.defineProperty(r, "x", { writable: false }),
         Object.getOwnPropertyDescriptor(t, "x").writable],
        [true, false]);
})();

// [[GetOwnProperty]]: a trap can't report a writable non-configurable
// property as non-writable.
(() => {
  function gopd(target, result) {
    const p = new Proxy(target, { getOwnPropertyDescriptor: () => result });
    return Object.getOwnPropertyDescriptor(p, "x");
  }
  check("getOwnPropertyDescriptor non-writable",
        errorName(() => gopd(writableNonConfigurable(),
                             { value: 1, writable: false,
                               configurable: false })),
        "TypeError");
  check("getOwnPropertyDescriptor writable missing",
        errorName(() => gopd(writableNonConfigurable(),
                             { value: 1, configurable: false })),
        "TypeError");
  check("getOwnPropertyDescriptor writable",
        gopd(writableNonConfigurable(),
             { value: 1, writable: true, configurable: false }).writable,
        true);
  const frozen = Object.freeze({ x: 1 });
  check("getOwnPropertyDescriptor both non-writable",
        gopd(frozen, { value: 1, writable: false, enumerable: true,
                       configurable: false }).writable,
        false);
  check("getOwnPropertyDescriptor configurable result",
        gopd({ x: 1 }, { value: 1, writable: false, configurable: true })
            .writable,
        false);
  const getter = function () {};
  const accessor = {};
  Object.defineProperty(accessor, "x", { get: getter });
  check("getOwnPropertyDescriptor accessor",
        typeof gopd(accessor, { get: getter, configurable: false }).get,
        "function");
})();

// [[Delete]]: a trap can't delete a property of a non-extensible target.
(() => {
  function deleteX(target, trap) {
    return Reflect.deleteProperty(new Proxy(target, { deleteProperty: trap }),
                                  "x");
  }
  const sealedTarget = () => Object.preventExtensions({ x: 1 });
  check("delete non-extensible",
        errorName(() => deleteX(sealedTarget(), () => true)), "TypeError");
  check("delete operator non-extensible",
        errorName(() => delete new Proxy(sealedTarget(),
                                         { deleteProperty: () => true }).x),
        "TypeError");
  check("delete absent non-extensible",
        deleteX(Object.preventExtensions({}), () => true), true);
  check("delete really deleted",
        deleteX(sealedTarget(), (t, k) => delete t[k]), true);
  check("delete extensible", deleteX({ x: 1 }, () => true), true);
  check("delete returns false", deleteX(sealedTarget(), () => false), false);
  // The extensibility of a proxy target comes from its isExtensible trap.
  const o = Object.preventExtensions({ x: 1 });
  const inner = new Proxy(o, { isExtensible: () => false });
  check("delete proxy target",
        errorName(() => deleteX(inner, () => true)), "TypeError");
  const throwing = new Proxy({ x: 1 }, {
    isExtensible: () => {
      throw new RangeError();
    },
  });
  check("delete isExtensible throws",
        errorName(() => deleteX(throwing, () => true)), "RangeError");
})();

// A private method, getter or setter can't be added twice to an object that
// a base constructor returns.
(() => {
  class Base {
    constructor(o) {
      return o;
    }
  }
  class Method extends Base {
    #m() {
      return 7;
    }
    static call(o) {
      return o.#m();
    }
  }
  class Getter extends Base {
    get #g() {
      return 1;
    }
  }
  class Setter extends Base {
    set #s(v) {}
  }
  class Field extends Base {
    #f = 1;
  }
  for (const C of [Method, Getter, Setter, Field]) {
    const o = {};
    new C(o);
    check(`twice ${C.name}`, errorName(() => new C(o)), "TypeError");
  }
  const o = {};
  new Method(o);
  check("method of a second class", errorName(() => new Getter(o)), "none");
  check("method still callable", Method.call(o), 7);
  const p = new Proxy({}, {});
  new Method(p);
  check("method on a proxy", Method.call(p), 7);
  check("twice on a proxy", errorName(() => new Method(p)), "TypeError");
})();

// A class constructor defines 'length', then 'name', then 'prototype',
// then its static methods. An anonymous class has the name "".
(() => {
  function keys(c) {
    return Object.getOwnPropertyNames(c);
  }
  function nameDesc(c) {
    const d = Object.getOwnPropertyDescriptor(c, "name");
    return d && [d.value, d.writable, d.enumerable, d.configurable];
  }
  const order = ["length", "name", "prototype"];
  class A {
    static m() {}
  }
  check("named class", keys(A), ["length", "name", "prototype", "m"]);
  check("named class name", nameDesc(A), ["A", false, false, true]);
  check("anonymous class", keys(class {}), order);
  check("anonymous class name", nameDesc(class {}), ["", false, false, true]);
  check("class expression with a name",
        nameDesc((() => {
          const x = class Y {};
          return x;
        })()),
        ["Y", false, false, true]);
  check("static method keys",
        keys(class {
          static [2]() {}
          static b() {}
          static 1() {}
        }),
        ["1", "2", "length", "name", "prototype", "b"]);

  // Anonymous classes named by the context.
  const k = "kk";
  const sym = Symbol("ss");
  const named = {};
  var v = class {};
  named.v = v;
  let l = class {};
  named.l = l;
  let a;
  a = class {};
  named.a = a;
  var paren = (class {});
  named.paren = paren;
  named.prop = { prop: class {} }.prop;
  named.computed = { [k]: class {} }[k];
  named.symbol = { [sym]: class {} }[sym];
  named.field = new (class {
    field = class {};
  })().field;
  named.staticField = (class {
    static staticField = class {};
  }).staticField;
  named.computedField = new (class {
    [k] = class {};
  })()[k];
  named.privateField = new (class {
    #p = class {};
    get() {
      return this.#p;
    }
  })().get();
  named.param = ((param = class {}) => param)();
  const { destructuring = class {} } = {};
  named.destructuring = destructuring;
  named.ext = (() => {
    const ext = class extends Object {};
    return ext;
  })();
  check("contextual names",
        Object.keys(named).map((n) => named[n].name),
        ["v", "l", "a", "paren", "prop", "kk", "[ss]", "field", "staticField",
         "kk", "#p", "param", "destructuring", "ext"]);
  check("contextual name keys",
        Object.keys(named).every((n) => keys(named[n]).join() === order.join()),
        true);
  check("no contextual name",
        [(0, class {}).name, ((c) => c)(class {}).name,
         (() => {
           const o = {};
           o.p = class {};
           return o.p.name;
         })()],
        ["", "", ""]);

  // Static initializers see the name.
  var C1 = class {
    static n = this.name;
  };
  check("static initializer name", C1.n, "C1");
  class C2 {
    static n = this.name;
  }
  check("static initializer name of a named class", C2.n, "C2");

  // A static 'name' element replaces the name.
  check("static name method", typeof class {
    static name() {}
  }.name, "function");
  var S = class {
    static name() {}
  };
  check("anonymous static name method", typeof S.name, "function");
  var E = class {
    static name = "";
  };
  check("static name field", nameDesc(E), ["", true, true, true]);
  var G = class {
    static get name() {
      return "g";
    }
  };
  check("static name getter", [G.name, keys(G)], ["g", order]);
  class L {
    static length() {}
  }
  check("static length method", [typeof L.length, keys(L)],
        ["function", order]);
})();
