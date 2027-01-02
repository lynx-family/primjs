# WebAssembly Support

PrimJS provides WebAssembly support by binding JavaScript engines directly to
the standard WebAssembly C API (`wasm.h`).

The implementation focuses on a lean, production-focused JS-to-Wasm binding
covering module loading, instantiation, function/memory/table interop, and
deterministic resource reclamation when a JavaScript context exits.

## Architecture

```
┌─────────────────────────────────────────────────────────┐
│                    WebAssembly API                       │
│         (Module, Instance, Memory, Table, ...)          │
└─────────────────────────────────────────────────────────┘
                           │
┌──────────────────────────┴──────────────────────────────┐
│                 Direct wasm.h Bindings                   │
│            (qjs/ for QuickJS, jsc/ for JSC)             │
└──────────────────────────┬──────────────────────────────┘
                           │
┌──────────────────────────┴──────────────────────────────┐
│             WasmStoreOwner + C API Dispatch             │
│   (wasm_store_owner.h, wasm_c_api_dispatch.{h,cc})      │
└──────────────────────────┬──────────────────────────────┘
                           │
┌──────────────────────────┴──────────────────────────────┐
│                Prism / wasm.h Runtime                   │
└─────────────────────────────────────────────────────────┘
```

### Key Components

| Component | Location | Description |
|-----------|----------|-------------|
| `WasmStoreOwner` | `common/wasm_store_owner.h` | Owns the `wasm_engine_t` / `wasm_store_t` and tracks live handles for unified context-exit cleanup |
| `wasm_c_api_dispatch` | `common/wasm_c_api_dispatch.{h,cc}` | Direct or dynamically bound `wasm.h` C API table |
| `QJSWasm*` | `qjs/` | QuickJS WebAssembly bindings (RC and Tracing GC) |
| `JSCWasm*` | `jsc/` | JavaScriptCore WebAssembly bindings (iOS/macOS) |
| `prism_dummy.cc` | `prism/prism_dummy.cc` | Linkable `wasm_c_api.h` stub when Prism is not linked |

## Supported Features

### Available Today

- Binary and base64 module construction via `WebAssembly.Module` (`{encode: "base64"}` and `WebAssembly.Module.supportBase64`)
- Module instantiation via `WebAssembly.Instance`
- Static helpers `WebAssembly.validate`, `WebAssembly.compile`, and `WebAssembly.instantiate`, accepting the same inputs as `WebAssembly.Module`
- `WebAssembly.CompileError`, `WebAssembly.LinkError`, and `WebAssembly.RuntimeError` as native `Error` subclasses
- Calling exported Wasm functions from JavaScript (including `i64` BigInt and multi-value returns)
- Interoperability with `WebAssembly.Memory` and `WebAssembly.Table` (`funcref`/`anyfunc`)
- Function, memory, table, and immutable numeric (`i32`, `i64`, `f32`, `f64`) global imports during instantiation, plus `{value}` snapshots for exported globals
- Deterministic reclamation of Wasm stores, instances, modules, and linear memory buffers on context exit

> Note: `WebAssembly.Global` / `WebAssembly.Function` constructors, `WebAssembly.Module.{imports,exports,customSections}`, and the streaming APIs (`WebAssembly.compileStreaming` and `WebAssembly.instantiateStreaming`) are intentionally omitted to keep the built-in JS binding minimal.

Reading a `WebAssembly.*` or `WebAssembly.Module.*` property that is not implemented returns `undefined`, so feature detection such as `typeof WebAssembly.instantiateStreaming` and `'Global' in WebAssembly` keeps working. The first read of each name also logs `[WebAssembly] Unsupported API: WebAssembly.Global is not supported by this runtime.` to the native error log (in builds that enable it) and to `console.warn`, or `console.error` when there is no `warn`. A namespace reports at most 16 names.

### Input Sources

Every API that takes module bytes accepts an `ArrayBuffer`, a `SharedArrayBuffer`, any typed array, or a `DataView`; views contribute exactly the range they cover. A string is accepted when the options object says `{encode: "base64"}`. The options object is the second argument of `new WebAssembly.Module`, `validate`, and `compile`, and the third argument of `instantiate`, after the import object. A detached buffer reads as empty bytes.

### Promise Settlement

`WebAssembly.compile` and `WebAssembly.instantiate` never throw synchronously, but they do their work before returning: compilation, instantiation, and the start function run on the calling thread, and the returned `Promise` is already settled. Its reactions are ordinary JavaScript microtasks, so an embedder only has to drain the job queue (`LEPUS_ExecutePendingJob` in QuickJS; JavaScriptCore drains it by itself) and needs no timer, event loop, or helper thread. Compile large modules where a pause is acceptable.

While the registration is active, static methods create promises, result
objects, and binding errors in their own realm, even when called from another
context.

### Memory Buffers and Limits

After a Wasm `memory.grow` increases the page count, existing views remain
valid until the next read of `memory.buffer`. That read refreshes the cached
buffer and, on QuickJS, detaches the old one. JavaScriptCore releases the
binding's reference to the old buffer. On both engines, read the property
again and recreate views before accessing the new pages.

QuickJS limits JavaScript-created memories to 32,767 pages so the byte length
fits in a signed 32-bit `ArrayBuffer` length. A declared `maximum` of up to
65,536 pages still participates in import matching. Creating a larger initial
memory or growing past the allocation limit from JavaScript throws `RangeError`.

### Table Limits

A JavaScript-created table can declare a `maximum` above 100000. Import
matching uses that declaration, so a table with `maximum: 2 ** 31` or no
`maximum` cannot satisfy an import capped at 100000. The runtime still limits
allocation and growth to 100000 entries. Growing past this limit throws a
`RangeError` and leaves `length` unchanged.

### Errors

| Error | Raised for |
|-------|------------|
| `WebAssembly.CompileError` | Bytes that are not a valid module for the enabled feature set |
| `WebAssembly.LinkError` | An import of the wrong kind, type, limits, or context |
| `WebAssembly.RuntimeError` | Traps, including those raised by a start function or an active segment during instantiation |
| `TypeError` | Arguments of the wrong type, such as a missing import object or an out-of-range integer |
| `RangeError` | Sizes beyond the supported limits, a failed `grow()`, or a table index out of bounds |

A value thrown by JavaScript code that runs along the way (an import getter, an imported function, or `valueOf()`) reaches the caller unchanged.

### API Coverage

| API | Coverage | Notes |
|-----|----------|-------|
| **WebAssembly.Module** | Basic support | Supports constructor-based creation from binary or base64 inputs (`supportBase64`) |
| **WebAssembly.Instance** | Basic support | Supports instantiation with function, memory, table, and immutable numeric global imports; exported globals expose `{value}`. `exports` is a frozen object |
| **WebAssembly.validate** | Full support | Returns a `boolean` for any supported input source |
| **WebAssembly.compile** | Full support | Resolves to a `WebAssembly.Module` |
| **WebAssembly.instantiate** | Full support | Resolves to `{module, instance}` for bytes and to a `WebAssembly.Instance` for a `WebAssembly.Module` |
| **WebAssembly.Memory** | Basic support | Supports `buffer` and `grow()`. Without a `maximum`, it does not satisfy an import that declares one |
| **WebAssembly.Table** | Partial support | Supports `funcref`/`anyfunc` table `get`, `set`, `grow`, and `length`. Import limits are matched as for `Memory`. When a long-lived `Table` is imported across multiple instantiations, each instance's JS import closures remain retained until that `Table` (or the context) is released |
| **Exported Functions** | Basic support | Exported Wasm functions are callable from JS with `i32`, `i64` (`BigInt`), `f32`, `f64`, and multi-value returns |

## Building and Running

### Build qjs-cli

```bash
sh tools/qjs-cli/build.sh
```

The executable will be at `out/default/qjs-cli`.

### Usage Example

Create a JavaScript file `test_wasm.js`:

```javascript
const wasmBytes = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d,
  0x01, 0x00, 0x00, 0x00,
  0x01, 0x07, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
  0x03, 0x02, 0x01, 0x00,
  0x07, 0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00,
  0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b
]);

const module = new WebAssembly.Module(wasmBytes);
const instance = new WebAssembly.Instance(module);

console.log(instance.exports.add(1, 2));  // Returns 3
```

Run with `qjs-cli` (when linked with a `wasm.h` engine):

```bash
./out/default/qjs-cli test_wasm.js
```

## Testing

Use the dedicated test script:

```bash
sh testing/wasm/wasm_run.sh
```

Test categories:
- `basic-tests/` - Core functionality tests
- `js-api/` - JavaScript API conformance tests
