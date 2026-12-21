// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_ext_api.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"
#include "qjs/qjs_wasm.h"

namespace primjs::qjs {

LEPUSClassID g_wasm_qjs_class_ids[static_cast<size_t>(WasmQJSClass::kCount)] =
    {};

namespace {
pthread_once_t g_class_ids_once = PTHREAD_ONCE_INIT;

void InitAllWasmClassIds() {
  for (LEPUSClassID& id : g_wasm_qjs_class_ids) {
    LEPUS_NewClassID(&id);
  }
}

size_t AppendBounded(char* dst, size_t pos, size_t cap, const char* src) {
  if (!src || pos + 1 >= cap) return pos;
  const size_t n = strnlen(src, cap - 1 - pos);
  std::memcpy(dst + pos, src, n);
  return pos + n;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold, noinline))
#endif
LEPUSValue
ThrowFormattedError(LEPUSContext* ctx, ErrorTypes err, const char* code,
                    const char* msg) {
  char buf[256];
  size_t pos = 0;
  if (code && code[0] != '\0') {
    pos = AppendBounded(buf, pos, sizeof(buf), code);
    pos = AppendBounded(buf, pos, sizeof(buf), ": ");
  }
  pos = AppendBounded(buf, pos, sizeof(buf), msg);
  buf[pos] = '\0';

  if (err == ErrorTypes::kTypeError) {
    return LEPUS_ThrowTypeError(ctx, "%s", buf);
  }
  if (err == ErrorTypes::kRangeError) {
    return LEPUS_ThrowRangeError(ctx, "%s", buf);
  }
  LEPUSValue error = LEPUS_NewError(ctx);
  if (LEPUS_IsException(error)) return LEPUS_EXCEPTION;
  HandleScope scope(ctx, &error, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_DefinePropertyValueStr(ctx, error, "message", LEPUS_NewString(ctx, buf),
                               LEPUS_PROP_WRITABLE | LEPUS_PROP_CONFIGURABLE);
  return LEPUS_Throw(ctx, error);
}
struct QJSKeepNode {
  pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  LEPUSValue* items = nullptr;
  uint32_t count = 0;
  uint32_t cap = 0;
};

void KeepNodeFinalizer(LEPUSRuntime* rt, LEPUSValue obj) {
  const LEPUSClassID cid = GetWasmClassId(WasmQJSClass::kKeepNode);
  auto* node = static_cast<QJSKeepNode*>(LEPUS_GetOpaque(obj, cid));
  if (!node) return;
  LEPUS_SetOpaque(obj, nullptr);
  pthread_mutex_lock(&node->mutex);
  LEPUSValue* items = node->items;
  const uint32_t count = node->count;
  node->items = nullptr;
  node->count = 0;
  node->cap = 0;
  pthread_mutex_unlock(&node->mutex);
  pthread_mutex_destroy(&node->mutex);
  if (rt && !LEPUS_IsGCModeRT(rt)) {
    for (uint32_t i = 0; i < count; ++i) {
      LEPUS_FreeValueRT(rt, items[i]);
    }
  }
  std::free(items);
  delete node;
}

void KeepNodeGCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                    LEPUS_MarkFunc* mark_func, uint64_t trace_tool) {
  const LEPUSClassID cid = GetWasmClassId(WasmQJSClass::kKeepNode);
  auto* node = static_cast<QJSKeepNode*>(LEPUS_GetOpaque(obj, cid));
  if (!node) return;
  LEPUSValue inline_snap[16];
  LEPUSValue* snap = inline_snap;
  pthread_mutex_lock(&node->mutex);
  const uint32_t count = node->count;
  if (count == 0) {
    pthread_mutex_unlock(&node->mutex);
    return;
  }
  if (count > countof(inline_snap)) {
    snap = static_cast<LEPUSValue*>(std::malloc(count * sizeof(LEPUSValue)));
    if (!snap) {
      for (uint32_t i = 0; i < count; ++i) {
        LEPUS_MarkValue(rt, node->items[i], mark_func, trace_tool);
      }
      pthread_mutex_unlock(&node->mutex);
      return;
    }
  }
  std::memcpy(snap, node->items, count * sizeof(LEPUSValue));
  pthread_mutex_unlock(&node->mutex);
  for (uint32_t i = 0; i < count; ++i) {
    LEPUS_MarkValue(rt, snap[i], mark_func, trace_tool);
  }
  if (snap != inline_snap) std::free(snap);
}
}  // namespace

void EnsureWasmQJSClassIds() {
  pthread_once(&g_class_ids_once, InitAllWasmClassIds);
}

void WasmWrapperFinalizer(LEPUSRuntime* rt, LEPUSValue obj) {
  for (uint8_t i = static_cast<uint8_t>(WasmQJSClass::kModule);
       i <= static_cast<uint8_t>(WasmQJSClass::kFunction); ++i) {
    if (auto* opaque = static_cast<QJSWasmWrapperBase*>(
            LEPUS_GetOpaque(obj, g_wasm_qjs_class_ids[i]))) {
      LEPUS_SetOpaque(obj, nullptr);
      opaque->UnlinkAndDetach(rt);
      opaque->ReleaseRoot(rt);
      opaque->DestroySelf(rt);
      return;
    }
  }
}

void WasmWrapperGCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                       LEPUS_MarkFunc* mark_func, uint64_t trace_tool) {
  QJSWasmWrapperBase* found = nullptr;
  LockQJSEnvMark();
  for (uint8_t i = static_cast<uint8_t>(WasmQJSClass::kModule);
       i <= static_cast<uint8_t>(WasmQJSClass::kFunction); ++i) {
    if (auto* opaque = static_cast<QJSWasmWrapperBase*>(
            LEPUS_GetOpaque(obj, g_wasm_qjs_class_ids[i]))) {
      found = opaque;
      break;
    }
  }
  UnlockQJSEnvMark();
  if (found) {
    found->MarkRoot(rt, mark_func, trace_tool);
  }
}

LEPUSValue NewQJSKeepNodeObject(LEPUSContext* ctx) {
  EnsureWasmQJSClassIds();
  const LEPUSClassID cid = GetWasmClassId(WasmQJSClass::kKeepNode);
  LEPUSClassDef def = {.class_name = "WebAssembly.KeepNode",
                       .finalizer = KeepNodeFinalizer,
                       .gc_mark = KeepNodeGCMark};
  if (JSSafeNewClass(ctx, cid, &def)) {
    return LEPUS_EXCEPTION;
  }
  LEPUSValue obj = LEPUS_NewObjectClass(ctx, cid);
  if (LEPUS_IsException(obj)) return LEPUS_EXCEPTION;
  LEPUS_SetOpaque(obj, new QJSKeepNode());
  return obj;
}

bool QJSKeepNodeAddItem(LEPUSContext* ctx, LEPUSValue node_obj,
                        LEPUSValueConst item) {
  if (!LEPUS_IsObject(item)) return true;
  if (wasm_unlikely(!LEPUS_IsObject(node_obj))) return false;
  void* ptr = LEPUS_VALUE_GET_PTR(item);
  if (ptr == LEPUS_VALUE_GET_PTR(node_obj)) return true;
  const LEPUSClassID cid = GetWasmClassId(WasmQJSClass::kKeepNode);
  auto* node = static_cast<QJSKeepNode*>(LEPUS_GetOpaque(node_obj, cid));
  if (wasm_unlikely(!node)) return false;
  LEPUSRuntime* rt = LEPUS_GetRuntime(ctx);
  const bool gc = LEPUS_IsGCModeRT(rt);
  if (gc) {
    LEPUS_WriteBarrierNoStore(ctx, item);
  }
  pthread_mutex_lock(&node->mutex);
  for (uint32_t i = 0; i < node->count; ++i) {
    if (LEPUS_VALUE_GET_PTR(node->items[i]) == ptr) {
      pthread_mutex_unlock(&node->mutex);
      return true;
    }
  }
  if (node->count == node->cap) {
    if (node->cap > UINT32_MAX / (2 * sizeof(LEPUSValue))) {
      pthread_mutex_unlock(&node->mutex);
      return false;
    }
    const uint32_t new_cap = node->cap ? node->cap * 2 : 4;
    auto* grown = static_cast<LEPUSValue*>(
        std::realloc(node->items, new_cap * sizeof(LEPUSValue)));
    if (!grown) {
      pthread_mutex_unlock(&node->mutex);
      return false;
    }
    node->items = grown;
    node->cap = new_cap;
  }
  node->items[node->count++] = gc ? item : LEPUS_DupValueRT(rt, item);
  pthread_mutex_unlock(&node->mutex);
  return true;
}

bool QJSKeepNodeLink(LEPUSContext* ctx, LEPUSValue src_node,
                     LEPUSValue dst_node, bool symmetric) {
  if (!LEPUS_IsObject(src_node) || !LEPUS_IsObject(dst_node)) return false;
  if (LEPUS_VALUE_GET_PTR(src_node) == LEPUS_VALUE_GET_PTR(dst_node)) {
    return true;
  }
  if (!QJSKeepNodeAddItem(ctx, src_node, dst_node)) return false;
  if (symmetric && !QJSKeepNodeAddItem(ctx, dst_node, src_node)) return false;
  return true;
}

QJSWasmWrapperBase::QJSWasmWrapperBase(LEPUSRuntime* rt, LEPUSValue wasm_root,
                                       wasm::WasmStoreOwner* store_owner,
                                       LifecycleFn lifecycle_fn)
    : store_owner_(store_owner),
      lifecycle_fn_(lifecycle_fn),
      wasm_root_(LEPUS_IsGCModeRT(rt) ? wasm_root
                                      : LEPUS_DupValueRT(rt, wasm_root)) {
  if (store_owner_) {
    wasm::WasmStoreOwner::Retain(store_owner_);
    store_owner_->LinkHandle(&tracked_, this, SharedDetachOnExit);
  }
}

QJSWasmWrapperBase::~QJSWasmWrapperBase() {
  UnlinkAndDetach();
  pthread_mutex_destroy(&keep_mutex_);
}

void QJSWasmWrapperBase::UnlinkAndDetach(LEPUSRuntime* rt) {
  if (store_owner_) {
    store_owner_->UnlinkHandle(&tracked_);
  }
  DetachNative(rt);
}

void QJSWasmWrapperBase::DetachNative(LEPUSRuntime* rt) {
  if (!native_detached_) {
    native_detached_ = true;
    if (lifecycle_fn_) lifecycle_fn_(this, rt, false);
  }
  wasm::WasmStoreOwner::Release(store_owner_);
}

void QJSWasmWrapperBase::DestroySelf(LEPUSRuntime* rt) {
  if (lifecycle_fn_) {
    lifecycle_fn_(this, rt, true);
  } else {
    delete this;
  }
}

void QJSWasmWrapperBase::SharedDetachOnExit(wasm::WasmTrackedHandle* handle,
                                            void* exit_ctx) {
  auto* self = static_cast<QJSWasmWrapperBase*>(handle->owner_object);
  LEPUSRuntime* rt =
      exit_ctx ? LEPUS_GetRuntime(static_cast<LEPUSContext*>(exit_ctx))
               : nullptr;
  self->DetachNative(rt);
  if (rt) {
    self->ReleaseRoot(rt);
  }
}

void QJSWasmWrapperBase::ReleaseRoot(LEPUSRuntime* rt) {
  pthread_mutex_lock(&keep_mutex_);
  LEPUSValue root = wasm_root_;
  wasm_root_ = LEPUS_UNDEFINED;
  LEPUSValue node = keep_node_;
  keep_node_ = LEPUS_UNDEFINED;
  pthread_mutex_unlock(&keep_mutex_);

  if (rt && !LEPUS_IsGCModeRT(rt)) {
    if (!LEPUS_IsUndefined(root)) {
      LEPUS_FreeValueRT(rt, root);
    }
    if (!LEPUS_IsUndefined(node)) {
      LEPUS_FreeValueRT(rt, node);
    }
  }
}

void QJSWasmWrapperBase::MarkRoot(LEPUSRuntime* rt, LEPUS_MarkFunc* mark_func,
                                  uint64_t trace_tool) const {
  pthread_mutex_lock(&keep_mutex_);
  LEPUSValue root = wasm_root_;
  LEPUSValue node = keep_node_;
  pthread_mutex_unlock(&keep_mutex_);
  if (!LEPUS_IsUndefined(root)) {
    LEPUS_MarkValue(rt, root, mark_func, trace_tool);
  }
  if (!LEPUS_IsUndefined(node)) {
    LEPUS_MarkValue(rt, node, mark_func, trace_tool);
  }
}

bool QJSWasmWrapperBase::HasKeepNode() const {
  pthread_mutex_lock(&keep_mutex_);
  const bool has = !LEPUS_IsUndefined(keep_node_);
  pthread_mutex_unlock(&keep_mutex_);
  return has;
}

LEPUSValue QJSWasmWrapperBase::keep_node() const {
  pthread_mutex_lock(&keep_mutex_);
  LEPUSValue node = keep_node_;
  pthread_mutex_unlock(&keep_mutex_);
  return node;
}

bool QJSWasmWrapperBase::EnsureKeepNode(LEPUSContext* ctx) {
  if (HasKeepNode()) return true;
  LEPUSValue created = NewQJSKeepNodeObject(ctx);
  if (LEPUS_IsException(created)) return false;
  if (LEPUS_IsGCMode(ctx)) {
    LEPUS_WriteBarrierNoStore(ctx, created);
  }
  pthread_mutex_lock(&keep_mutex_);
  if (LEPUS_IsUndefined(keep_node_)) {
    keep_node_ = created;
    created = LEPUS_UNDEFINED;
  }
  pthread_mutex_unlock(&keep_mutex_);
  if (!LEPUS_IsUndefined(created)) {
    FreeValueIfRC(ctx, created);
  }
  return true;
}

void QJSWasmWrapperBase::BindKeepNode(LEPUSContext* ctx,
                                      LEPUSValueConst node_obj) {
  if (!LEPUS_IsObject(node_obj)) return;
  if (LEPUS_IsGCMode(ctx)) {
    LEPUS_WriteBarrierNoStore(ctx, node_obj);
  }
  LEPUSValue retained = DupValueIfRC(ctx, node_obj);
  LEPUSValue old_node = LEPUS_UNDEFINED;
  pthread_mutex_lock(&keep_mutex_);
  old_node = keep_node_;
  keep_node_ = retained;
  pthread_mutex_unlock(&keep_mutex_);
  if (!LEPUS_IsUndefined(old_node)) {
    FreeValueIfRC(ctx, old_node);
  }
}

bool QJSWasmWrapperBase::AddKeepItem(LEPUSContext* ctx, LEPUSValueConst item) {
  if (!LEPUS_IsObject(item)) return true;
  if (!EnsureKeepNode(ctx)) return false;
  LEPUSValue node = keep_node();
  HandleScope scope(ctx, &node, HANDLE_TYPE_LEPUS_VALUE);
  return QJSKeepNodeAddItem(ctx, node, item);
}

bool QJSWasmWrapperBase::LinkKeepNodeTo(LEPUSContext* ctx,
                                        QJSWasmWrapperBase& target,
                                        bool symmetric) {
  if (&target == this) return true;
  if (!EnsureKeepNode(ctx)) return false;
  LEPUSValue src = keep_node();
  HandleScope scope(ctx, &src, HANDLE_TYPE_LEPUS_VALUE);
  if (!target.EnsureKeepNode(ctx)) return false;
  LEPUSValue dst = target.keep_node();
  scope.PushHandle(&dst, HANDLE_TYPE_LEPUS_VALUE);
  return QJSKeepNodeLink(ctx, src, dst, symmetric);
}

bool JSSafeNewClass(LEPUSContext* ctx, LEPUSClassID class_id,
                    const LEPUSClassDef* class_def) {
  LEPUSRuntime* rt = LEPUS_GetRuntime(ctx);
  return !LEPUS_IsRegisteredClass(rt, class_id) &&
         LEPUS_NewClass(rt, class_id, class_def) != 0;
}

WASM_MINSIZE bool RegisterWasmClass(
    LEPUSContext* ctx, LEPUSValueConst wasm_root, WasmQJSClass kind,
    const char* class_name, const char* ctor_name, LEPUSCFunction* ctor_fn,
    const LEPUSCFunctionListEntry* proto_funcs, size_t proto_func_count,
    const LEPUSCFunctionListEntry* static_funcs, size_t static_func_count,
    LEPUSClassGCMark* custom_mark) {
  const LEPUSClassID cid = GetWasmClassId(kind);
  LEPUSClassDef def = {
      .class_name = class_name,
      .finalizer = WasmWrapperFinalizer,
      .gc_mark = custom_mark ? custom_mark : WasmWrapperGCMark};
  if (JSSafeNewClass(ctx, cid, &def)) return false;

  LEPUSValue proto = LEPUS_NewObject(ctx);
  if (LEPUS_IsException(proto)) return false;
  HandleScope scope(ctx, &proto, HANDLE_TYPE_LEPUS_VALUE);
  if (proto_funcs && proto_func_count > 0) {
    LEPUS_SetPropertyFunctionList(ctx, proto, proto_funcs,
                                  static_cast<int>(proto_func_count));
  }
  LEPUS_SetClassProto(ctx, cid, proto);

  LEPUSValue ctor = LEPUS_NewCFunction2(ctx, ctor_fn, ctor_name, 1,
                                        LEPUS_CFUNC_constructor, 0);
  if (LEPUS_IsException(ctor)) return false;
  scope.PushHandle(&ctor, HANDLE_TYPE_LEPUS_VALUE);

  const int rw_cfg = LEPUS_PROP_WRITABLE | LEPUS_PROP_CONFIGURABLE;
  if (LEPUS_DefinePropertyValueStr(ctx, ctor, "prototype",
                                   DupValueIfRC(ctx, proto), rw_cfg) <= 0 ||
      LEPUS_DefinePropertyValueStr(ctx, proto, "constructor",
                                   DupValueIfRC(ctx, ctor), rw_cfg) <= 0 ||
      LEPUS_DefinePropertyValueStr(ctx, ctor, kPrivateWasmRootProp,
                                   DupValueIfRC(ctx, wasm_root), 0) <= 0) {
    FreeValueIfRC(ctx, ctor);
    return false;
  }
  if (static_funcs && static_func_count > 0) {
    LEPUS_SetPropertyFunctionList(ctx, ctor, static_funcs,
                                  static_cast<int>(static_func_count));
  }
  return LEPUS_DefinePropertyValueStr(ctx, wasm_root, ctor_name, ctor, rw_cfg) >
         0;
}

QJSEnv* RequireConstructorEnv(LEPUSContext* ctx, LEPUSValueConst new_target,
                              const char* code) {
  if (!LEPUS_IsObject(new_target)) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     "Constructor requires 'new'");
    return nullptr;
  }
  LEPUSValue root_val =
      LEPUS_GetPropertyStr(ctx, new_target, kPrivateWasmRootProp);
  if (LEPUS_IsException(root_val)) return nullptr;
  QJSEnv* env = QJSWebAssembly::GetEnvFromRoot(root_val);
  FreeValueIfRC(ctx, root_val);
  if (!env) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     "Constructor requires 'new'");
    return nullptr;
  }
  if (wasm_unlikely(!LEPUS_IsObject(env->wasm_root()))) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     "WebAssembly context is not active");
    return nullptr;
  }
  return env;
}

LEPUSValue NewWasmWrapperObject(LEPUSContext* ctx, QJSEnv* env,
                                WasmQJSClass kind, const char* code) {
  if (wasm_unlikely(!env || !LEPUS_IsObject(env->wasm_root()))) {
    return ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                            "WebAssembly context is not active");
  }
  return LEPUS_NewObjectClass(ctx, GetWasmClassId(kind));
}

bool JSValueGetInt32(LEPUSContext* ctx, LEPUSValue js_val, int32_t* res) {
  if (LEPUS_VALUE_IS_INT(js_val)) {
    *res = LEPUS_VALUE_GET_INT(js_val);
    return true;
  }
  double num = 0;
  if (LEPUS_ToFloat64(ctx, &num, js_val) < 0) return false;
  if (!std::isfinite(num) || num > std::numeric_limits<int32_t>::max() ||
      num < std::numeric_limits<int32_t>::min()) {
    return false;
  }
  *res = static_cast<int32_t>(num);
  return true;
}

LEPUSValue ThrowIfException(LEPUSContext* ctx, ErrorTypes err, const char* code,
                            const char* msg) {
  return ThrowFormattedError(ctx, err, code, msg);
}

}  // namespace primjs::qjs
