// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_QJS_JS_ENV_QJS_H_
#define SRC_WASM_QJS_JS_ENV_QJS_H_

#include <pthread.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "common/js_type.h"
#include "common/wasm_store_owner.h"
#include "common/wasm_type.h"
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

// Values one registration owns. Functions of its namespace use them whichever
// context calls them, and whatever a later registration or script replaces.
enum WasmEnvSlot : uint32_t {
  kCompileErrorCtor,
  kLinkErrorCtor,
  kRuntimeErrorCtor,
  // Undefined when the realm has no DataView.
  kViewByteOffsetGetter,
  kViewByteLengthGetter,
  kViewBufferGetter,
  // Wrapper prototypes, in WasmQJSClass order.
  kModuleProto,
  kInstanceProto,
  kMemoryProto,
  kTableProto,
  kFunctionProto,
  // Mutable between calls, unlike the registration slots above.
  kPendingException,
  kEnvSlotCount,
};

class QJSWasmCall;

class QJSEnv {
 public:
  QJSEnv(LEPUSContext* ctx, std::atomic_bool* invalid,
         wasm::WasmStoreOwner* store_owner);
  ~QJSEnv();

  QJSWasmCall* current_call() const { return current_call_; }
  LEPUSContext* js_ctx() const { return js_ctx_; }
  LEPUSRuntime* js_rt() const { return js_rt_; }
  wasm::WasmStoreOwner* store_owner() const { return store_owner_; }
  wasm_store_t* wasm_store() const { return store_owner_->store(); }

  bool IsInvalid() const {
    return !proto_ready_ ||
           (ctx_invalid_ && ctx_invalid_->load(std::memory_order_acquire));
  }

  bool IsActive() const {
    return !IsInvalid() && !LEPUS_IsUndefined(wasm_root());
  }

  void SetWasmRoot(LEPUSValue wasm_root) { wasm_root_ = wasm_root; }
  LEPUSValue wasm_root() const {
    return root_invalidated_ ? LEPUS_UNDEFINED : wasm_root_;
  }
  LEPUSValue raw_wasm_root_object() const { return wasm_root_; }
  void InvalidateWasmRoot() { root_invalidated_ = true; }

  // Takes ownership of `value` during registration.
  void SetSlot(uint32_t slot, LEPUSValue value);
  LEPUSValueConst slot(uint32_t slot) const { return slots_[slot]; }

  wasm::UnsupportedApiTracker& unsupported_apis() { return unsupported_apis_; }

  void StashWasmException(LEPUSValue exception);
  bool TakeWasmException(LEPUSValue* exception);

  void ReportOuterSize(size_t bytes);
  // The caller holds the environment lock only while taking this snapshot.
  using Slots = std::array<LEPUSValue, kEnvSlotCount>;
  Slots SnapshotForMark() const { return slots_; }

  static inline bool TryFastNumber(LEPUSValueConst value, wasm_valkind_t kind,
                                   wasm_val_t* out) {
    out->kind = kind;
    if (kind == WASM_I32 && LEPUS_VALUE_IS_INT(value)) {
      out->of.i32 = LEPUS_VALUE_GET_INT(value);
      return true;
    }
    if (kind == WASM_F64) {
      if (LEPUS_VALUE_IS_FLOAT64(value)) {
        out->of.f64 = LEPUS_VALUE_GET_FLOAT64(value);
        return true;
      }
      if (LEPUS_VALUE_IS_INT(value)) {
        out->of.f64 = LEPUS_VALUE_GET_INT(value);
        return true;
      }
    }
    if (kind == WASM_F32) {
      if (LEPUS_VALUE_IS_FLOAT64(value)) {
        out->of.f32 = static_cast<float>(LEPUS_VALUE_GET_FLOAT64(value));
        return true;
      }
      if (LEPUS_VALUE_IS_INT(value)) {
        out->of.f32 = static_cast<float>(LEPUS_VALUE_GET_INT(value));
        return true;
      }
    }
    return false;
  }

  static inline LEPUSValue FromWasmValue(LEPUSContext* ctx,
                                         const wasm_val_t& value) {
    switch (value.kind) {
      case WASM_I32:
        return LEPUS_NewInt32(ctx, value.of.i32);
      case WASM_F64:
        return LEPUS_NewFloat64(ctx, value.of.f64);
      case WASM_F32:
        return LEPUS_NewFloat64(ctx, static_cast<double>(value.of.f32));
      default:
        return FromWasmValueSlow(ctx, value);
    }
  }

  static bool ToWasmValueSlow(LEPUSContext* ctx, LEPUSValueConst value,
                              wasm_valkind_t kind, wasm_val_t* out);
  static LEPUSValue FromWasmValueSlow(LEPUSContext* ctx,
                                      const wasm_val_t& value);
  LEPUSValue ThrowTrap(wasm_trap_t* trap, const char* code);

 private:
  friend class QJSWasmCall;
  QJSWasmCall* current_call_ = nullptr;
  LEPUSRuntime* js_rt_ = nullptr;
  LEPUSContext* js_ctx_ = nullptr;
  std::atomic_bool* ctx_invalid_ = nullptr;
  wasm::WasmStoreOwner* store_owner_ = nullptr;
  LEPUSValue wasm_root_ = LEPUS_UNDEFINED;
  Slots slots_;
  wasm::UnsupportedApiTracker unsupported_apis_;
  bool has_pending_wasm_exception_ = false;
  bool root_invalidated_ = false;
  bool proto_ready_ = false;
};

void LockQJSEnvMark();
void UnlockQJSEnvMark();

}  // namespace primjs::qjs

#endif  // SRC_WASM_QJS_JS_ENV_QJS_H_
