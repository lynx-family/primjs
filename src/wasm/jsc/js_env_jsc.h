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

  bool IsInvalid() const {
    return (ctx_invalid_ && ctx_invalid_->load(std::memory_order_acquire));
  }

  bool IsBigInt(JSValueRef val) const;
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

  void StashWasmException(JSValueRef ex);
  JSValueRef TakeWasmException();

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

  bool has_weak_ref() const {
    return make_weak_ref_fn_ != nullptr && deref_weak_ref_fn_ != nullptr;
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
    return protected_count_ + deferred_unprotect_count_ +
           static_cast<size_t>(pending_wasm_exception_ != nullptr) +
           static_cast<size_t>(js_bigint64_array_ != nullptr) +
           static_cast<size_t>(keep_attach_fn_ != nullptr) +
           static_cast<size_t>(track_buffer_fn_ != nullptr) +
           static_cast<size_t>(detach_buffers_fn_ != nullptr) +
           static_cast<size_t>(make_weak_ref_fn_ != nullptr) +
           static_cast<size_t>(deref_weak_ref_fn_ != nullptr) +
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
  JSObjectRef keep_attach_fn_ = nullptr;
  JSObjectRef track_buffer_fn_ = nullptr;
  JSObjectRef detach_buffers_fn_ = nullptr;
  JSObjectRef make_weak_ref_fn_ = nullptr;
  JSObjectRef deref_weak_ref_fn_ = nullptr;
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
  JSValueRef pending_wasm_exception_ = nullptr;
};

}  // namespace primjs::jsc

#endif  // SRC_WASM_JSC_ENV_H_
