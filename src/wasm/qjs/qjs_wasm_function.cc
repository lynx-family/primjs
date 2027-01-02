// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_wasm_function.h"

#include <array>
#include <cstdlib>

#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"

namespace primjs::qjs {

QJSWasmCall::QJSWasmCall(LEPUSContext* ctx, QJSEnv* env)
    : ctx_(ctx), owner_(env->store_owner()), previous_(env->current_call_) {
  wasm::WasmStoreOwner::Retain(owner_);
  env->current_call_ = this;
}

QJSWasmCall::~QJSWasmCall() {
  if (auto* env = owner_->active_qjs_env()) env->current_call_ = previous_;
  wasm::WasmStoreOwner::Release(owner_);
}

WASM_NOINLINE WASM_MINSIZE_HOT QJSEnv* QJSWasmCall::Resume(
    const char* code) const {
  QJSEnv* env = owner_->active_qjs_env();
  if (env && env->IsActive()) return env;
  if (!pending_) ThrowInactive(ctx_, code);
  return nullptr;
}

namespace {
constexpr size_t kInlineWasmValues = 16;
constexpr size_t kInlineJSArgs = 8;
constexpr const char* kCallCode = "Call WebAssembly Function";

struct QJSImportBridgeEnv {
  wasm::WasmStoreOwner* store_owner = nullptr;
  LEPUSValue js_fn = LEPUS_UNDEFINED;
  wasm_valkind_t single_result_kind = WASM_FUNCREF;
};

WASM_MINSIZE void FinalizeImportBridgeEnv(void* raw) {
  delete static_cast<QJSImportBridgeEnv*>(raw);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold, noinline))
#endif
wasm_trap_t*
CaptureCurrentJSExceptionTrap(QJSEnv* env, LEPUSContext* ctx) {
  env->StashWasmException(LEPUS_GetException(ctx));
  return wasm::NewJsExceptionTrap(env->wasm_store());
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((minsize, noinline))
#else
WASM_MINSIZE
#endif
LEPUSValue
BuildMultiValueArray(LEPUSContext* ctx, const wasm_val_t* results,
                     size_t result_count) {
  ValueScope<2> scope(ctx);
  auto& arr = scope.v[0];
  auto& elem = scope.v[1];
  arr = LEPUS_NewArray(ctx);
  if (LEPUS_IsException(arr)) return LEPUS_EXCEPTION;
  for (size_t i = 0; i < result_count; ++i) {
    elem = QJSEnv::FromWasmValueSlow(ctx, results[i]);
    if (LEPUS_IsException(elem)) return LEPUS_EXCEPTION;
    int rc = LEPUS_DefinePropertyValueUint32(ctx, arr, static_cast<uint32_t>(i),
                                             elem, LEPUS_PROP_C_W_E);
    elem = LEPUS_UNDEFINED;
    if (rc < 0) return LEPUS_EXCEPTION;
  }
  return scope.Take(0);
}

// Share the out-of-line conversions here so only the JS-to-Wasm fast path
// inlines numeric conversions in both directions.
WASM_MINSIZE_HOT wasm_trap_t* InvokeQJSImportBridge(void* raw_env,
                                                    const wasm_val_vec_t* args,
                                                    wasm_val_vec_t* results) {
  auto* bridge = static_cast<QJSImportBridgeEnv*>(raw_env);
  auto* owner = bridge->store_owner;
  QJSEnv* env = owner->active_qjs_env();
  if (wasm_unlikely(!env || !env->IsActive())) {
    return wasm::NewJsExceptionTrap(owner->store());
  }
  QJSWasmCall* call = env->current_call();
  LEPUSContext* ctx = call->context();
  LEPUSRuntime* rt = env->js_rt();
  const size_t argc = args ? args->size : 0;
  const bool gc_mode = LEPUS_IsGCModeRT(rt);

  std::array<LEPUSValue, kInlineJSArgs> inline_args;
  struct HeapArgsGuard {
    LEPUSValue* ptr = nullptr;
    ~HeapArgsGuard() { std::free(ptr); }
  } heap_guard;
  LEPUSValue* js_args = inline_args.data();
  if (wasm_unlikely(argc > kInlineJSArgs)) {
    heap_guard.ptr =
        static_cast<LEPUSValue*>(std::malloc(argc * sizeof(LEPUSValue)));
    if (!heap_guard.ptr) {
      LEPUS_ThrowOutOfMemory(ctx);
      return CaptureCurrentJSExceptionTrap(env, ctx);
    }
    js_args = heap_guard.ptr;
  }
  HandleScope scope(ctx);
  if (gc_mode && argc > 0) {
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
    for (size_t i = 0; i < argc; ++i) {
      js_args[i] = LEPUS_UNDEFINED;
    }
    scope.PushLEPUSValueArrayHandle(js_args, static_cast<int>(argc), false);
  }

  for (size_t i = 0; i < argc; ++i) {
    js_args[i] = QJSEnv::FromWasmValueSlow(ctx, args->data[i]);
    if (wasm_unlikely(LEPUS_IsException(js_args[i]))) {
      if (!gc_mode) {
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
        for (size_t j = 0; j < i; ++j) LEPUS_FreeValueRT(rt, js_args[j]);
      }
      return CaptureCurrentJSExceptionTrap(env, ctx);
    }
  }

  // Teardown can drop the last keep node while the callback is on the stack.
  const wasm_valkind_t result_kind = bridge->single_result_kind;
  LEPUSValue fn = DupValueIfRC(ctx, bridge->js_fn);
  LEPUSValue ret =
      LEPUS_Call(ctx, fn, LEPUS_UNDEFINED, static_cast<int>(argc), js_args);
  if (gc_mode) {
    scope.PushHandle(&ret, HANDLE_TYPE_LEPUS_VALUE);
  } else {
    LEPUS_FreeValueRT(rt, fn);
#if defined(__clang__)
#pragma clang loop vectorize(disable) unroll(disable)
#endif
    for (size_t i = 0; i < argc; ++i) {
      LEPUS_FreeValueRT(rt, js_args[i]);
    }
  }

  // Both the callback and conversion of its result can close the owner.
  bool ok = !LEPUS_IsException(ret);
  env = owner->active_qjs_env();
  if (ok && results && results->size && env && env->IsActive()) {
    if (wasm_likely(results->size == 1)) {
      ok = QJSEnv::ToWasmValueSlow(ctx, ret, result_kind, &results->data[0]);
    } else {
      ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kCallCode,
                       "Multi-value host import return is unsupported");
      ok = false;
    }
  }
  if (!gc_mode) LEPUS_FreeValueRT(rt, ret);
  env = owner->active_qjs_env();
  if (wasm_unlikely(!env || !env->IsActive())) {
    if (!ok) call->PreserveException();
    return wasm::NewJsExceptionTrap(owner->store());
  }
  return ok ? nullptr : CaptureCurrentJSExceptionTrap(env, ctx);
}
}  // namespace

WASM_MINSIZE QJSWasmFunction::QJSWasmFunction(LEPUSRuntime* rt,
                                              LEPUSValue wasm_root, QJSEnv* env,
                                              wasm_func_t* func,
                                              LEPUSValue js_obj)
    : QJSWasmWrapperBase(rt, wasm_root, env->store_owner(), DetachFunc),
      func_(func),
      js_obj_(js_obj) {
  wasm_func_set_host_info(func_, this);
}

WASM_MINSIZE QJSWasmFunction::~QJSWasmFunction() { UnlinkAndDetach(); }

WASM_MINSIZE void QJSWasmFunction::ClearHostInfoCache() {
  if (func_ && Of(func_) == this) wasm_func_set_host_info(func_, nullptr);
}

WASM_MINSIZE void QJSWasmFunction::DetachFunc(QJSWasmWrapperBase* base,
                                              LEPUSRuntime*,
                                              bool destroy_self) {
  auto* self = static_cast<QJSWasmFunction*>(base);
  if (destroy_self) {
    delete self;
    return;
  }
  if (self->func_) {
    self->ClearHostInfoCache();
    wasm_func_delete(self->func_);
    self->func_ = nullptr;
  }
}

WASM_MINSIZE bool QJSWasmFunction::InitPrototype(LEPUSContext* ctx,
                                                 QJSEnv* env) {
  LEPUSClassDef def = {.class_name = "WebAssembly.Function",
                       .finalizer = WasmWrapperFinalizer,
                       .gc_mark = WasmWrapperGCMark,
                       .call = CallWasmFunction};
  if (JSSafeNewClass(ctx, WasmQJSClass::kFunction, &def)) {
    return false;
  }

  ValueScope<2> scope(ctx);
  scope.v[0] = LEPUS_GetGlobalObject(ctx);
  LEPUSValue fn = scope.Get(1, scope.v[0], "Function");
  if (LEPUS_IsException(fn)) return false;
  if (LEPUS_IsObject(fn)) {
    LEPUSValueConst proto = LEPUS_GetPrototype(ctx, fn);
    if (LEPUS_IsException(proto)) return false;
    if (LEPUS_IsObject(proto)) {
      env->SetSlot(kFunctionProto, DupValueIfRC(ctx, proto));
      return true;
    }
  }
  ThrowIfException(ctx, ErrorTypes::kTypeError, kCallCode,
                   LEPUS_IsObject(fn) ? "Function.prototype is invalid"
                                      : "Global Function is invalid");
  return false;
}

WASM_MINSIZE_HOT LEPUSValue QJSWasmFunction::WrapOwnedFunc(LEPUSContext* ctx,
                                                           QJSEnv* env,
                                                           wasm_func_t* func) {
  if (wasm_unlikely(!func)) return LEPUS_EXCEPTION;
  LEPUSValue obj =
      NewWasmWrapperObject(ctx, env, WasmQJSClass::kFunction, kCallCode);
  if (LEPUS_IsException(obj)) {
    wasm_func_delete(func);
    return LEPUS_EXCEPTION;
  }
  LEPUS_SetOpaque(obj, new QJSWasmFunction(LEPUS_GetRuntime(ctx),
                                           env->wasm_root(), env, func, obj));
  return obj;
}

LEPUSValue QJSWasmFunction::GetOrWrapOwnedFunc(LEPUSContext* ctx, QJSEnv* env,
                                               wasm_func_t* func) {
  if (!func) return LEPUS_NULL;
  if (QJSWasmFunction* existing = Of(func)) {
    wasm_func_delete(func);
    return DupValueIfRC(ctx, existing->js_object());
  }
  return WrapOwnedFunc(ctx, env, func);
}

WASM_MINSIZE wasm_func_t* QJSWasmFunction::CreateImportBridge(
    QJSEnv* env, LEPUSValue js_fn, const wasm_functype_t* expected_type) {
  if (wasm_unlikely(!env || !expected_type)) return nullptr;
  const wasm_valtype_vec_t* res_types = wasm_functype_results(expected_type);
  const wasm_valkind_t single_result_kind =
      (res_types->size == 1) ? wasm_valtype_kind(res_types->data[0])
                             : static_cast<wasm_valkind_t>(WASM_FUNCREF);
  auto* bridge_env =
      new QJSImportBridgeEnv{env->store_owner(), js_fn, single_result_kind};
  wasm_func_t* bridge = wasm_func_new_with_env(
      env->wasm_store(), expected_type, InvokeQJSImportBridge, bridge_env,
      FinalizeImportBridgeEnv);
  if (wasm_unlikely(!bridge)) {
    delete bridge_env;
    return nullptr;
  }
  return bridge;
}

LEPUSValue QJSWasmFunction::CallWasmFunction(LEPUSContext* ctx,
                                             LEPUSValueConst func_obj,
                                             LEPUSValueConst this_val, int argc,
                                             LEPUSValueConst* argv, int flags) {
  (void)this_val;
  if (wasm_unlikely((flags & LEPUS_CALL_FLAG_CONSTRUCTOR) != 0)) {
    return ThrowIfException(
        ctx, ErrorTypes::kTypeError, kCallCode,
        "WebAssembly exported function is not a constructor");
  }
  auto* fn =
      static_cast<QJSWasmFunction*>(LEPUS_GetOpaque(func_obj, class_id()));
  if (wasm_unlikely(!fn || !fn->func_)) {
    return ThrowIfException(ctx, ErrorTypes::kTypeError, kCallCode,
                            "Invalid WebAssembly function");
  }
  if (wasm_unlikely(!fn->sig_.Ensure(fn->func_))) {
    return ThrowIfException(ctx, ErrorTypes::kError, kCallCode,
                            "Unable to inspect WebAssembly function signature");
  }
  const size_t total = fn->sig_.param_count() + fn->sig_.result_count();
  if (wasm_unlikely(total > kInlineWasmValues)) {
    auto* heap_vals =
        static_cast<wasm_val_t*>(std::calloc(total, sizeof(wasm_val_t)));
    if (!heap_vals) return LEPUS_ThrowOutOfMemory(ctx);
    LEPUSValue res = fn->CallWith(ctx, argc, argv, heap_vals);
    std::free(heap_vals);
    return res;
  }
  std::array<wasm_val_t, kInlineWasmValues> inline_vals;
  return fn->CallWith(ctx, argc, argv, inline_vals.data());
}

LEPUSValue QJSWasmFunction::CallWith(LEPUSContext* ctx, int argc,
                                     LEPUSValueConst* argv,
                                     wasm_val_t* values) {
  QJSEnv* env = RequireActiveEnv(ctx, wasm_root(), kCallCode);
  if (!env) return LEPUS_EXCEPTION;
  const size_t param_count = sig_.param_count();
  const size_t result_count = sig_.result_count();
  const wasm_valkind_t* p_kinds = sig_.param_kinds();
  const wasm_valkind_t* r_kinds = sig_.result_kinds();
  wasm_val_t* results = values + param_count;

  for (size_t i = 0; i < param_count; ++i) {
    LEPUSValueConst arg =
        i < static_cast<size_t>(argc) ? argv[i] : LEPUS_UNDEFINED;
    if (wasm_unlikely(!QJSEnv::TryFastNumber(arg, p_kinds[i], &values[i]))) {
      if (!QJSEnv::ToWasmValueSlow(ctx, arg, p_kinds[i], &values[i])) {
        return LEPUS_EXCEPTION;
      }
      // valueOf may have closed the owner. Stop before coercing another arg.
      env = RequireActiveEnv(ctx, wasm_root(), kCallCode);
      if (!env) return LEPUS_EXCEPTION;
    }
  }
  for (size_t i = 0; i < result_count; ++i) {
    results[i].kind = r_kinds[i];
    results[i].of.i64 = 0;
  }

  wasm_val_vec_t arg_vec = {param_count, values};
  wasm_val_vec_t res_vec = {result_count, results};
  QJSWasmCall call(ctx, env);
  wasm_trap_t* trap = wasm_func_call(func_, &arg_vec, &res_vec);
  env = call.Resume(kCallCode);
  if (wasm_unlikely(!env)) {
    if (trap) wasm_trap_delete(trap);
    return LEPUS_EXCEPTION;
  }
  if (wasm_unlikely(trap)) return env->ThrowTrap(trap, kCallCode);

  if (wasm_unlikely(sig_.has_ref_result())) {
    for (size_t i = 0; i < result_count; ++i) {
      DeleteWasmValRefIfNeeded(results[i]);
    }
    return ThrowIfException(ctx, ErrorTypes::kTypeError, kCallCode,
                            "Unable to convert wasm result");
  }
  if (result_count == 0) return LEPUS_UNDEFINED;
  if (wasm_likely(result_count == 1)) {
    return QJSEnv::FromWasmValue(ctx, results[0]);
  }
  return BuildMultiValueArray(ctx, results, result_count);
}

}  // namespace primjs::qjs
