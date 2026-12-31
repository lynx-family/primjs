// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/jsc_wasm_function.h"

#include <array>
#include <cstdlib>

#include "common/wasm_utils.h"
#include "jsc/js_env_jsc.h"
#include "jsc/jsc_class_creator.h"
#include "jsc/jsc_ext_api.h"

namespace primjs::jsc {

namespace {
constexpr size_t kInlineWasmValues = 16;
constexpr size_t kInlineJSValues = 32;
constexpr const char* kCallCode = "Call WebAssembly Function";

struct JSCImportBridgeEnv {
  wasm::WasmStoreOwner* store_owner = nullptr;
  JSObjectRef js_fn = nullptr;
  wasm_valkind_t single_result_kind = WASM_FUNCREF;
};

WASM_MINSIZE void FinalizeJSCImportBridgeEnv(void* raw) {
  delete static_cast<JSCImportBridgeEnv*>(raw);
}

// JSC scans stack values. Heap-backed argument and result arrays need
// explicit roots until the call or array construction completes.
class JSValues {
 public:
  JSValues(JSContextRef ctx, size_t count)
      : ctx_(ctx),
        data_(count <= inline_.size() ? inline_.data()
                                      : static_cast<JSValueRef*>(std::calloc(
                                            count, sizeof(JSValueRef)))) {}
  ~JSValues() {
    if (data_ == inline_.data()) return;
    for (size_t i = 0; i < count_; ++i) JSValueUnprotect(ctx_, data_[i]);
    std::free(data_);
  }
  JSValues(const JSValues&) = delete;
  JSValues& operator=(const JSValues&) = delete;

  JSValueRef* data() { return data_; }
  void Append(JSValueRef value) {
    if (wasm_unlikely(data_ != inline_.data())) JSValueProtect(ctx_, value);
    data_[count_++] = value;
  }

 private:
  std::array<JSValueRef, kInlineJSValues> inline_;
  JSContextRef ctx_;
  JSValueRef* data_;
  size_t count_ = 0;
};

// Keep the result buffer off the stack of single-result calls.
WASM_NOINLINE JSValueRef BuildMultiValueArray(JSCEnv* env,
                                              const wasm_val_t* results,
                                              size_t result_count,
                                              JSValueRef* exception) {
  JSValues elems(env->js_ctx(), result_count);
  if (!elems.data()) {
    return ThrowJSCError(env->js_ctx(), ErrorTypes::kError, kCallCode,
                         "Out of memory", exception);
  }
  for (size_t i = 0; i < result_count; ++i) {
    JSValueRef elem = env->FromWasmValue(results[i], exception);
    if (exception && *exception) return env->undef();
    elems.Append(elem);
  }
  return JSObjectMakeArray(env->js_ctx(), result_count, elems.data(),
                           exception);
}

wasm_trap_t* InvokeJSCImportBridge(void* raw_env, const wasm_val_vec_t* args,
                                   wasm_val_vec_t* results) {
  auto* bridge = static_cast<JSCImportBridgeEnv*>(raw_env);
  wasm::WasmStoreOwner* owner = bridge ? bridge->store_owner : nullptr;
  JSCEnv* env = JSCEnv::Active(owner);
  if (wasm_unlikely(!env || !env->current_call())) {
    return owner ? wasm::NewJsExceptionTrap(owner->store()) : nullptr;
  }
  JSCWasmCall* call = env->current_call();
  JSContextRef ctx = env->js_ctx();
  const size_t argc = args ? args->size : 0;
  JSValues js_args(ctx, argc);
  JSValueRef exc = nullptr;
  if (!js_args.data()) {
    ThrowIfException(ctx, ErrorTypes::kError, kCallCode, "Out of memory", &exc);
    return call->Trap(exc);
  }
  for (size_t i = 0; i < argc; ++i) {
    JSValueRef arg = env->FromWasmValue(args->data[i], &exc);
    if (wasm_unlikely(exc)) return call->Trap(exc);
    js_args.Append(arg);
  }

  const wasm_valkind_t result_kind = bridge->single_result_kind;
  JSObjectRef undefined_receiver = const_cast<JSObjectRef>(env->undef());
  JSValueRef ret = JSObjectCallAsFunction(
      ctx, bridge->js_fn, undefined_receiver, argc, js_args.data(), &exc);
  if (wasm_unlikely(exc || JSCEnv::Active(owner) != env)) {
    return call->Trap(exc);
  }
  if (results && results->size > 0) {
    if (wasm_unlikely(results->size != 1)) {
      ThrowIfException(ctx, ErrorTypes::kTypeError, kCallCode,
                       "Multi-value host import return is unsupported", &exc);
      return call->Trap(exc);
    }
    if (!env->ToWasmValue(ret, result_kind, &results->data[0], &exc) ||
        JSCEnv::Active(owner) != env) {
      return call->Trap(exc);
    }
  }
  return nullptr;
}
}  // namespace

JSClassRef JSCWasmFunction::class_id() {
  static JSClassRef id = [] {
    JSClassDefinition def =
        JSClassCreator::GetClassDefinition("Function", Finalize);
    def.callAsFunction = CallWasmFunction;
    return JSClassCreate(&def);
  }();
  return id;
}

JSObjectRef JSCWasmFunction::CreatePrototype(JSContextRef ctx,
                                             JSValueRef* exception) {
  (void)exception;
  class_id();
  return JSObjectMake(ctx, nullptr, nullptr);
}

JSCWasmFunction::JSCWasmFunction(JSCEnv* env, wasm_func_t* func,
                                 JSObjectRef js_obj, JSObjectRef weak_js_obj)
    : store_owner_(env->store_owner()),
      func_(func),
      js_obj_(js_obj),
      weak_js_obj_(weak_js_obj) {
  wasm::WasmStoreOwner::Retain(store_owner_);
  store_owner_->LinkHandle(&tracked_, this, DetachOnExit);
  wasm_func_set_host_info(func_, this);
}

JSCWasmFunction::~JSCWasmFunction() {
  if (weak_js_obj_ && store_owner_) {
    if (JSCEnv* env = store_owner_->active_jsc_env()) {
      env->UnprotectWasmObjectLater(weak_js_obj_);
    }
    weak_js_obj_ = nullptr;
  }
  if (store_owner_) {
    store_owner_->UnlinkHandle(&tracked_);
  }
  DetachWasmFunc();
}

void JSCWasmFunction::DetachWasmFunc() {
  if (func_) {
    if (Of(func_) == this) {
      wasm_func_set_host_info(func_, nullptr);
    }
    wasm_func_delete(func_);
    func_ = nullptr;
  }
  wasm::WasmStoreOwner::Release(store_owner_);
}

void JSCWasmFunction::DetachOnExit(wasm::WasmTrackedHandle* handle,
                                   void* exit_ctx) {
  (void)exit_ctx;
  auto* self = static_cast<JSCWasmFunction*>(handle->owner_object);
  self->weak_js_obj_ = nullptr;
  self->DetachWasmFunc();
}

void JSCWasmFunction::Finalize(JSObjectRef object) {
  auto* fn = static_cast<JSCWasmFunction*>(JSObjectGetPrivate(object));
  delete fn;
}

WASM_MINSIZE_HOT JSObjectRef
JSCWasmFunction::WrapOwnedFunc(JSContextRef ctx, JSCEnv* env, wasm_func_t* func,
                               JSValueRef* exception, JSStringRef name) {
  if (wasm_unlikely(!env || !func)) return nullptr;

  JSObjectRef obj = JSObjectMake(ctx, class_id(), nullptr);
  // JSObjectSetProperty() assigns instead of defining when the prototype chain
  // already has the name, so own properties come before the prototype.
  JSObjectSetPrototype(ctx, obj, JSValueMakeNull(ctx));
  if (!RetainWasmRootOnJSCObject(ctx, obj, env->wasm_root(), exception)) {
    return nullptr;
  }
  JSObjectRef weak_self = nullptr;
  if (env->has_weak_ref()) {
    weak_self = env->CreateWeakWrapperRef(obj, exception);
    if (!weak_self) return nullptr;
  } else if (!env->ProtectWasmObject(obj, false)) {
    ThrowIfException(ctx, ErrorTypes::kError, "WebAssembly", "Out of memory",
                     exception);
    return nullptr;
  }
  auto* opaque = new JSCWasmFunction(env, func, obj, weak_self);
  static JSStringRef length_prop = JSStringCreateWithUTF8CString("length");
  static JSStringRef name_prop = JSStringCreateWithUTF8CString("name");
  constexpr JSPropertyAttributes kFunctionAttrs =
      kJSPropertyAttributeReadOnly | kJSPropertyAttributeDontEnum;
  if (opaque->EnsureSignature()) {
    JSObjectSetProperty(
        ctx, obj, length_prop,
        JSValueMakeNumber(ctx, opaque->signature().param_count()),
        kFunctionAttrs, nullptr);
  }
  if (name) {
    JSObjectSetProperty(ctx, obj, name_prop, JSValueMakeString(ctx, name),
                        kFunctionAttrs, nullptr);
  }
  JSObjectSetPrototype(ctx, obj, env->helper(JSCEnv::kFunctionProto));
  WASM_CHECK(JSObjectSetPrivate(obj, opaque));
  return obj;
}

JSObjectRef JSCWasmFunction::GetOrWrapOwnedFunc(JSContextRef ctx, JSCEnv* env,
                                                wasm_func_t* func,
                                                JSValueRef* exception,
                                                JSStringRef name,
                                                bool* out_reused) {
  if (out_reused) *out_reused = false;
  if (!func) return nullptr;
  if (JSCWasmFunction* existing = Of(func)) {
    JSObjectRef live = nullptr;
    JSValueRef deref_exc = nullptr;
    if (env) {
      live = env->has_weak_ref()
                 ? env->DerefWeakWrapperRef(existing->weak_js_obj_, class_id(),
                                            existing, &deref_exc)
                 : existing->js_object();
    }
    if (deref_exc) {
      if (exception) *exception = deref_exc;
      wasm_func_delete(func);
      return nullptr;
    }
    if (live) {
      if (out_reused) *out_reused = true;
      wasm_func_delete(func);
      return live;
    }
    if (Of(func) == existing) {
      wasm_func_set_host_info(func, nullptr);
    }
  }
  JSObjectRef wrapped = WrapOwnedFunc(ctx, env, func, exception, name);
  if (!wrapped) {
    wasm_func_delete(func);
  }
  return wrapped;
}

WASM_MINSIZE wasm_func_t* JSCWasmFunction::CreateImportBridge(
    JSCEnv* env, JSObjectRef js_fn, const wasm_functype_t* expected_type) {
  if (wasm_unlikely(!env || !js_fn || !expected_type)) return nullptr;
  const wasm_valtype_vec_t* res_types = wasm_functype_results(expected_type);
  const wasm_valkind_t single_result_kind =
      (res_types->size == 1) ? wasm_valtype_kind(res_types->data[0])
                             : static_cast<wasm_valkind_t>(WASM_FUNCREF);
  auto* bridge_env =
      new JSCImportBridgeEnv{env->store_owner(), js_fn, single_result_kind};
  wasm_func_t* bridge = wasm_func_new_with_env(
      env->wasm_store(), expected_type, InvokeJSCImportBridge, bridge_env,
      FinalizeJSCImportBridgeEnv);
  if (wasm_unlikely(!bridge)) {
    delete bridge_env;
    return nullptr;
  }
  return bridge;
}

JSValueRef JSCWasmFunction::CallWasmFunction(
    JSContextRef ctx, JSObjectRef function, JSObjectRef thisObject, size_t argc,
    const JSValueRef argv[], JSValueRef* exception) {
  (void)thisObject;
  auto* fn = static_cast<JSCWasmFunction*>(JSObjectGetPrivate(function));
  JSCEnv* env = fn ? JSCEnv::Active(fn->store_owner_) : nullptr;
  if (wasm_unlikely(!fn || !fn->func_ || !env)) {
    return ThrowJSCError(ctx, ErrorTypes::kTypeError, kCallCode,
                         "Invalid wasm function to be called.", exception);
  }
  if (wasm_unlikely(!fn->sig_.Ensure(fn->func_))) {
    return ThrowJSCError(ctx, ErrorTypes::kError, kCallCode,
                         "Unable to inspect WebAssembly function signature",
                         exception);
  }

  const size_t total = fn->sig_.param_count() + fn->sig_.result_count();
  if (wasm_unlikely(total > kInlineWasmValues)) {
    auto* heap_vals =
        static_cast<wasm_val_t*>(std::calloc(total, sizeof(wasm_val_t)));
    if (!heap_vals) {
      return ThrowJSCError(ctx, ErrorTypes::kError, kCallCode, "Out of memory",
                           exception);
    }
    JSValueRef res = fn->CallWith(ctx, env, argc, argv, heap_vals, exception);
    std::free(heap_vals);
    return res;
  }
  std::array<wasm_val_t, kInlineWasmValues> inline_vals;
  return fn->CallWith(ctx, env, argc, argv, inline_vals.data(), exception);
}

JSValueRef JSCWasmFunction::CallWith(JSContextRef ctx, JSCEnv* env, size_t argc,
                                     const JSValueRef argv[],
                                     wasm_val_t* values,
                                     JSValueRef* exception) {
  const size_t param_count = sig_.param_count();
  const size_t result_count = sig_.result_count();
  const wasm_valkind_t* p_kinds = sig_.param_kinds();
  const wasm_valkind_t* r_kinds = sig_.result_kinds();
  wasm_val_t* results = values + param_count;

  wasm::WasmStoreOwner* call_owner = store_owner_;
  JSCWasmCall call(ctx, env);
  if (call_owner && wasm_unlikely(call_owner->HasDeferredKeeps())) {
    call_owner->DrainDeferredKeepsOnJSThread();
  }

  const JSValueRef undef = env->undef();
  for (size_t i = 0; i < param_count; ++i) {
    JSValueRef arg = i < argc ? argv[i] : undef;
    if (wasm_unlikely(
            !env->ToWasmValue(arg, p_kinds[i], &values[i], exception))) {
      return undef;
    }
    if (wasm_unlikely(JSCEnv::Active(call_owner) != env || !func_)) {
      return ThrowJSCError(ctx, ErrorTypes::kTypeError, kCallCode,
                           "WebAssembly context was released during call",
                           exception);
    }
  }
  for (size_t i = 0; i < result_count; ++i) {
    results[i].kind = r_kinds[i];
    results[i].of.i64 = 0;
  }

  wasm_val_vec_t arg_vec = {param_count, values};
  wasm_val_vec_t res_vec = {result_count, results};

  wasm_trap_t* trap = wasm_func_call(func_, &arg_vec, &res_vec);
  const bool threw = call.Rethrow(exception);
  if (wasm_unlikely(threw || JSCEnv::Active(call_owner) != env)) {
    if (trap) wasm_trap_delete(trap);
    if (threw) return undef;
    return ThrowJSCError(ctx, ErrorTypes::kTypeError, kCallCode,
                         "WebAssembly context was released during call",
                         exception);
  }
  if (wasm_unlikely(trap != nullptr)) {
    return env->ThrowTrap(trap, kCallCode, exception);
  }
  if (wasm_unlikely(sig_.has_ref_result())) {
    for (size_t i = 0; i < result_count; ++i) {
      DeleteWasmValRefIfNeeded(results[i]);
    }
    return ThrowJSCError(ctx, ErrorTypes::kTypeError, kCallCode,
                         "Unable to convert wasm result", exception);
  }

  if (result_count == 0) return undef;
  if (result_count == 1) return env->FromWasmValue(results[0], exception);
  return BuildMultiValueArray(env, results, result_count, exception);
}

}  // namespace primjs::jsc
