// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/js_env_qjs.h"

#include <climits>
#include <cstdlib>
#include <cstring>

#include "qjs/qjs_ext_api.h"
#include "qjs/qjs_wasm_function.h"

namespace primjs::qjs {

namespace {
pthread_mutex_t g_env_mark_mutex = PTHREAD_MUTEX_INITIALIZER;

bool QJSToDouble(LEPUSContext* ctx, LEPUSValueConst value, double* out) {
  if (LEPUS_VALUE_IS_FLOAT64(value)) {
    *out = LEPUS_VALUE_GET_FLOAT64(value);
    return true;
  }
  if (LEPUS_VALUE_IS_INT(value)) {
    *out = LEPUS_VALUE_GET_INT(value);
    return true;
  }
  return LEPUS_ToFloat64(ctx, out, value) == 0;
}
}  // namespace

void LockQJSEnvMark() { pthread_mutex_lock(&g_env_mark_mutex); }
void UnlockQJSEnvMark() { pthread_mutex_unlock(&g_env_mark_mutex); }

WASM_MINSIZE QJSEnv::QJSEnv(LEPUSContext* ctx, std::atomic_bool* invalid,
                            wasm::WasmStoreOwner* store_owner)
    : js_rt_(LEPUS_GetRuntime(ctx)),
      js_ctx_(ctx),
      ctx_invalid_(invalid),
      store_owner_(store_owner),
      proto_ready_(QJSWasmFunction::InitPrototype(ctx)) {}

QJSEnv::~QJSEnv() { Finalize(); }

WASM_MINSIZE void QJSEnv::Finalize() {
  LockQJSEnvMark();
  if (finalized_) {
    UnlockQJSEnvMark();
    return;
  }
  finalized_ = true;
  LEPUSValue pending = LEPUS_UNDEFINED;
  bool had_pending = false;
  if (has_pending_wasm_exception_) {
    pending = pending_wasm_exception_;
    pending_wasm_exception_ = LEPUS_UNDEFINED;
    has_pending_wasm_exception_ = false;
    had_pending = true;
  }
  UnlockQJSEnvMark();

  if (had_pending && !LEPUS_IsGCModeRT(js_rt_)) {
    LEPUS_FreeValueRT(js_rt_, pending);
  }
}

WASM_MINSIZE void QJSEnv::StashWasmException(LEPUSValue exception) {
  LEPUSValue previous = LEPUS_UNDEFINED;
  bool had_previous = false;
  const bool gc_mode = LEPUS_IsGCModeRT(js_rt_);
  if (gc_mode && js_ctx_) {
    LEPUS_WriteBarrierNoStore(js_ctx_, exception);
  }
  LockQJSEnvMark();
  if (has_pending_wasm_exception_ && !gc_mode) {
    previous = pending_wasm_exception_;
    had_previous = true;
  }
  pending_wasm_exception_ = exception;
  has_pending_wasm_exception_ = true;
  UnlockQJSEnvMark();
  if (had_previous) {
    LEPUS_FreeValueRT(js_rt_, previous);
  }
}

bool QJSEnv::TakeWasmException(LEPUSValue* exception) {
  if (!exception) return false;
  LockQJSEnvMark();
  if (!has_pending_wasm_exception_) {
    UnlockQJSEnvMark();
    return false;
  }
  *exception = pending_wasm_exception_;
  pending_wasm_exception_ = LEPUS_UNDEFINED;
  has_pending_wasm_exception_ = false;
  UnlockQJSEnvMark();
  return true;
}

void QJSEnv::ReportOuterSize(size_t bytes) {
  constexpr size_t kMax = static_cast<size_t>(INT32_MAX);
  if (js_rt_ != nullptr && bytes != 0) {
    UpdateOuterObjSize(js_rt_, static_cast<int>(bytes < kMax ? bytes : kMax));
  }
}

void QJSEnv::Mark(LEPUS_MarkFunc* mark_func, LEPUSRuntime* rt,
                  uint64_t trace_tool) {
  if (!finalized_ && has_pending_wasm_exception_) {
    LEPUS_MarkValue(rt, pending_wasm_exception_, mark_func, trace_tool);
  }
}

bool QJSEnv::ToWasmValueSlow(LEPUSContext* ctx, LEPUSValueConst value,
                             wasm_valkind_t kind, wasm_val_t* out) {
  out->kind = kind;
  switch (kind) {
    case WASM_I32:
      return LEPUS_ToInt32(ctx, &out->of.i32, value) == 0;
    case WASM_F32: {
      double d = 0;
      if (!QJSToDouble(ctx, value, &d)) return false;
      out->of.f32 = static_cast<float>(d);
      return true;
    }
    case WASM_F64:
      return QJSToDouble(ctx, value, &out->of.f64);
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
    case WASM_F64:
      return LEPUS_NewFloat64(ctx, value.of.f64);
    case WASM_F32:
      return LEPUS_NewFloat64(ctx, static_cast<double>(value.of.f32));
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
  constexpr char kPrefix[] = "WebAssembly Trap: ";
  char text[256];
  std::memcpy(text, kPrefix, sizeof(kPrefix) - 1);
  size_t n = 0;
  if (message.data && message.size) {
    n = strnlen(message.data, message.size);
    const size_t cap = sizeof(text) - sizeof(kPrefix);
    if (n > cap) n = cap;
    std::memcpy(text + sizeof(kPrefix) - 1, message.data, n);
  }
  text[sizeof(kPrefix) - 1 + n] = '\0';
  wasm_byte_vec_delete(&message);
  wasm_trap_delete(trap);
  return ThrowIfException(js_ctx_, ErrorTypes::kError, code, text);
}

}  // namespace primjs::qjs
