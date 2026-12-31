// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_QJS_QJS_WASM_EXT_API_H_
#define SRC_WASM_QJS_QJS_WASM_EXT_API_H_

#include <pthread.h>

#include <cstddef>
#include <cstdint>

#include "common/js_type.h"
#include "common/wasm_store_owner.h"
#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "quickjs/include/quickjs.h"
#ifdef __cplusplus
}
#endif

namespace primjs::qjs {

class QJSEnv;

constexpr const char* const kPrivateWasmRootProp = "__WASM_PRIVATE__";

#ifndef countof
#define countof(x) (sizeof(x) / sizeof((x)[0]))
#endif

enum class WasmQJSClass : uint8_t {
  kWebAssembly = 0,
  kModule = 1,
  kInstance = 2,
  kMemory = 3,
  kTable = 4,
  kFunction = 5,
  kKeepNode = 6,
  kErrorConstructor = 7,
  kModuleConstructor = 8,
  kCount = 9,
};

// Hidden, so that uses in other units skip the GOT.
#pragma GCC visibility push(hidden)
extern LEPUSClassID
    g_wasm_qjs_class_ids[static_cast<size_t>(WasmQJSClass::kCount)];
#pragma GCC visibility pop
void EnsureWasmQJSClassIds();

// Returns argument `index`, or undefined past `argc`. The engine pads `argv`
// to a function's declared length, but native callers may pass fewer
// arguments, down to `argc == 0` with `argv == nullptr`.
inline LEPUSValueConst ArgumentAt(int argc, LEPUSValueConst* argv, int index) {
  return index < argc ? argv[index] : LEPUS_UNDEFINED;
}

inline LEPUSClassID GetWasmClassId(WasmQJSClass kind) {
  return g_wasm_qjs_class_ids[static_cast<size_t>(kind)];
}

void WasmWrapperFinalizer(LEPUSRuntime* rt, LEPUSValue obj);
void WasmWrapperGCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                       LEPUS_MarkFunc* mark_func, uint64_t trace_tool);

// Reports reads of properties that neither the namespace or `Module` object nor
// its prototype chain has. It leaves every other operation to the engine, so
// such a property still reads as undefined and feature detection keeps working.
#pragma GCC visibility push(hidden)
extern LEPUSClassExoticMethods g_unsupported_api_exotic;
#pragma GCC visibility pop

bool JSSafeNewClass(LEPUSContext* ctx, WasmQJSClass kind,
                    const LEPUSClassDef* class_def);

// `class_name` is the full name, starting with "WebAssembly.".
// Without a `ctor_fn`, the constructor is an object of class
// kModuleConstructor, and `static_funcs` has to provide `length` and `name`.
bool RegisterWasmClass(LEPUSContext* ctx, LEPUSValueConst wasm_root,
                       WasmQJSClass kind, const char* class_name,
                       LEPUSCFunction* ctor_fn,
                       const LEPUSCFunctionListEntry* proto_funcs = nullptr,
                       size_t proto_func_count = 0,
                       const LEPUSCFunctionListEntry* static_funcs = nullptr,
                       size_t static_func_count = 0,
                       LEPUSClassGCMark* gc_mark = WasmWrapperGCMark);

// Throws the TypeError for a namespace whose context has been released.
LEPUSValue ThrowInactive(LEPUSContext* ctx, const char* code);

QJSEnv* ActiveEnv(LEPUSValueConst wasm_root);

// Resolves the live QJSEnv behind `wasm_root`, or throws TypeError and returns
// nullptr. Argument coercion can run user code that releases the context, so
// callers resolve the env after coercing and right before using the store.
QJSEnv* RequireActiveEnv(LEPUSContext* ctx, LEPUSValueConst wasm_root,
                         const char* code);

// `ctx` is the caller's context, which can differ from the one the called
// function belongs to. Use it for cleanup, property reads and calls. Allocate
// promises, results, wrappers and binding errors in the active registration's
// realm (`env->js_ctx()`). Resolve the env again after running user code.

// Allocates a wrapper object of `kind` after verifying `env->wasm_root()`.
LEPUSValue NewWasmWrapperObject(LEPUSContext* ctx, QJSEnv* env,
                                WasmQJSClass kind, const char* code);

// Setup and error paths only, so these stay out of line.
void FreeValueIfRC(LEPUSContext* ctx, LEPUSValue v);
// Accepts nullptr.
void FreeCStringIfRC(LEPUSContext* ctx, const char* text);
LEPUSValue DupValueIfRC(LEPUSContext* ctx, LEPUSValueConst v);
// Defines an own property without taking ownership of `value`.
bool DefineValue(LEPUSContext* ctx, LEPUSValueConst object, const char* name,
                 LEPUSValueConst value, int flags);

// The part of ScopedValue and ValueScope that does not depend on their size.
class ValueScopeBase {
 public:
  ValueScopeBase(const ValueScopeBase&) = delete;
  ValueScopeBase& operator=(const ValueScopeBase&) = delete;

  // Replaces `values[index]`, releasing the old one, and returns `value`.
  LEPUSValueConst Set(int index, LEPUSValue value);
  // Set() to `object[property]`.
  LEPUSValueConst Get(int index, LEPUSValueConst object, const char* property);

 protected:
  ValueScopeBase(LEPUSContext* ctx, LEPUSValue* values, int count);
  ~ValueScopeBase();

 private:
  LEPUSContext* ctx_;
  LEPUSValue* values_;
  int count_;
  HandleScope scope_;
};

template <size_t N>
struct ValueArray {
  LEPUSValue v[N];
};

// Owns `N` JS values for a C++ scope: GC handles under tracing GC, references
// under RC. They start out undefined, and may be assigned directly until they
// hold a reference. Pass them as borrowed; use DupValueIfRC() where a callee
// takes ownership, so the value stays rooted while the callee allocates.
template <size_t N>
struct ValueScope : ValueArray<N>, ValueScopeBase {
  FORCE_INLINE explicit ValueScope(LEPUSContext* ctx)
      : ValueScopeBase(ctx, this->v, N) {}

  // Hands `v[index]` over to the caller.
  LEPUSValue Take(size_t index) {
    LEPUSValue value = this->v[index];
    this->v[index] = LEPUS_UNDEFINED;
    return value;
  }
};

struct ValueHolder {
  LEPUSValue value;
};

// Owns the value of `object[property]`.
struct ScopedValue : ValueHolder, private ValueScopeBase {
  ScopedValue(LEPUSContext* ctx, LEPUSValueConst object, const char* property);

  bool IsException() const { return LEPUS_IsException(value); }
};

// Registers the internal classes, captures the DataView getters in `env`, and
// adds the error constructors to it and to `wasm_root`.
bool RegisterWasmIntrinsics(LEPUSContext* ctx, QJSEnv* env,
                            LEPUSValueConst wasm_root);

LEPUSValue NewQJSKeepNodeObject(LEPUSContext* ctx);
bool QJSKeepNodeAddItem(LEPUSContext* ctx, LEPUSValue node_obj,
                        LEPUSValueConst item);
bool QJSKeepNodeLink(LEPUSContext* ctx, LEPUSValue src_node,
                     LEPUSValue dst_node, bool symmetric);

// Shared base for native opaque payloads that keep `wasm_root` reachable and
// participate in deterministic context-exit store reclamation.
class QJSWasmWrapperBase {
 public:
  using LifecycleFn = void (*)(QJSWasmWrapperBase* self, LEPUSRuntime* rt,
                               bool destroy_self);

  QJSWasmWrapperBase(LEPUSRuntime* rt, LEPUSValue wasm_root,
                     wasm::WasmStoreOwner* store_owner,
                     LifecycleFn lifecycle_fn);
  ~QJSWasmWrapperBase();

  void UnlinkAndDetach(LEPUSRuntime* rt = nullptr);
  void DetachNative(LEPUSRuntime* rt);
  void DestroySelf(LEPUSRuntime* rt);
  void ReleaseRoot(LEPUSRuntime* rt);
  void MarkRoot(LEPUSRuntime* rt, LEPUS_MarkFunc* mark_func,
                uint64_t trace_tool) const;

  bool HasKeepNode() const;
  LEPUSValue keep_node() const;
  bool EnsureKeepNode(LEPUSContext* ctx);
  void BindKeepNode(LEPUSContext* ctx, LEPUSValueConst node_obj);
  bool AddKeepItem(LEPUSContext* ctx, LEPUSValueConst item);
  bool LinkKeepNodeTo(LEPUSContext* ctx, QJSWasmWrapperBase& target,
                      bool symmetric);

  LEPUSValue wasm_root() const { return wasm_root_; }
  wasm::WasmStoreOwner* store_owner() const { return store_owner_; }

 private:
  static void SharedDetachOnExit(wasm::WasmTrackedHandle* handle,
                                 void* exit_ctx);

  wasm::WasmTrackedHandle tracked_;
  wasm::WasmStoreOwner* store_owner_ = nullptr;
  LifecycleFn lifecycle_fn_ = nullptr;
  bool native_detached_ = false;
  mutable pthread_mutex_t keep_mutex_ = PTHREAD_MUTEX_INITIALIZER;
  LEPUSValue wasm_root_ = LEPUS_UNDEFINED;
  LEPUSValue keep_node_ = LEPUS_UNDEFINED;
};

// WebIDL `[EnforceRange] unsigned long`. Runs user conversion code at most
// once and leaves whatever it throws pending.
bool JSValueToUint32(LEPUSContext* ctx, LEPUSValueConst value, const char* code,
                     uint32_t* out);

// Reads `initial` and `maximum` of a Memory/Table descriptor to `limits`, whose
// `max` stays as it is without a `maximum`. Runs user code.
bool ReadLimits(LEPUSContext* ctx, LEPUSValueConst descriptor, const char* code,
                wasm_limits_t* limits, bool* has_maximum);

// The WebAssembly error types need the `env` whose constructors to use. Up to
// `detail_size` bytes of `detail` follow `msg`. The shorter overload keeps its
// many call sites small.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold))
#endif
LEPUSValue
ThrowIfException(LEPUSContext* ctx, ErrorTypes err, const char* code,
                 const char* msg, const QJSEnv* env, const char* detail = "",
                 int detail_size = 0);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold))
#endif
LEPUSValue
ThrowIfException(LEPUSContext* ctx, ErrorTypes err, const char* code,
                 const char* msg);

}  // namespace primjs::qjs

#endif  // SRC_WASM_QJS_QJS_WASM_EXT_API_H_
