// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/js_env_qjs.h"

#include <climits>
#include <cstdlib>

#include "qjs/qjs_ext_api.h"
#include "qjs/qjs_wasm_function.h"

namespace primjs::qjs {

namespace {
pthread_mutex_t g_env_mark_mutex = PTHREAD_MUTEX_INITIALIZER;

}  // namespace

void LockQJSEnvMark() { pthread_mutex_lock(&g_env_mark_mutex); }
void UnlockQJSEnvMark() { pthread_mutex_unlock(&g_env_mark_mutex); }

WASM_MINSIZE QJSEnv::QJSEnv(LEPUSContext* ctx, std::atomic_bool* invalid,
                            wasm::WasmStoreOwner* store_owner)
    : js_rt_(LEPUS_GetRuntime(ctx)),
      js_ctx_(ctx),
      ctx_invalid_(invalid),
      store_owner_(store_owner) {
  for (LEPUSValue& value : slots_) value = LEPUS_UNDEFINED;
  proto_ready_ = QJSWasmFunction::InitPrototype(ctx, this);
}

// No root refers to this env anymore, so the GC does not mark it meanwhile.
WASM_MINSIZE QJSEnv::~QJSEnv() {
  if (LEPUS_IsGCModeRT(js_rt_)) return;
  for (LEPUSValue value : slots_) LEPUS_FreeValueRT(js_rt_, value);
}

WASM_MINSIZE void QJSEnv::SetSlot(uint32_t slot, LEPUSValue value) {
  if (LEPUS_IsGCModeRT(js_rt_)) LEPUS_WriteBarrierNoStore(js_ctx_, value);
  LockQJSEnvMark();
  slots_[slot] = value;
  UnlockQJSEnvMark();
}

WASM_MINSIZE void QJSEnv::StashWasmException(LEPUSValue exception) {
  const bool gc_mode = LEPUS_IsGCModeRT(js_rt_);
  if (gc_mode) LEPUS_WriteBarrierNoStore(js_ctx_, exception);
  LockQJSEnvMark();
  // Undefined when there is none.
  LEPUSValue previous = slots_[kPendingException];
  slots_[kPendingException] = exception;
  has_pending_wasm_exception_ = true;
  UnlockQJSEnvMark();
  if (!gc_mode) LEPUS_FreeValueRT(js_rt_, previous);
}

bool QJSEnv::TakeWasmException(LEPUSValue* exception) {
  LockQJSEnvMark();
  if (!has_pending_wasm_exception_) {
    UnlockQJSEnvMark();
    return false;
  }
  *exception = slots_[kPendingException];
  slots_[kPendingException] = LEPUS_UNDEFINED;
  has_pending_wasm_exception_ = false;
  UnlockQJSEnvMark();
  return true;
}

void QJSEnv::ReportOuterSize(size_t bytes) {
  constexpr size_t kMax = static_cast<size_t>(INT32_MAX);
  UpdateOuterObjSize(js_rt_, static_cast<int>(bytes < kMax ? bytes : kMax));
}

bool QJSEnv::ToWasmValueSlow(LEPUSContext* ctx, LEPUSValueConst value,
                             wasm_valkind_t kind, wasm_val_t* out) {
  out->kind = kind;
  switch (kind) {
    case WASM_I32:
      return LEPUS_ToInt32(ctx, &out->of.i32, value) == 0;
    case WASM_F32: {
      double d = 0;
      if (LEPUS_ToFloat64(ctx, &d, value) != 0) return false;
      out->of.f32 = static_cast<float>(d);
      return true;
    }
    case WASM_F64:
      return LEPUS_ToFloat64(ctx, &out->of.f64, value) == 0;
    case WASM_I64:
      if (LEPUS_IsUndefined(value) || LEPUS_IsNull(value) ||
          LEPUS_IsNumber(value)) {
        LEPUS_ThrowTypeError(
            ctx, "Undefined or Null or Number cannot convert to BigInt");
        return false;
      }
      return LEPUS_ToBigInt64(ctx, &out->of.i64, value) == 0;
    default:
      ThrowIfException(ctx, ErrorTypes::kTypeError, "WebAssembly value",
                       "Unsupported WebAssembly value type");
      return false;
  }
}

LEPUSValue QJSEnv::FromWasmValueSlow(LEPUSContext* ctx,
                                     const wasm_val_t& value) {
  switch (value.kind) {
    case WASM_I32:
      return LEPUS_NewInt32(ctx, value.of.i32);
    case WASM_F32:
    case WASM_F64:
      return LEPUS_NewFloat64(ctx, value.kind == WASM_F32
                                       ? static_cast<double>(value.of.f32)
                                       : value.of.f64);
    case WASM_I64:
      return LEPUS_NewBigInt64(ctx, value.of.i64);
    default:
      return ThrowIfException(ctx, ErrorTypes::kTypeError, "WebAssembly value",
                              "Unable to convert wasm result");
  }
}

WASM_MINSIZE LEPUSValue QJSEnv::ThrowTrap(wasm_trap_t* trap, const char* code) {
  LEPUSValue pending;
  if (TakeWasmException(&pending)) {
    wasm_trap_delete(trap);
    return LEPUS_Throw(js_ctx_, pending);
  }
  wasm_message_t message = {0, nullptr};
  wasm_trap_message(trap, &message);
  constexpr int kMaxDetail = 255;
  const int size =
      message.size < kMaxDetail ? static_cast<int>(message.size) : kMaxDetail;
  ThrowIfException(js_ctx_, ErrorTypes::kRuntimeError, code,
                   "WebAssembly Trap: ", this, message.data ? message.data : "",
                   size);
  wasm_byte_vec_delete(&message);
  wasm_trap_delete(trap);
  return LEPUS_EXCEPTION;
}

}  // namespace primjs::qjs
