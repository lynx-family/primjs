// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_JSC_ENV_H_
#define SRC_WASM_JSC_ENV_H_

#include <JavaScriptCore/JavaScriptCore.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "common/js_type.h"
#include "common/wasm_store_owner.h"
#include "common/wasm_type.h"
#include "common/wasm_utils.h"

namespace primjs::jsc {

class JSCEnv;
class JSCWasmCall;

// Deduplicated private-WeakMap keep-node handle for JSC Wasm wrapper objects.
// Each node is a GC-managed Set (with null-proto Array fallback) bound to its
// owning wrapper in JSCEnv's private WeakMap, so JS code cannot inspect,
// mutate, or block attachment via Object.freeze(), while connected-component
// edges between nodes are traced natively by JSC's ephemeron collector.
class JSCKeepSet {
 public:
  JSCKeepSet() = default;
  JSCKeepSet(const JSCKeepSet&) = delete;
  JSCKeepSet& operator=(const JSCKeepSet&) = delete;

  bool empty() const { return node_ == nullptr; }
  JSObjectRef node() const { return node_; }

  bool EnsureNode(JSCEnv* env, JSObjectRef owner_obj, JSValueRef* exception);
  bool BindNode(JSCEnv* env, JSObjectRef owner_obj, JSObjectRef existing_node,
                JSValueRef* exception);
  bool AddItem(JSCEnv* env, JSObjectRef owner_obj, JSObjectRef item,
               JSValueRef* exception);
  bool LinkTo(JSCEnv* env, JSObjectRef owner_obj, JSCKeepSet& target,
              JSObjectRef target_owner_obj, bool symmetric,
              JSValueRef* exception);

 private:
  JSObjectRef node_ = nullptr;
};

class JSCEnv {
 public:
  JSCEnv(JSContextRef ctx, std::atomic_bool* ctx_invalid,
         wasm::WasmStoreOwner* store_owner = nullptr);
  ~JSCEnv();

  void Finalize();

  JSContextRef js_ctx() const { return js_ctx_; }
  JSValueRef undef() const { return undef_val_; }
  wasm::WasmStoreOwner* store_owner() const { return store_owner_; }
  wasm_store_t* wasm_store() const {
    return store_owner_ ? store_owner_->store() : nullptr;
  }

  void SetWasmRoot(JSObjectRef wasm_root) { wasm_root_ = wasm_root; }
  JSObjectRef wasm_root() const { return wasm_root_; }

  // Live env behind a constructor or the namespace function object, or nullptr
  // with a TypeError. Argument coercion can run user code that releases the
  // context, so callers resolve the env after coercing and right before using
  // the store.
  static JSCEnv* RequireActive(JSContextRef ctx, JSObjectRef holder,
                               const char* code, JSValueRef* exception);

  static JSCEnv* Active(wasm::WasmStoreOwner* owner) {
    JSCEnv* env = owner ? owner->active_jsc_env() : nullptr;
    return env && !env->IsInvalid() ? env : nullptr;
  }

  bool IsInvalid() const {
    return (ctx_invalid_ && ctx_invalid_->load(std::memory_order_acquire));
  }

  static bool IsBigInt(JSContextRef ctx, JSValueRef val);
  bool MakeBigInt64(int64_t num, JSValueRef* result,
                    JSValueRef* exception = nullptr);
  void ValueToBigInt64(int64_t& num, JSValueRef val, JSValueRef& exception);
  void ValueToInt32(int32_t& num, JSValueRef val, JSValueRef& exception);

  bool ToWasmValue(JSValueRef value, wasm_valkind_t kind, wasm_val_t* out,
                   JSValueRef* exception);
  inline JSValueRef FromWasmValue(const wasm_val_t& value,
                                  JSValueRef* exception) {
    switch (value.kind) {
      case WASM_I32:
        return JSValueMakeNumber(js_ctx_, value.of.i32);
      case WASM_F64:
        return JSValueMakeNumber(js_ctx_, value.of.f64);
      case WASM_F32:
        return JSValueMakeNumber(js_ctx_, static_cast<double>(value.of.f32));
      default:
        return FromWasmValueSlow(value, exception);
    }
  }
  JSValueRef FromWasmValueSlow(const wasm_val_t& value, JSValueRef* exception);
  JSValueRef ThrowTrap(wasm_trap_t* trap, const char* code,
                       JSValueRef* exception);

  JSCWasmCall* current_call() const { return current_call_; }

  void SetMemoryConstructor(JSObjectRef constructor) {
    SetCachedConstructor(js_memory_constructor_, constructor);
  }
  void SetTableConstructor(JSObjectRef constructor) {
    SetCachedConstructor(js_table_constructor_, constructor);
  }
  void SetModuleConstructor(JSObjectRef constructor) {
    SetCachedConstructor(js_module_constructor_, constructor);
  }
  void SetInstanceConstructor(JSObjectRef constructor) {
    SetCachedConstructor(js_instance_constructor_, constructor);
  }

  void SetNamespaceFunction(JSObjectRef function) {
    SetCachedConstructor(js_namespace_fn_, function);
  }

  wasm::UnsupportedApiTracker& unsupported_apis() { return unsupported_apis_; }

  // The object scripts see as `WebAssembly.Module` is a proxy of this one.
  JSObjectRef js_module_constructor() const { return js_module_constructor_; }
  JSObjectRef js_instance_constructor() const {
    return js_instance_constructor_;
  }
  JSObjectRef js_table_constructor() const { return js_table_constructor_; }
  JSObjectRef js_memory_constructor() const { return js_memory_constructor_; }

  bool ProtectWasmObject(JSObjectRef value, bool track_for_exit_detach = false);
  void UnprotectWasmObject(JSObjectRef value);
  void UnprotectWasmObjectLater(JSObjectRef value);
  bool ProtectWasmMemoryBuffer(JSObjectRef value) {
    return ProtectWasmObject(value, true);
  }
  void UnprotectWasmMemoryBuffer(JSObjectRef value) {
    UnprotectWasmObject(value);
  }
  void UnprotectWasmMemoryBufferLater(JSObjectRef value) {
    UnprotectWasmObjectLater(value);
  }
  void FlushDeferredUnprotects();
  void DetachAllWasmMemoryBuffers();

  // Protected objects built by the registration script, in script order. They
  // are captured before any later script can replace the globals they use.
  enum Helper : uint8_t {
    kKeepAttach,
    kTrackBuffer,
    kDetachBuffers,
    kMakeWeakRef,
    kDerefWeakRef,
    kFreeze,            // Object.freeze
    kViewBytes,         // DataView -> Uint8Array, undefined for anything else
    kInstallNamespace,  // (wasm_root, namespace function) -> WebAssembly
    kFunctionProto,     // Function.prototype
    kErrorProtos,       // prototypes, indexed from here by ErrorTypes
    kHelperCount =
        kErrorProtos + static_cast<uint8_t>(ErrorTypes::kRangeError) + 1,
  };
  JSObjectRef helper(Helper index) const { return helpers_[index]; }
  JSObjectRef error_prototype(ErrorTypes type) const {
    return helpers_[kErrorProtos + static_cast<uint8_t>(type)];
  }

  bool has_weak_ref() const {
    return helpers_[kMakeWeakRef] != nullptr &&
           helpers_[kDerefWeakRef] != nullptr;
  }
  JSObjectRef CreateWeakWrapperRef(JSObjectRef target, JSValueRef* exception);
  JSObjectRef DerefWeakWrapperRef(JSObjectRef weak_ref,
                                  JSClassRef expected_class,
                                  void* expected_private,
                                  JSValueRef* exception);

  JSObjectRef UpdateKeepNode(JSObjectRef owner_obj, JSObjectRef node_obj,
                             JSObjectRef item_obj, JSValueRef* exception);

#if defined(QJS_UNITTEST)
  size_t ProtectedRootCountForTesting() const {
    size_t helpers = 0;
    for (JSObjectRef helper : helpers_) helpers += helper != nullptr;
    return helpers + protected_count_ + deferred_unprotect_count_ +
           static_cast<size_t>(js_bigint64_array_ != nullptr) +
           static_cast<size_t>(js_namespace_fn_ != nullptr) +
           static_cast<size_t>(js_memory_constructor_ != nullptr) +
           static_cast<size_t>(js_table_constructor_ != nullptr) +
           static_cast<size_t>(js_module_constructor_ != nullptr) +
           static_cast<size_t>(js_instance_constructor_ != nullptr);
  }
#endif

 private:
  void SetCachedConstructor(JSObjectRef& slot, JSObjectRef constructor);

  JSObjectRef js_module_constructor_ = nullptr;
  JSObjectRef js_instance_constructor_ = nullptr;
  JSObjectRef js_table_constructor_ = nullptr;
  JSObjectRef js_memory_constructor_ = nullptr;
  JSObjectRef js_bigint64_array_ = nullptr;
  JSObjectRef js_namespace_fn_ = nullptr;
  JSObjectRef helpers_[kHelperCount] = {};
  JSObjectRef wasm_root_ = nullptr;

  JSContextRef js_ctx_ = nullptr;
  JSValueRef undef_val_ = nullptr;
  std::atomic_bool* ctx_invalid_ = nullptr;
  wasm::WasmStoreOwner* store_owner_ = nullptr;

  JSObjectRef* protected_roots_ = nullptr;
  size_t protected_count_ = 0;
  size_t protected_cap_ = 0;
  JSObjectRef* deferred_unprotects_ = nullptr;
  size_t deferred_unprotect_count_ = 0;
  size_t deferred_unprotect_cap_ = 0;
  friend class JSCWasmCall;
  JSCWasmCall* current_call_ = nullptr;
  wasm::UnsupportedApiTracker unsupported_apis_;
};

// An import may release its registration and then throw. Keep the exception
// on the invoking frame, which outlives the env even during nested calls.
class JSCWasmCall {
 public:
  JSCWasmCall(JSContextRef ctx, JSCEnv* env)
      : ctx_(ctx),
        owner_(env->store_owner()),
        scope_(owner_),
        previous_(env->current_call_) {
    env->current_call_ = this;
  }
  ~JSCWasmCall() {
    if (auto* env = owner_->active_jsc_env()) env->current_call_ = previous_;
    if (pending_) JSValueUnprotect(ctx_, pending_);
  }

  wasm_trap_t* Trap(JSValueRef exception) {
    if (exception && !pending_) {
      JSValueProtect(ctx_, exception);
      pending_ = exception;
    }
    return wasm::NewJsExceptionTrap(owner_->store());
  }

  bool Rethrow(JSValueRef* exception) const {
    if (!pending_) return false;
    if (exception) *exception = pending_;
    return true;
  }

 private:
  JSContextRef ctx_;
  wasm::WasmStoreOwner* owner_;
  wasm::WasmJSCallScope scope_;
  JSCWasmCall* previous_;
  JSValueRef pending_ = nullptr;
};

}  // namespace primjs::jsc

#endif  // SRC_WASM_JSC_ENV_H_
