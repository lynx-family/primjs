// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_wasm_memory.h"

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "common/messages.h"
#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"

namespace primjs::qjs {

namespace {
// LEPUS_NewArrayBuffer accepts at most INT32_MAX bytes.
constexpr uint32_t kMaxQJSMemoryPages = INT32_MAX / kWasmPageSize;

struct QJSBufferKeep {
  wasm::WasmBufferKeep base;
  LEPUSValue buffer = LEPUS_UNDEFINED;
  std::atomic<uint32_t> keep_refs{1};

  static QJSBufferKeep* Create(wasm::WasmStoreOwner* owner,
                               wasm_memory_t* memory) {
    wasm_memory_t* copy = wasm_memory_copy(memory);
    if (!copy) return nullptr;
    wasm::WasmStoreOwner::Retain(owner);
    auto* keep = new QJSBufferKeep();
    keep->base.owner = owner;
    keep->base.memory = copy;
    return keep;
  }

  void Init(LEPUSValue buf) {
    buffer = buf;
    keep_refs.fetch_add(1u, std::memory_order_acq_rel);
    base.owner->LinkHandle(&base.tracked, this, DetachOnExit, true);
  }

  static void DetachOnExit(wasm::WasmTrackedHandle* h, void* exit_ctx) {
    auto* self = static_cast<QJSBufferKeep*>(h->owner_object);
    LEPUSValue buf = self->buffer;
    self->buffer = LEPUS_UNDEFINED;
    if (exit_ctx && !LEPUS_IsUndefined(buf)) {
      LEPUS_DetachArrayBuffer(static_cast<LEPUSContext*>(exit_ctx), buf);
    }
    self->base.DropOnce();
    if (self->keep_refs.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
      delete self;
    }
  }
};

void ReleaseQJSBufferMemory(LEPUSRuntime* rt, void* opaque, void* ptr) {
  (void)rt;
  if (ptr == nullptr) return;
  auto* keep = static_cast<QJSBufferKeep*>(opaque);
  const bool unlinked = keep->base.DropOnce();
  const uint32_t drop = unlinked ? 2u : 1u;
  if (keep->keep_refs.fetch_sub(drop, std::memory_order_acq_rel) == drop) {
    delete keep;
  }
}
}  // namespace

QJSWasmMemory::QJSWasmMemory(LEPUSRuntime* rt, LEPUSValue wasm_root,
                             wasm::WasmStoreOwner* store_owner,
                             wasm_memory_t* memory, uint32_t maximum,
                             LEPUSValue js_obj)
    : QJSWasmWrapperBase(rt, wasm_root, store_owner, DetachMemory),
      memory_(memory),
      maximum_(maximum),
      pages_(pages()),
      js_obj_(js_obj) {
  wasm_memory_set_host_info(memory_, this);
}

QJSWasmMemory::~QJSWasmMemory() {
  UnlinkAndDetach();
  pthread_mutex_destroy(&buffer_mutex_);
}

LEPUSValue QJSWasmMemory::SwapBuffer(LEPUSValue buffer) {
  pthread_mutex_lock(&buffer_mutex_);
  LEPUSValue previous = buffer_;
  buffer_ = buffer;
  pthread_mutex_unlock(&buffer_mutex_);
  return previous;
}

void QJSWasmMemory::DetachMemory(QJSWasmWrapperBase* base, LEPUSRuntime* rt,
                                 bool destroy_self) {
  auto* self = static_cast<QJSWasmMemory*>(base);
  if (destroy_self) {
    delete self;
    return;
  }
  if (self->memory_) {
    if (Of(self->memory_) == self) {
      wasm_memory_set_host_info(self->memory_, nullptr);
    }
    wasm_memory_delete(self->memory_);
    self->memory_ = nullptr;
  }
  LEPUSValue buf = self->SwapBuffer(LEPUS_UNDEFINED);
  if (rt && !LEPUS_IsGCModeRT(rt)) {
    LEPUS_FreeValueRT(rt, buf);
  }
}

void QJSWasmMemory::GCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                           LEPUS_MarkFunc* mark_func, uint64_t trace_tool) {
  auto* mem = static_cast<QJSWasmMemory*>(LEPUS_GetOpaque(obj, class_id()));
  if (mem) {
    mem->MarkRoot(rt, mark_func, trace_tool);
    pthread_mutex_lock(&mem->buffer_mutex_);
    LEPUSValue buffer = mem->buffer_;
    pthread_mutex_unlock(&mem->buffer_mutex_);
    LEPUS_MarkValue(rt, buffer, mark_func, trace_tool);
  }
}

bool QJSWasmMemory::Register(LEPUSContext* ctx, LEPUSValue wasm_root) {
  static const LEPUSCFunctionListEntry proto_funcs[] = {
      LEPUS_CFUNC_DEF("grow", 1, GrowCallback),
      LEPUS_CGETSET_DEF("buffer", GetBufferCallback, nullptr),
  };
  return RegisterWasmClass(ctx, wasm_root, WasmQJSClass::kMemory,
                           "WebAssembly.Memory", CallAsConstructor, proto_funcs,
                           countof(proto_funcs), nullptr, 0, GCMark);
}

LEPUSValue QJSWasmMemory::WrapOwnedMemory(LEPUSContext* ctx, QJSEnv* env,
                                          wasm_memory_t* memory,
                                          uint32_t maximum) {
  LEPUSValue obj = NewWasmWrapperObject(ctx, env, WasmQJSClass::kMemory,
                                        "WebAssembly.Memory()");
  if (LEPUS_IsException(obj)) {
    wasm_memory_delete(memory);
    return LEPUS_EXCEPTION;
  }
  HandleScope func_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_SetOpaque(obj,
                  new QJSWasmMemory(LEPUS_GetRuntime(ctx), env->wasm_root(),
                                    env->store_owner(), memory, maximum, obj));
  env->ReportOuterSize(wasm_memory_data_size(memory));
  return obj;
}

LEPUSValue QJSWasmMemory::GetOrWrapOwnedMemory(LEPUSContext* ctx, QJSEnv* env,
                                               wasm_memory_t* memory) {
  if (QJSWasmMemory* existing = Of(memory)) {
    wasm_memory_delete(memory);
    return DupValueIfRC(ctx, existing->js_object());
  }
  uint32_t maximum = wasm_limits_max_default;
  if (wasm_memorytype_t* mtype = wasm_memory_type(memory)) {
    maximum = wasm_memorytype_limits(mtype)->max;
    wasm_memorytype_delete(mtype);
  }
  return WrapOwnedMemory(ctx, env, memory, maximum);
}

WASM_MINSIZE_HOT LEPUSValue
QJSWasmMemory::CallAsConstructor(LEPUSContext* ctx, LEPUSValueConst new_target,
                                 int argc, LEPUSValueConst* argv) {
  constexpr const char* code = "WebAssembly.Memory()";

  ScopedValue root(ctx, new_target, kPrivateWasmRootProp);
  wasm_limits_t limits = {0, kMaxPagesNum};
  bool has_max = false;
  if (root.IsException() ||
      !ReadLimits(ctx, ArgumentAt(argc, argv, 0), code, &limits, &has_max)) {
    return LEPUS_EXCEPTION;
  }
  QJSEnv* env = RequireActiveEnv(ctx, root.value, code);
  if (!env) return LEPUS_EXCEPTION;

  // Import matching uses the declaration even when allocation is capped.
  const uint32_t declared_max = has_max ? limits.max : wasm_limits_max_default;
  const bool valid =
      limits.max <= kMaxPagesNum && limits.min <= kMaxQJSMemoryPages;
  limits.max = std::min(limits.max, kMaxQJSMemoryPages);
  wasm_memory_t* memory = nullptr;
  wasm_memorytype_t* mtype = valid ? wasm_memorytype_new(&limits) : nullptr;
  if (mtype) {
    memory = wasm_memory_new(env->wasm_store(), mtype);
    wasm_memorytype_delete(mtype);
  }
  if (wasm_unlikely(!memory)) {
    return ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                            ErrorMessages::kMemoryAllocFailed_1001);
  }
  return WrapOwnedMemory(ctx, env, memory, declared_max);
}

LEPUSValue QJSWasmMemory::GetBufferCallback(LEPUSContext* ctx,
                                            LEPUSValueConst this_val) {
  auto* mem =
      static_cast<QJSWasmMemory*>(LEPUS_GetOpaque2(ctx, this_val, class_id()));
  if (!mem) return LEPUS_EXCEPTION;
  QJSEnv* env =
      RequireActiveEnv(ctx, mem->wasm_root(), "WebAssembly.Memory.buffer");
  if (!env) return LEPUS_EXCEPTION;
  LEPUSValue rooted_this = this_val;
  HandleScope func_scope(ctx, &rooted_this, HANDLE_TYPE_LEPUS_VALUE);

  const size_t current_pages = mem->pages();
  if (LEPUS_IsUndefined(mem->buffer_) || mem->pages_ != current_pages) {
    LEPUSValue old_buf = mem->SwapBuffer(LEPUS_UNDEFINED);
    if (!LEPUS_IsUndefined(old_buf)) {
      LEPUS_DetachArrayBuffer(ctx, old_buf);
      FreeValueIfRC(ctx, old_buf);
    }

    auto* raw_data = reinterpret_cast<uint8_t*>(wasm_memory_data(mem->memory_));
    mem->pages_ = current_pages;
    const size_t buffer_size = current_pages * kWasmPageSize;

    QJSBufferKeep* keep = nullptr;
    if (buffer_size != 0 && raw_data != nullptr) {
      keep = QJSBufferKeep::Create(mem->store_owner(), mem->memory_);
      if (wasm_unlikely(!keep)) {
        return LEPUS_ThrowOutOfMemory(ctx);
      }
    }
    LEPUSValue new_buf = LEPUS_NewArrayBuffer(
        env->js_ctx(), raw_data, buffer_size,
        keep ? ReleaseQJSBufferMemory : nullptr, keep, false);
    if (LEPUS_IsException(new_buf)) {
      if (keep != nullptr) {
        ReleaseQJSBufferMemory(LEPUS_GetRuntime(ctx), keep, raw_data);
      }
      return LEPUS_EXCEPTION;
    }
    if (LEPUS_IsGCMode(ctx)) {
      LEPUS_WriteBarrierNoStore(ctx, new_buf);
    }
    mem->SwapBuffer(new_buf);
    if (keep != nullptr) {
      keep->Init(new_buf);
    }
  }

  return DupValueIfRC(ctx, mem->buffer_);
}

LEPUSValue QJSWasmMemory::GrowCallback(LEPUSContext* ctx,
                                       LEPUSValueConst this_val, int argc,
                                       LEPUSValueConst* argv) {
  constexpr const char* code = "WebAssembly.Memory::grow()";

  auto* mem =
      static_cast<QJSWasmMemory*>(LEPUS_GetOpaque2(ctx, this_val, class_id()));
  if (!mem || !RequireActiveEnv(ctx, mem->wasm_root(), code)) {
    return LEPUS_EXCEPTION;
  }
  uint32_t grow_pages = 0;
  if (!JSValueToUint32(ctx, ArgumentAt(argc, argv, 0), code, &grow_pages)) {
    return LEPUS_EXCEPTION;
  }
  QJSEnv* env = RequireActiveEnv(ctx, mem->wasm_root(), code);
  if (!env) return LEPUS_EXCEPTION;
  const size_t old_pages = mem->pages();
  if (grow_pages != 0) {
    if (static_cast<uint64_t>(old_pages) + grow_pages > kMaxQJSMemoryPages ||
        !wasm_memory_grow(mem->memory_, grow_pages)) {
      return ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                              ErrorMessages::kGrowFailed_1004);
    }
    // This can collect garbage, but `mem` is not used afterwards.
    env->ReportOuterSize(static_cast<size_t>(grow_pages) * kWasmPageSize);
  }
  return LEPUS_NewInt32(ctx, static_cast<int32_t>(old_pages));
}

}  // namespace primjs::qjs
