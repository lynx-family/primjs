# Object Model Integration (LepusRef)

PrimJS lets JavaScript use objects owned by an embedding host without copying
them into the JS heap. In Lynx, the main thread runtime keeps page data and
element handles as ref-counted C++ objects; PrimJS exposes them to JS as a
dedicated value type, *LepusRef*, and forwards operations on them to the host
through callbacks. This document describes that mechanism for engine
contributors and for anyone embedding PrimJS.

Lynx application developers do not use this API directly. For how it shows up
at the application level, see
[Main Thread Runtime](https://lynxjs.org/guide/scripting-runtime/main-thread-runtime.html#primjs).

## Why

Without LepusRef, passing a host array or dictionary to JS means building an
equivalent JS object: the cost grows with the size of the data and the data
then exists twice. With LepusRef:

- Wrapping costs one small allocation, whatever the size of the payload.
- Nested values are wrapped only when they are read.
- JS reads and writes go to the host object, so there is one copy of the data.
- A full JS object is built only when an operation needs one (see
  [Lazy conversion](#lazy-conversion)).

The feature is compiled in with `ENABLE_LEPUSNG`. GN builds enable it by
default (`use_lepusng = true` in `config.gni`), as do the podspec, Android and
HarmonyOS builds; the CMake option `ENABLE_LEPUSNG` defaults to `OFF`.

## The LepusRef value

A LepusRef is a `LEPUSValue` with tag `LEPUS_TAG_LEPUS_REF` that points to:

```c
typedef struct LEPUSLepusRef {
  LEPUSRefCountHeader header;
  int tag;               // host-defined type tag
  void *p;               // host object
  LEPUSValue lepus_val;  // cached JS object, LEPUS_UNDEFINED until converted
} LEPUSLepusRef;
```

| API | Purpose |
| --- | --- |
| `LEPUS_NewLepusWrap(ctx, p, tag)` | Create a wrapper. The wrapper takes over one host reference, which the host must acquire beforehand. If allocation fails, it returns `LEPUS_UNDEFINED` and the reference stays with the caller. |
| `LEPUS_IsLepusRef(v)` | Test whether `v` is a LepusRef. |
| `LEPUS_GetLepusRefTag(v)` / `LEPUS_GetLepusRefPoint(v)` | Read the host tag and pointer. |
| `RegisterLepusType(rt, array_tag, table_tag)` | Tell the engine which host tags behave as arrays and as plain objects. |

The engine knows nothing about the host object itself. The `tag` decides how
the value behaves in JS:

- The array tag: `typeof` is `"object"`, `Array.isArray()` is `true`, and
  missing properties are looked up on `Array.prototype`.
- The table tag: `typeof` is `"object"`, and missing properties are looked up
  on `Object.prototype`.
- Any other tag: an opaque handle. `typeof` is `"unknown"`. It is meant to be
  passed back to host functions, such as the Element PAPI in Lynx.

Wrappers have no prototype of their own, so `ref instanceof Array` is `false`.
Use `Array.isArray()` instead.

## Registering the host callbacks

A runtime needs three registrations, all done before the first wrapper is
created. The engine calls most callbacks without checking for null.

```c
RegisterPrimJSCallbacks(rt, funcs, count);   // positional table, see below
LEPUSContext *ctx = LEPUS_NewContext(rt);
RegisterLepusRefCallbacks(rt, &callbacks);   // LEPUSLepusRefCallbacks
RegisterLepusType(rt, kArrayTag, kTableTag);
```

`LEPUSLepusRefCallbacks` (struct):

| Callback | Called for | Contract |
| --- | --- | --- |
| `get_property(ctx, obj, atom, idx)` | Property reads | `idx >= 0` for integer keys, otherwise `-1`. Return a new value, or `LEPUS_UNINITIALIZED` if the property is not an own property; the engine then looks it up on the prototype. |
| `set_property(ctx, obj, prop, idx, val)` | Property writes | `prop` is the key as a string, `LEPUS_UNDEFINED` for integer keys. `val` is borrowed. Return `LEPUS_UNDEFINED` once the write is handled, `LEPUS_EXCEPTION` to throw, or a JS object for the engine to perform the write on instead. The engine does not free a returned object. |
| `get_length(ctx, obj)` | `length` in iteration and built-ins | Return the element count. |
| `convert_to_object(ctx, obj)` | [Lazy conversion](#lazy-conversion) | Return a new JS object holding the same data. |
| `free_value(rt, obj)` | Wrapper release | Release the host reference. See [Memory management](#memory-management). |
| `lepus_ref_equal(a, b)` | `LEPUS_DeepEqual` | Structural comparison of two wrappers. |
| `lepus_ref_tostring(ctx, obj)` | `String(ref)`, template literals | Return a JS string. |
| `ref_counted_obj_visitor(rt, p, trace_tool, tag, mark)` | Tracing GC marking | Call `mark` on every JS value the host object holds. Runs on GC threads; see [Memory management](#memory-management). |
| `free_str_cache(old_cache, new_cache)` | `LEPUS_SetStringCache` | Release `old_cache` and retain `new_cache`, either of which may be null. |

`RegisterPrimJSCallbacks` takes an array of function pointers. Its positions
are fixed; entries past `count` are set to null:

| # | Entry | Called for |
| --- | --- | --- |
| 0 | `print_by_alog(msg)` | Optional log sink |
| 1 | `js_has_property(ctx, obj, atom, idx)` | `in`, `hasOwnProperty`; return 1, 0, or -1 on exception |
| 2 | `js_delete_property(ctx, obj, atom, idx)` | `delete` |
| 3 | `js_get_own_property_names(ctx, obj, &count, &tab, flags)` | Object spread, `Object.assign`. Allocate `tab` with `lepus_mallocz(ctx, ..., ALLOC_TAG_LEPUSPropertyEnum)`; the engine frees it and its atoms. |
| 4 | `js_deep_equal_callback` | Reserved, not called |
| 5 | `jsarray_push(ctx, arr, argc, argv, unshift)` | `push` / `unshift`; return the new length |
| 6 | `jsarray_pop(ctx, arr, shift)` | `pop` / `shift`; return the removed element |
| 7 | `jsarray_find` | Reserved, not called |
| 8 | `jsarray_reverse` | Reserved, not called |
| 9 | `jsarray_slice(ctx, arr, start, count, item_count, items, splice)` | `slice` / `splice`; return a new JS array. When `splice` is set, the host also removes `count` elements at `start` and inserts `items`. |

## What runs on the host object

The table below was observed with a minimal host that implements every
callback above. "Host" means the operation runs through callbacks with no
conversion; "Converts" means it runs on the [converted copy](#lazy-conversion).

| JS operation | Array tag | Table tag |
| --- | --- | --- |
| `ref[i]`, `ref.key`, `ref.length` | Host | Host |
| `ref.key = v`, `ref[i] = v` | Host | Host |
| `in`, `hasOwnProperty` | Host | Host |
| `delete ref.key` | Host | Host |
| `push`, `pop`, `shift`, `unshift`, `slice`, `splice` | Host | — |
| `map`, `forEach`, `filter` | Host | — |
| `for...of`, spread `[...ref]` | Host | — |
| `{...ref}`, `Object.assign({}, ref)` | — | Host |
| `JSON.stringify(ref)` | Host | Converts |
| `String(ref)`, template literals | Host | Host |
| `===`, `==` | Host pointer identity | Host pointer identity |
| `Map` / `Set` keys | Host pointer identity | Host pointer identity |
| `indexOf`, `join`, `sort`, `reverse` | Converts | — |
| `Object.keys`, `for...in`, `Object.defineProperty`, `toString()` | — | Converts |
| `WeakMap` / `WeakSet` keys | Converts | Converts |

Equality compares host pointers, not wrappers. Wrapping the same host object
twice yields two wrappers that are `===`, and either one finds the same `Map`
entry.

## Lazy conversion

When an operation needs a real JS object, the engine calls
`convert_to_object` and caches the result in the wrapper's `lepus_val`.
Later conversions of the same wrapper reuse the cache.

The copy is a snapshot. Reads through the wrapper still go to the host, and
only writes made through `set_property` are mirrored into the copy; other
changes to the host object do not reach it. In the other direction, an
operation that runs on the copy changes only the copy:

```js
const a = hostArray;  // host data [3, 1, 2]
const sorted = a.sort();
sorted[0];            // 1, the sorted copy
a[0];                 // 3, the host object is unchanged
```

The same applies to `reverse` and `Object.defineProperty`. If the result must
be visible through the wrapper, use operations from the "Host" rows above, or
assign the results back by index.

## Memory management

**Reference counting.** A wrapper is ref-counted like other `LEPUSValue`s.
When its count reaches zero, the engine releases the cached `lepus_val` and
then calls `free_value`.

**Tracing GC.** A wrapper is a GC heap object with a finalizer, which calls
`free_value`. During marking, the collector traces `lepus_val` and calls
`ref_counted_obj_visitor` with the wrapper's tag, so the host can mark JS
values its object keeps alive. The visitor runs on GC threads, concurrently
with the JS thread during concurrent marking, so it should only read the host
object and call `mark`. Live wrappers whose tag is `19`, which matches Lynx's
`Value_RefCounted`, are visited again during the finalizer phase. Because host
memory held by unreachable wrappers is invisible to the GC heuristics, the
engine runs a full GC after every 20,000 wrappers created.

Host callbacks that build JS values in GC mode must keep intermediate values
reachable, for example with `HandleScope`, because C++ locals are not GC roots.

**Rules for `free_value`.**

- Clear `pref->p` before releasing the payload. Releasing it can re-enter the
  engine and free the wrapper.
- Do nothing when `pref->p` is already null. In reference-counting mode,
  `LEPUS_FreeRuntime` can call `free_value` early to break cycles that pass
  through host objects, and calls it again when the wrapper is released.

## Strings

`LEPUS_SetStringCache(ctx, str, p)` attaches a host string to a JS string, so
converting the same string back to the host does not copy it again.
`LEPUS_GetStringCache` reads it back. The engine calls `free_str_cache` when it
replaces or drops the attachment.

## Notes for engine contributors

- The reference-counting and tracing GC paths are implemented separately in
  `src/interpreter/quickjs/source/quickjs.cc` and `quickjs_gc.cc`. A change to
  LepusRef dispatch must be made in both files.
- The template interpreter has one LepusRef fast path: `===` and `!==`
  compare `LEPUSLepusRef::p` directly. Other operations take the runtime path.
  Because the offset of `p` and the tag encoding are compiled into the
  pre-generated `embedded.S`, changing `LEPUSLepusRef` or `LEPUS_TAG_LEPUS_REF`
  requires
  [regenerating the bytecode handlers](./regenerate_bytecode_handlers.md).

## Reference implementation

Lynx implements this interface in
[`core/runtime/lepusng`](https://github.com/lynx-family/lynx/tree/develop/core/runtime/lepusng):

- `quick_context.cc`: registration (`QuickContext::GetLepusRefCall`,
  `SetFuncsAndRegisterPrimJSCallbacks`) and the `LEPUSLepusRefCallbacks`
  implementations.
- `qjs_callback.cc`: the functions behind the `RegisterPrimJSCallbacks`
  table.
- `jsvalue_helper.h`: `LEPUSValueHelper::CreateLepusRef`, which takes a host
  reference and calls `LEPUS_NewLepusWrap`.

A sketch of the core callbacks for an array type (helper names are illustrative):

```cpp
LEPUSValue Wrap(LEPUSContext *ctx, HostArray *a) {
  a->AddRef();                                  // owned by the wrapper
  LEPUSValue v = LEPUS_NewLepusWrap(ctx, a, kArrayTag);
  if (!LEPUS_IsLepusRef(v)) a->Release();       // allocation failed
  return v;
}

LEPUSValue GetProperty(LEPUSContext *ctx, LEPUSValue obj, JSAtom prop, int idx) {
  auto *a = static_cast<HostArray *>(LEPUS_GetLepusRefPoint(obj));
  if (idx >= 0) {
    return idx < a->size() ? a->ToJS(ctx, idx) : LEPUS_UNDEFINED;
  }
  if (IsLengthAtom(ctx, prop)) return LEPUS_NewInt32(ctx, a->size());
  return LEPUS_UNINITIALIZED;                   // fall back to Array.prototype
}

LEPUSValue FreeValue(LEPUSRuntime *, LEPUSValue obj) {
  auto *ref = static_cast<LEPUSLepusRef *>(LEPUS_VALUE_GET_PTR(obj));
  auto *a = static_cast<HostArray *>(ref->p);
  ref->p = nullptr;                             // before release, see above
  if (a) a->Release();
  return LEPUS_UNDEFINED;
}
```
