// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_ext_api.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "common/messages.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"
#include "qjs/qjs_wasm.h"
#include "qjs/qjs_wasm_module.h"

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

constexpr int kHiddenProp = LEPUS_PROP_WRITABLE | LEPUS_PROP_CONFIGURABLE;

constexpr uint32_t ErrorSlot(ErrorTypes type) {
  return kCompileErrorCtor + static_cast<uint32_t>(type) -
         static_cast<uint32_t>(ErrorTypes::kCompileError);
}

constexpr uint32_t WrapperProtoSlot(WasmQJSClass kind) {
  return kModuleProto + static_cast<uint32_t>(kind) -
         static_cast<uint32_t>(WasmQJSClass::kModule);
}
static_assert(ErrorSlot(ErrorTypes::kRuntimeError) == kRuntimeErrorCtor);
static_assert(WrapperProtoSlot(WasmQJSClass::kFunction) == kFunctionProto);

// What PublishConstructor() keeps on `ctor`. The property is permanent, so the
// result lives as long as `ctor` does.
LEPUSValueConst GetOwnRoot(LEPUSContext* ctx, LEPUSValueConst ctor) {
  LEPUSValue root = LEPUS_GetPropertyStr(ctx, ctor, kPrivateWasmRootProp);
  FreeValueIfRC(ctx, root);
  return root;
}

// The prototype of an error constructor is Error, but scripts can change that,
// so the Error it extends is also kept under kPrivateWasmRootProp. The caller's
// context is irrelevant, and a plain call constructs like `new` does.
WASM_MINSIZE LEPUSValue CallErrorConstructor(LEPUSContext* ctx,
                                             LEPUSValueConst func_obj,
                                             LEPUSValueConst this_val, int argc,
                                             LEPUSValueConst* argv, int flags) {
  return LEPUS_CallConstructor2(
      ctx, GetOwnRoot(ctx, func_obj),
      (flags & LEPUS_CALL_FLAG_CONSTRUCTOR) != 0 ? this_val : func_obj, argc,
      argv);
}

enum { kRoot, kText, kConsole, kWarn, kReportCount };

// Reports that `v[kRoot]`, the namespace or `Module`, lacks `atom`. The console
// is whatever a script or host installed. It may throw, which is left pending,
// and may release any context but `ctx`.
WASM_MINSIZE void ReportUnsupported(LEPUSContext* ctx,
                                    ValueScope<kReportCount>& scope,
                                    JSAtom atom) noexcept {
  auto& v = scope.v;
  v[kText] = LEPUS_AtomToValue(ctx, atom);
  const bool on_module = LEPUS_IsFunction(ctx, v[kRoot]);
  if (on_module) scope.Get(kRoot, v[kRoot], kPrivateWasmRootProp);
  QJSEnv* env = QJSWebAssembly::GetEnvFromRoot(v[kRoot]);
  // Symbols do not convert.
  const char* name = env ? LEPUS_ToCString(ctx, v[kText]) : nullptr;
  if (!name) return;
  wasm::UnsupportedApiTracker& tracker = env->unsupported_apis();
  char message[wasm::UnsupportedApiTracker::kMessageSize];
  const bool is_news = tracker.RecordAndLogNative(on_module, name, message);
  FreeCStringIfRC(ctx, name);
  if (!is_news) return;

  tracker.in_console = true;
  scope.Set(kText, LEPUS_NewString(ctx, message));
  // Without a console, these lookups and the call just throw.
  v[kConsole] = LEPUS_GetGlobalObject(ctx);
  scope.Get(kConsole, v[kConsole], "console");
  if (!LEPUS_IsFunction(ctx, scope.Get(kWarn, v[kConsole], "warn"))) {
    scope.Get(kWarn, v[kConsole], "error");
  }
  FreeValueIfRC(ctx, LEPUS_Call(ctx, v[kWarn], v[kConsole], 1, &v[kText]));
  env = QJSWebAssembly::GetEnvFromRoot(v[kRoot]);
  if (env) env->unsupported_apis().in_console = false;
}

// The engine calls this once it has not found `atom` on `obj` itself.
WASM_MINSIZE LEPUSValue GetMissingProperty(LEPUSContext* ctx,
                                           LEPUSValueConst obj, JSAtom atom,
                                           LEPUSValueConst receiver) noexcept {
  // User code may drop the last other reference.
  ValueScope<kReportCount> scope(ctx);
  auto& v = scope.v;
  v[kRoot] = DupValueIfRC(ctx, obj);
  LEPUSValueConst proto = LEPUS_GetPrototype(ctx, obj);
  if (LEPUS_IsObject(proto)) {
    LEPUSValue value = LEPUS_GetPropertyInternal(ctx, proto, atom, receiver, 0);
    if (!LEPUS_IsUndefined(value)) return value;
  }
  if (LEPUS_HasProperty(ctx, v[kRoot], atom) == 0) {
    ReportUnsupported(ctx, scope, atom);
  }
  // Reporting must not turn the read into a throw.
  FreeValueIfRC(ctx, LEPUS_GetException(ctx));
  return LEPUS_UNDEFINED;
}

// Makes `ctor` a constructor, wires `ctor.prototype` (immutable) and
// `proto.constructor`, keeps `retained` on the constructor, and adds it to
// `wasm_root` as `name`.
WASM_MINSIZE bool PublishConstructor(LEPUSContext* ctx,
                                     LEPUSValueConst wasm_root,
                                     const char* name, LEPUSValueConst ctor,
                                     LEPUSValueConst proto,
                                     LEPUSValueConst retained) {
  LEPUS_SetConstructorBit(ctx, ctor, true);
  return DefineValue(ctx, ctor, "prototype", proto, 0) &&
         DefineValue(ctx, proto, "constructor", ctor, kHiddenProp) &&
         DefineValue(ctx, ctor, kPrivateWasmRootProp, retained, 0) &&
         DefineValue(ctx, wasm_root, name, ctor, kHiddenProp);
}

// The values RegisterWasmIntrinsics() works on.
enum {
  kGlobal,
  kError,
  kErrorProto,
  kEmpty,
  kName,
  kProto,
  kCtor,
  kView,
  kViewProto,
  kIntrinsicCount
};

// Leaves the slots undefined when the realm has no DataView.
bool AddViewGetters(LEPUSContext* ctx, QJSEnv* env,
                    ValueScope<kIntrinsicCount>& scope) {
  static constexpr char kNames[][11] = {"byteOffset", "byteLength", "buffer"};
  if (!LEPUS_IsObject(scope.Get(kView, scope.v[kGlobal], "DataView"))) {
    return !LEPUS_IsException(scope.v[kView]);
  }
  scope.Get(kViewProto, scope.v[kView], "prototype");
  for (uint32_t i = 0; i < countof(kNames); ++i) {
    HandleScope atom_scope(ctx);
    const JSAtom atom = LEPUS_NewAtom(ctx, kNames[i]);
    atom_scope.PushLEPUSAtom(atom);
    LEPUSPropertyDescriptor desc;
    const int found =
        LEPUS_GetOwnProperty(ctx, &desc, scope.v[kViewProto], atom);
    if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeAtom(ctx, atom);
    if (found <= 0) return found == 0;
    FreeValueIfRC(ctx, desc.value);
    FreeValueIfRC(ctx, desc.setter);
    env->SetSlot(kViewByteOffsetGetter + i, desc.getter);
  }
  return true;
}

struct QJSKeepNode {
  pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  LEPUSValue* items = nullptr;
  uint32_t count = 0;
  uint32_t cap = 0;
};

QJSKeepNode* GetKeepNode(LEPUSValueConst obj) {
  return static_cast<QJSKeepNode*>(
      LEPUS_GetOpaque(obj, GetWasmClassId(WasmQJSClass::kKeepNode)));
}

void KeepNodeFinalizer(LEPUSRuntime* rt, LEPUSValue obj) {
  QJSKeepNode* node = GetKeepNode(obj);
  if (!node) return;
  LEPUS_SetOpaque(obj, nullptr);
  pthread_mutex_destroy(&node->mutex);
  if (!LEPUS_IsGCModeRT(rt)) {
    for (uint32_t i = 0; i < node->count; ++i) {
      LEPUS_FreeValueRT(rt, node->items[i]);
    }
  }
  std::free(node->items);
  delete node;
}

WASM_MINSIZE_HOT void KeepNodeGCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                                     LEPUS_MarkFunc* mark_func,
                                     uint64_t trace_tool) {
  QJSKeepNode* node = GetKeepNode(obj);
  if (!node) return;
  // Marking may reach another node at once, so it runs on copies, unlocked.
  // Items are only ever appended, so offsets stay valid between chunks.
  LEPUSValue chunk[16];
  for (uint32_t off = 0;; off += countof(chunk)) {
    uint32_t n = 0;
    pthread_mutex_lock(&node->mutex);
    for (; n < countof(chunk) && off + n < node->count; ++n) {
      chunk[n] = node->items[off + n];
    }
    pthread_mutex_unlock(&node->mutex);
    if (n == 0) break;
    for (uint32_t i = 0; i < n; ++i) {
      LEPUS_MarkValue(rt, chunk[i], mark_func, trace_tool);
    }
  }
}
}  // namespace

LEPUSClassExoticMethods g_unsupported_api_exotic = {
    .get_property = GetMissingProperty,
};

WASM_MINSIZE_HOT void FreeValueIfRC(LEPUSContext* ctx, LEPUSValue v) {
  LEPUSRuntime* rt = LEPUS_GetRuntime(ctx);
  if (!LEPUS_IsGCModeRT(rt)) LEPUS_FreeValueRT(rt, v);
}

void FreeCStringIfRC(LEPUSContext* ctx, const char* text) {
  if (text && !LEPUS_IsGCMode(ctx)) LEPUS_FreeCString(ctx, text);
}

WASM_MINSIZE_HOT LEPUSValue DupValueIfRC(LEPUSContext* ctx, LEPUSValueConst v) {
  LEPUSRuntime* rt = LEPUS_GetRuntime(ctx);
  return LEPUS_IsGCModeRT(rt) ? v : LEPUS_DupValueRT(rt, v);
}

bool DefineValue(LEPUSContext* ctx, LEPUSValueConst object, const char* name,
                 LEPUSValueConst value, int flags) {
  return LEPUS_DefinePropertyValueStr(ctx, object, name,
                                      DupValueIfRC(ctx, value), flags) > 0;
}

WASM_MINSIZE ValueScopeBase::ValueScopeBase(LEPUSContext* ctx,
                                            LEPUSValue* values, int count)
    : ctx_(ctx), values_(values), count_(count), scope_(ctx) {
  for (int i = 0; i < count; ++i) values[i] = LEPUS_UNDEFINED;
  scope_.PushLEPUSValueArrayHandle(values, count, false);
}

WASM_MINSIZE ValueScopeBase::~ValueScopeBase() {
  for (int i = 0; i < count_; ++i) FreeValueIfRC(ctx_, values_[i]);
}

WASM_MINSIZE LEPUSValueConst ValueScopeBase::Set(int index, LEPUSValue value) {
  LEPUSValue old = values_[index];
  values_[index] = value;
  FreeValueIfRC(ctx_, old);
  return value;
}

WASM_MINSIZE LEPUSValueConst ValueScopeBase::Get(int index,
                                                 LEPUSValueConst object,
                                                 const char* property) {
  return Set(index, LEPUS_GetPropertyStr(ctx_, object, property));
}

WASM_MINSIZE ScopedValue::ScopedValue(LEPUSContext* ctx, LEPUSValueConst object,
                                      const char* property)
    : ValueScopeBase(ctx, &value, 1) {
  Get(0, object, property);
}

WASM_MINSIZE bool RegisterWasmIntrinsics(LEPUSContext* ctx, QJSEnv* env,
                                         LEPUSValueConst wasm_root) {
  LEPUSClassDef def = {.class_name = "WebAssembly.KeepNode",
                       .finalizer = KeepNodeFinalizer,
                       .gc_mark = KeepNodeGCMark};
  if (JSSafeNewClass(ctx, WasmQJSClass::kKeepNode, &def)) return false;
  def = {.class_name = "WebAssembly.Error", .call = CallErrorConstructor};
  if (JSSafeNewClass(ctx, WasmQJSClass::kErrorConstructor, &def)) return false;
  def.class_name = "WebAssembly.Module";
  def.call = QJSWasmModule::CallConstructor;
  def.exotic = &g_unsupported_api_exotic;
  if (JSSafeNewClass(ctx, WasmQJSClass::kModuleConstructor, &def)) return false;

  ValueScope<kIntrinsicCount> scope(ctx);
  auto& v = scope.v;
  v[kGlobal] = LEPUS_GetGlobalObject(ctx);
  scope.Get(kError, v[kGlobal], "Error");
  if (!LEPUS_IsConstructor(ctx, v[kError])) return false;
  scope.Get(kErrorProto, v[kError], "prototype");
  v[kEmpty] = LEPUS_NewString(ctx, "");
  for (uint32_t slot = kCompileErrorCtor; slot <= kRuntimeErrorCtor; ++slot) {
    const char* name = ErrorTypeName(static_cast<ErrorTypes>(
        static_cast<uint32_t>(ErrorTypes::kCompileError) + slot));
    scope.Set(kName, LEPUS_NewString(ctx, name));
    scope.Set(kProto, LEPUS_NewObjectProto(ctx, v[kErrorProto]));
    scope.Set(kCtor, LEPUS_NewObjectProtoClass(
                         ctx, v[kError],
                         GetWasmClassId(WasmQJSClass::kErrorConstructor)));
    for (LEPUSValueConst value : v) {
      if (LEPUS_IsException(value)) return false;
    }
    env->SetSlot(slot, DupValueIfRC(ctx, v[kCtor]));
    if (!DefineValue(ctx, v[kCtor], "length", LEPUS_NewInt32(ctx, 1),
                     LEPUS_PROP_CONFIGURABLE) ||
        !DefineValue(ctx, v[kCtor], "name", v[kName],
                     LEPUS_PROP_CONFIGURABLE) ||
        !DefineValue(ctx, v[kProto], "name", v[kName], kHiddenProp) ||
        !DefineValue(ctx, v[kProto], "message", v[kEmpty], kHiddenProp) ||
        !PublishConstructor(ctx, wasm_root, name, v[kCtor], v[kProto],
                            v[kError])) {
      return false;
    }
  }
  return AddViewGetters(ctx, env, scope);
}

void EnsureWasmQJSClassIds() {
  pthread_once(&g_class_ids_once, InitAllWasmClassIds);
}

namespace {
QJSWasmWrapperBase* GetWrapper(LEPUSValueConst obj) {
  void* opaque = nullptr;
  for (auto i = static_cast<size_t>(WasmQJSClass::kModule);
       !opaque && i <= static_cast<size_t>(WasmQJSClass::kFunction); ++i) {
    opaque = LEPUS_GetOpaque(obj, g_wasm_qjs_class_ids[i]);
  }
  return static_cast<QJSWasmWrapperBase*>(opaque);
}
}  // namespace

void WasmWrapperFinalizer(LEPUSRuntime* rt, LEPUSValue obj) {
  QJSWasmWrapperBase* wrapper = GetWrapper(obj);
  if (!wrapper) return;
  LEPUS_SetOpaque(obj, nullptr);
  wrapper->UnlinkAndDetach(rt);
  wrapper->ReleaseRoot(rt);
  wrapper->DestroySelf(rt);
}

void WasmWrapperGCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                       LEPUS_MarkFunc* mark_func, uint64_t trace_tool) {
  LockQJSEnvMark();
  QJSWasmWrapperBase* wrapper = GetWrapper(obj);
  UnlockQJSEnvMark();
  if (wrapper) wrapper->MarkRoot(rt, mark_func, trace_tool);
}

LEPUSValue NewQJSKeepNodeObject(LEPUSContext* ctx) {
  const LEPUSClassID cid = GetWasmClassId(WasmQJSClass::kKeepNode);
  LEPUSValue obj = LEPUS_NewObjectClass(ctx, cid);
  if (LEPUS_IsException(obj)) return LEPUS_EXCEPTION;
  LEPUS_SetOpaque(obj, new QJSKeepNode());
  return obj;
}

bool QJSKeepNodeAddItem(LEPUSContext* ctx, LEPUSValue node_obj,
                        LEPUSValueConst item) {
  if (!LEPUS_IsObject(item)) return true;
  void* ptr = LEPUS_VALUE_GET_PTR(item);
  if (ptr == LEPUS_VALUE_GET_PTR(node_obj)) return true;
  QJSKeepNode* node = GetKeepNode(node_obj);
  if (wasm_unlikely(!node)) return false;
  LEPUSRuntime* rt = LEPUS_GetRuntime(ctx);
  const bool gc = LEPUS_IsGCModeRT(rt);
  if (gc) {
    LEPUS_WriteBarrierNoStore(ctx, item);
  }
  bool ok = true;
  pthread_mutex_lock(&node->mutex);
  uint32_t i = 0;
  while (i < node->count && LEPUS_VALUE_GET_PTR(node->items[i]) != ptr) ++i;
  if (i == node->count) {
    if (i == node->cap) {
      const uint32_t new_cap = i ? i * 2 : 4;
      void* grown =
          i > UINT32_MAX / (2 * sizeof(LEPUSValue))
              ? nullptr
              : std::realloc(node->items, new_cap * sizeof(LEPUSValue));
      ok = grown != nullptr;
      if (ok) {
        node->items = static_cast<LEPUSValue*>(grown);
        node->cap = new_cap;
      }
    }
    if (ok) node->items[node->count++] = gc ? item : LEPUS_DupValueRT(rt, item);
  }
  pthread_mutex_unlock(&node->mutex);
  return ok;
}

bool QJSKeepNodeLink(LEPUSContext* ctx, LEPUSValue src_node,
                     LEPUSValue dst_node, bool symmetric) {
  return LEPUS_IsObject(dst_node) &&
         QJSKeepNodeAddItem(ctx, src_node, dst_node) &&
         (!symmetric || QJSKeepNodeAddItem(ctx, dst_node, src_node));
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
    lifecycle_fn_(this, rt, false);
  }
  wasm::WasmStoreOwner::Release(store_owner_);
}

void QJSWasmWrapperBase::DestroySelf(LEPUSRuntime* rt) {
  lifecycle_fn_(this, rt, true);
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
    LEPUS_FreeValueRT(rt, root);
    LEPUS_FreeValueRT(rt, node);
  }
}

void QJSWasmWrapperBase::MarkRoot(LEPUSRuntime* rt, LEPUS_MarkFunc* mark_func,
                                  uint64_t trace_tool) const {
  pthread_mutex_lock(&keep_mutex_);
  LEPUSValue root = wasm_root_;
  LEPUSValue keep = keep_node_;
  pthread_mutex_unlock(&keep_mutex_);
  LEPUS_MarkValue(rt, root, mark_func, trace_tool);
  LEPUS_MarkValue(rt, keep, mark_func, trace_tool);
}

bool QJSWasmWrapperBase::HasKeepNode() const {
  return !LEPUS_IsUndefined(keep_node());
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
  BindKeepNode(ctx, created);
  FreeValueIfRC(ctx, created);
  return true;
}

void QJSWasmWrapperBase::BindKeepNode(LEPUSContext* ctx,
                                      LEPUSValueConst node_obj) {
  if (!LEPUS_IsObject(node_obj)) return;
  if (LEPUS_IsGCMode(ctx)) {
    LEPUS_WriteBarrierNoStore(ctx, node_obj);
  }
  LEPUSValue retained = DupValueIfRC(ctx, node_obj);
  pthread_mutex_lock(&keep_mutex_);
  LEPUSValue old_node = keep_node_;
  keep_node_ = retained;
  pthread_mutex_unlock(&keep_mutex_);
  FreeValueIfRC(ctx, old_node);
}

bool QJSWasmWrapperBase::AddKeepItem(LEPUSContext* ctx, LEPUSValueConst item) {
  return !LEPUS_IsObject(item) ||
         (EnsureKeepNode(ctx) && QJSKeepNodeAddItem(ctx, keep_node(), item));
}

bool QJSWasmWrapperBase::LinkKeepNodeTo(LEPUSContext* ctx,
                                        QJSWasmWrapperBase& target,
                                        bool symmetric) {
  // Each node stays reachable through its wrapper.
  return &target == this ||
         (EnsureKeepNode(ctx) && target.EnsureKeepNode(ctx) &&
          QJSKeepNodeLink(ctx, keep_node(), target.keep_node(), symmetric));
}

bool JSSafeNewClass(LEPUSContext* ctx, WasmQJSClass kind,
                    const LEPUSClassDef* class_def) {
  LEPUSRuntime* rt = LEPUS_GetRuntime(ctx);
  const LEPUSClassID class_id = GetWasmClassId(kind);
  return !LEPUS_IsRegisteredClass(rt, class_id) &&
         LEPUS_NewClass(rt, class_id, class_def) != 0;
}

WASM_MINSIZE bool RegisterWasmClass(
    LEPUSContext* ctx, LEPUSValueConst wasm_root, WasmQJSClass kind,
    const char* class_name, LEPUSCFunction* ctor_fn,
    const LEPUSCFunctionListEntry* proto_funcs, size_t proto_func_count,
    const LEPUSCFunctionListEntry* static_funcs, size_t static_func_count,
    LEPUSClassGCMark* gc_mark) {
  LEPUSClassDef def = {.class_name = class_name,
                       .finalizer = WasmWrapperFinalizer,
                       .gc_mark = gc_mark};
  if (JSSafeNewClass(ctx, kind, &def)) return false;

  LEPUSValue proto = LEPUS_NewObject(ctx);
  if (LEPUS_IsException(proto)) return false;
  // The env keeps `proto` alive from here on.
  QJSEnv* env = QJSWebAssembly::GetEnvFromRoot(wasm_root);
  env->SetSlot(WrapperProtoSlot(kind), proto);
  LEPUS_SetPropertyFunctionList(ctx, proto, proto_funcs,
                                static_cast<int>(proto_func_count));

  const char* ctor_name = class_name + sizeof("WebAssembly.") - 1;
  ValueScope<1> scope(ctx);
  LEPUSValue& ctor = scope.v[0];
  ctor = ctor_fn ? LEPUS_NewCFunction2(ctx, ctor_fn, ctor_name, 1,
                                       LEPUS_CFUNC_constructor, 0)
                 : LEPUS_NewObjectProtoClass(
                       ctx, env->slot(kFunctionProto),
                       GetWasmClassId(WasmQJSClass::kModuleConstructor));
  if (LEPUS_IsException(ctor)) return false;
  LEPUS_SetPropertyFunctionList(ctx, ctor, static_funcs,
                                static_cast<int>(static_func_count));
  return PublishConstructor(ctx, wasm_root, ctor_name, ctor, proto, wasm_root);
}

WASM_MINSIZE LEPUSValue ThrowInactive(LEPUSContext* ctx, const char* code) {
  return ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                          "WebAssembly context is not active");
}

WASM_MINSIZE QJSEnv* ActiveEnv(LEPUSValueConst wasm_root) {
  QJSEnv* env = QJSWebAssembly::GetEnvFromRoot(wasm_root);
  return env && env->IsActive() ? env : nullptr;
}

WASM_MINSIZE QJSEnv* RequireActiveEnv(LEPUSContext* ctx,
                                      LEPUSValueConst wasm_root,
                                      const char* code) {
  QJSEnv* env = ActiveEnv(wasm_root);
  if (!env) ThrowInactive(ctx, code);
  return env;
}

LEPUSValue NewWasmWrapperObject(LEPUSContext* ctx, QJSEnv* env,
                                WasmQJSClass kind, const char* code) {
  if (wasm_unlikely(LEPUS_IsUndefined(env->wasm_root()))) {
    return ThrowInactive(ctx, code);
  }
  return LEPUS_NewObjectProtoClass(
      env->js_ctx(), env->slot(WrapperProtoSlot(kind)), GetWasmClassId(kind));
}

WASM_MINSIZE_HOT bool JSValueToUint32(LEPUSContext* ctx, LEPUSValueConst value,
                                      const char* code, uint32_t* out) {
  double number = 0;
  if (LEPUS_ToFloat64(ctx, &number, value) < 0) return false;
  number = std::trunc(number);
  if (!(number >= 0 && number <= std::numeric_limits<uint32_t>::max())) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     ErrorMessages::kNoConvertibleNum_1008);
    return false;
  }
  *out = static_cast<uint32_t>(number);
  return true;
}

WASM_MINSIZE bool ReadLimits(LEPUSContext* ctx, LEPUSValueConst descriptor,
                             const char* code, wasm_limits_t* limits,
                             bool* has_maximum) {
  if (!LEPUS_IsObject(descriptor)) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     ErrorMessages::kDescriptorNeeded_1002);
    return false;
  }
  enum { kInitial, kMaximum, kCount };
  ValueScope<kCount> scope(ctx);
  auto& v = scope.v;
  // A missing `initial` converts to NaN, which is out of range.
  scope.Get(kInitial, descriptor, "initial");
  if (LEPUS_IsException(v[kInitial]) ||
      !JSValueToUint32(ctx, v[kInitial], code, &limits->min)) {
    return false;
  }
  scope.Get(kMaximum, descriptor, "maximum");
  *has_maximum = !LEPUS_IsUndefined(v[kMaximum]);
  if (!*has_maximum) return true;
  if (LEPUS_IsException(v[kMaximum]) ||
      !JSValueToUint32(ctx, v[kMaximum], code, &limits->max)) {
    return false;
  }
  if (limits->max < limits->min) {
    ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                     "maximum must not be smaller than initial");
    return false;
  }
  return true;
}

WASM_NOINLINE LEPUSValue ThrowIfException(LEPUSContext* ctx, ErrorTypes err,
                                          const char* code, const char* msg) {
  return ThrowIfException(ctx, err, code, msg, nullptr);
}

WASM_NOINLINE LEPUSValue ThrowIfException(LEPUSContext* ctx, ErrorTypes err,
                                          const char* code, const char* msg,
                                          const QJSEnv* env, const char* detail,
                                          int detail_size) {
  WLOGE("%s: %s: %s%.*s", ErrorTypeName(err), code, msg, detail_size, detail);
  (err == ErrorTypes::kRangeError ? LEPUS_ThrowRangeError
                                  : LEPUS_ThrowTypeError)(
      ctx, "%s: %s%.*s", code, msg, detail_size, detail);
  if (err == ErrorTypes::kTypeError || err == ErrorTypes::kRangeError) {
    return LEPUS_EXCEPTION;
  }
  // The engine cannot throw the other types itself, but has formatted the text.
  enum { kNative, kMessage, kError, kCount };
  ValueScope<kCount> scope(ctx);
  auto& v = scope.v;
  v[kNative] = LEPUS_GetException(ctx);
  scope.Get(kMessage, v[kNative], "message");
  if (LEPUS_IsException(v[kMessage])) return LEPUS_EXCEPTION;
  v[kError] = env ? LEPUS_CallConstructor(ctx, env->slot(ErrorSlot(err)), 1,
                                          &v[kMessage])
                  : LEPUS_NewError(ctx);
  if (LEPUS_IsException(v[kError]) ||
      (!env &&
       !DefineValue(ctx, v[kError], "message", v[kMessage], kHiddenProp))) {
    return LEPUS_EXCEPTION;
  }
  return LEPUS_Throw(ctx, scope.Take(kError));
}

}  // namespace primjs::qjs
