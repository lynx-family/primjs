// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_wasm.h"

#include <pthread.h>

#include "common/wasm_log.h"
#include "common/wasm_store_owner.h"
#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"
#include "qjs/qjs_ext_api.h"
#include "qjs/qjs_wasm_instance.h"
#include "qjs/qjs_wasm_memory.h"
#include "qjs/qjs_wasm_module.h"
#include "qjs/qjs_wasm_table.h"

namespace primjs::qjs {

namespace {
struct ContextRegNode {
  ContextRegNode* next = nullptr;
  LEPUSContext* ctx = nullptr;
  wasm::WasmStoreOwner* store_owner = nullptr;
  QJSEnv* js_env = nullptr;
  bool holds_registry_ref = false;
};

pthread_mutex_t g_context_map_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_once_t g_freed_cb_once = PTHREAD_ONCE_INIT;
ContextRegNode* g_reg_head = nullptr;

ContextRegNode* FindLastContextReg(LEPUSContext* ctx) {
  ContextRegNode* last = nullptr;
  for (ContextRegNode* cur = g_reg_head; cur != nullptr; cur = cur->next) {
    if (cur->ctx == ctx) last = cur;
  }
  return last;
}

void UntrackDeletedStoreOwner(wasm::WasmStoreOwner* owner) {
  pthread_mutex_lock(&g_context_map_mutex);
  ContextRegNode** pp = &g_reg_head;
  while (ContextRegNode* cur = *pp) {
    if (cur->store_owner == owner) {
      *pp = cur->next;
      delete cur;
    } else {
      pp = &cur->next;
    }
  }
  pthread_mutex_unlock(&g_context_map_mutex);
}

void OnContextFreed(LEPUSContext* ctx);
void InstallContextFreedCallback() {
  LEPUS_SetContextFreedCallback(OnContextFreed);
}

void RegisterContextStore(LEPUSContext* ctx, wasm::WasmStoreOwner* owner,
                          QJSEnv* env) {
  pthread_once(&g_freed_cb_once, InstallContextFreedCallback);
  wasm::WasmStoreOwner* previous = nullptr;
  owner->SetBeforeDeleteCallback(UntrackDeletedStoreOwner);
  pthread_mutex_lock(&g_context_map_mutex);
  if (ContextRegNode* last = FindLastContextReg(ctx)) {
    if (last->holds_registry_ref) {
      last->holds_registry_ref = false;
      previous = last->store_owner;
    }
  }
  wasm::WasmStoreOwner::Retain(owner);
  auto* node = new ContextRegNode{nullptr, ctx, owner, env, true};
  ContextRegNode** tail = &g_reg_head;
  while (*tail) tail = &(*tail)->next;
  *tail = node;
  pthread_mutex_unlock(&g_context_map_mutex);

  if (previous) {
    wasm::WasmStoreOwner::RequestReleaseAndConsumeRef(previous);
  }
}

void ClearEnvFromRegistry(QJSEnv* env) {
  if (!env) return;
  pthread_mutex_lock(&g_context_map_mutex);
  for (ContextRegNode* cur = g_reg_head; cur != nullptr; cur = cur->next) {
    if (cur->js_env == env) {
      cur->js_env = nullptr;
    }
  }
  pthread_mutex_unlock(&g_context_map_mutex);
}

// Unlinks the first registration of `ctx`, with a reference to its owner.
ContextRegNode* TakeContextRegistration(LEPUSContext* ctx) {
  pthread_mutex_lock(&g_context_map_mutex);
  ContextRegNode* cur;
  ContextRegNode** pp = &g_reg_head;
  while ((cur = *pp) != nullptr) {
    if (cur->ctx != ctx) {
      pp = &cur->next;
      continue;
    }
    *pp = cur->next;
    if (cur->holds_registry_ref ||
        wasm::WasmStoreOwner::TryRetain(cur->store_owner)) {
      cur->store_owner->SetBeforeDeleteCallback(nullptr);
      break;
    }
    delete cur;
  }
  pthread_mutex_unlock(&g_context_map_mutex);
  return cur;
}

WASM_MINSIZE void OnContextFreed(LEPUSContext* ctx) {
  while (ContextRegNode* cur = TakeContextRegistration(ctx)) {
    wasm::WasmStoreOwner* owner = cur->store_owner;
    QJSEnv* js_env = cur->js_env;
    delete cur;

    owner->SetActiveQJSEnv(nullptr);
    if (js_env) {
      LockQJSEnvMark();
      LEPUSValue root = js_env->raw_wasm_root_object();
      if (QJSWebAssembly::GetEnvFromRoot(root) == js_env) {
        LEPUS_SetOpaque(root, nullptr);
      }
      UnlockQJSEnvMark();
    }
    owner->DrainHandlesOnExit(ctx);
    if (js_env) {
      wasm::WasmStoreOwner* env_owner = js_env->store_owner();
      delete js_env;
      wasm::WasmStoreOwner::Release(env_owner);
    }
    wasm::WasmStoreOwner::RequestReleaseAndConsumeRef(owner);
  }
}
}  // namespace

namespace {
enum NamespaceFn { kValidate, kCompile, kInstantiate, kNamespaceFnCount };

// validate() returns its result or throws. The others return a promise, which
// is settled before that, so draining the job queue is all a host needs for its
// reactions to run.
WASM_MINSIZE LEPUSValue CallNamespaceFn(LEPUSContext* ctx, LEPUSValueConst,
                                        int argc, LEPUSValueConst* argv, int fn,
                                        LEPUSValue* data) {
  static constexpr char kCodes[][26] = {"WebAssembly.validate()",
                                        "WebAssembly.compile()",
                                        "WebAssembly.instantiate()"};
  // The first two are in the order of LEPUS_NewPromiseCapability().
  enum {
    kResolve,
    kReject,
    kPromise,
    kModule,
    kInstance,
    kResult,
    kBuffer,
    kCount
  };
  ValueScope<kCount> scope(ctx);
  auto& v = scope.v;
  if (fn != kValidate) {
    QJSEnv* owner = ActiveEnv(data[0]);
    v[kPromise] =
        LEPUS_NewPromiseCapability(owner ? owner->js_ctx() : ctx, &v[kResolve]);
    if (LEPUS_IsException(v[kPromise])) return LEPUS_EXCEPTION;
  }

  const char* code = kCodes[fn];
  const bool instantiate = fn == kInstantiate;
  LEPUSValueConst source = ArgumentAt(argc, argv, 0);
  LEPUSValueConst imports =
      instantiate ? ArgumentAt(argc, argv, 1) : LEPUS_UNDEFINED;
  const bool from_module = instantiate && QJSWasmModule::FromValue(source);
  wasm::WireBytes bytes;
  QJSEnv* env = from_module ? RequireActiveEnv(ctx, data[0], code)
                            : QJSWasmModule::ReadBytes(
                                  ctx, data[0], source,
                                  ArgumentAt(argc, argv, instantiate ? 2 : 1),
                                  code, v[kBuffer], &bytes);

  v[kResult] = LEPUS_EXCEPTION;
  if (!env ||
      (!from_module && !QJSWasmInstance::CheckImportObject(env, imports))) {
    // The exception is pending.
  } else if (fn == kValidate) {
    wasm_module_t* module = NewWasmModule(env->wasm_store(), bytes);
    if (module) wasm_module_delete(module);
    v[kResult] = LEPUS_NewBool(ctx, module != nullptr);
  } else {
    v[kModule] = from_module ? DupValueIfRC(ctx, source)
                             : QJSWasmModule::Compile(ctx, env, bytes, code);
    if (!instantiate || LEPUS_IsException(v[kModule])) {
      v[kResult] = scope.Take(kModule);
    } else {
      v[kInstance] =
          QJSWasmInstance::Instantiate(ctx, env, v[kModule], imports);
      if (from_module || LEPUS_IsException(v[kInstance])) {
        v[kResult] = scope.Take(kInstance);
      } else {
        env = RequireActiveEnv(ctx, data[0], code);
        v[kResult] = env ? LEPUS_NewObject(env->js_ctx()) : LEPUS_EXCEPTION;
        if (!LEPUS_IsException(v[kResult]) &&
            !(DefineValue(ctx, v[kResult], "module", v[kModule],
                          LEPUS_PROP_C_W_E) &&
              DefineValue(ctx, v[kResult], "instance", v[kInstance],
                          LEPUS_PROP_C_W_E))) {
          scope.Set(kResult, LEPUS_EXCEPTION);
        }
      }
    }
  }
  if (fn == kValidate) return scope.Take(kResult);

  const bool rejected = LEPUS_IsException(v[kResult]);
  if (rejected) v[kResult] = LEPUS_GetException(ctx);
  LEPUSValue settled = LEPUS_Call(ctx, v[rejected ? kReject : kResolve],
                                  LEPUS_UNDEFINED, 1, &v[kResult]);
  if (LEPUS_IsException(settled)) return settled;
  FreeValueIfRC(ctx, settled);
  return scope.Take(kPromise);
}

bool RegisterNamespaceFns(LEPUSContext* ctx, LEPUSValueConst wasm_root) {
  static constexpr char kNames[][12] = {"validate", "compile", "instantiate"};
  static const LEPUSCFunctionListEntry kTag = LEPUS_PROP_STRING_DEF(
      "[Symbol.toStringTag]", "WebAssembly", LEPUS_PROP_CONFIGURABLE);
  LEPUS_SetPropertyFunctionList(ctx, wasm_root, &kTag, 1);
  for (int fn = 0; fn < kNamespaceFnCount; ++fn) {
    enum { kFunc, kName, kCount };
    ValueScope<kCount> scope(ctx);
    auto& v = scope.v;
    v[kFunc] =
        LEPUS_NewCFunctionData(ctx, CallNamespaceFn, 1, fn, 1, &wasm_root);
    // Data-carrying C functions start out with an empty `name`.
    v[kName] = LEPUS_NewString(ctx, kNames[fn]);
    if (LEPUS_IsException(v[kFunc]) || LEPUS_IsException(v[kName]) ||
        !DefineValue(ctx, v[kFunc], "name", v[kName],
                     LEPUS_PROP_CONFIGURABLE) ||
        !DefineValue(ctx, wasm_root, kNames[fn], v[kFunc], LEPUS_PROP_C_W_E)) {
      return false;
    }
  }
  return true;
}
}  // namespace

LEPUSClassID QJSWebAssembly::class_id() {
  return GetWasmClassId(WasmQJSClass::kWebAssembly);
}

QJSEnv* QJSWebAssembly::GetEnvFromRoot(LEPUSValueConst wasm_root) {
  return static_cast<QJSEnv*>(LEPUS_GetOpaque(wasm_root, class_id()));
}

WASM_NOINLINE WASM_MINSIZE void QJSWebAssembly::RegisterWebAssembly(
    LEPUSContext* ctx, std::atomic_bool* ctx_invalid) {
  constexpr const char* code = "Registering WebAssembly";
  constexpr const char* err_msg = "Creating global.WebAssembly failed...";

  if (wasm_unlikely(!ctx)) {
    WLOGE("%s", err_msg);
    return;
  }
#if defined(PRIMJS_WASM_DYNAMIC_C_API)
  if (wasm_unlikely(!wasm::IsWasmCApiBound())) {
    WLOGE("%s", err_msg);
    return;
  }
#endif

  enum { kRoot, kGlobal, kCount };
  ValueScope<kCount> scope(ctx);
  scope.v[kRoot] = CreateWasmObject(ctx);
  LEPUSValueConst wasm_obj = scope.v[kRoot];
  if (LEPUS_IsException(wasm_obj)) return;

  wasm::WasmStoreOwner* store_owner = wasm::WasmStoreOwner::Create();
  if (wasm_unlikely(!store_owner)) {
    WLOGE("%s", err_msg);
    return;
  }
  wasm::WasmStoreOwner::Retain(store_owner);
  wasm::WasmStoreOwner::RequestRelease(store_owner);

  auto* js_env = new QJSEnv(ctx, ctx_invalid, store_owner);
  js_env->SetWasmRoot(wasm_obj);
  store_owner->SetActiveQJSEnv(js_env);
  LockQJSEnvMark();
  LEPUS_SetOpaque(wasm_obj, js_env);
  UnlockQJSEnvMark();

  scope.v[kGlobal] = LEPUS_GetGlobalObject(ctx);
  if (js_env->IsInvalid() || !RegisterWasmIntrinsics(ctx, js_env, wasm_obj) ||
      !RegisterNamespaceFns(ctx, wasm_obj) ||
      !QJSWasmModule::Register(ctx, wasm_obj) ||
      !QJSWasmInstance::Register(ctx, wasm_obj) ||
      !QJSWasmTable::Register(ctx, wasm_obj) ||
      !QJSWasmMemory::Register(ctx, wasm_obj) ||
      !DefineValue(ctx, scope.v[kGlobal], "WebAssembly", wasm_obj,
                   LEPUS_PROP_WRITABLE | LEPUS_PROP_CONFIGURABLE)) {
    Finalize(LEPUS_GetRuntime(ctx), wasm_obj);
    ThrowIfException(ctx, ErrorTypes::kTypeError, code, err_msg);
    return;
  }

  RegisterContextStore(ctx, store_owner, js_env);
}

LEPUSValue QJSWebAssembly::CreateWasmObject(LEPUSContext* ctx) {
  EnsureWasmQJSClassIds();
  static const LEPUSClassDef def = {.class_name = "WebAssembly",
                                    .finalizer = Finalize,
                                    .gc_mark = GCMark,
                                    .exotic = &g_unsupported_api_exotic};
  if (JSSafeNewClass(ctx, WasmQJSClass::kWebAssembly, &def)) {
    return LEPUS_EXCEPTION;
  }
  LEPUSValue prototype = LEPUS_NewObject(ctx);
  if (LEPUS_IsException(prototype)) return prototype;
  HandleScope func_scope(ctx, &prototype, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_SetClassProto(ctx, class_id(), prototype);
  return LEPUS_NewObjectClass(ctx, class_id());
}

void QJSWebAssembly::Finalize(LEPUSRuntime* rt, LEPUSValue obj) {
  (void)rt;
  LockQJSEnvMark();
  auto* js_env = static_cast<QJSEnv*>(LEPUS_GetOpaque(obj, class_id()));
  if (js_env) {
    LEPUS_SetOpaque(obj, nullptr);
  }
  UnlockQJSEnvMark();
  if (!js_env) return;
  ClearEnvFromRegistry(js_env);
  wasm::WasmStoreOwner* owner = js_env->store_owner();
  if (owner && owner->active_qjs_env() == js_env) {
    owner->SetActiveQJSEnv(nullptr);
  }
  delete js_env;
  wasm::WasmStoreOwner::Release(owner);
}

void QJSWebAssembly::GCMark(LEPUSRuntime* rt, LEPUSValueConst obj,
                            LEPUS_MarkFunc* mark_func, uint64_t trace_tool) {
  // RC marking may immediately follow a prototype back into a wrapper.
  QJSEnv::Slots values;
  LockQJSEnvMark();
  QJSEnv* env = GetEnvFromRoot(obj);
  if (env) values = env->SnapshotForMark();
  UnlockQJSEnvMark();
  if (!env) return;
  for (LEPUSValue value : values) {
    LEPUS_MarkValue(rt, value, mark_func, trace_tool);
  }
}

#if defined(QJS_UNITTEST)
int QJSWebAssembly::LivePrismInstancesForTesting() {
  return wasm::WasmStoreOwner::live_instances_for_testing_.load();
}

int QJSWebAssembly::LivePrismModulesForTesting() {
  return wasm::WasmStoreOwner::live_modules_for_testing_.load();
}

void QJSWebAssembly::FailPrismExportAfterForTesting(int exports) {
  wasm::WasmStoreOwner::fail_export_after_for_testing_ = exports;
}

int QJSWebAssembly::GetCurrentPrismRefCountForTesting(LEPUSContext* ctx) {
  pthread_mutex_lock(&g_context_map_mutex);
  ContextRegNode* last = FindLastContextReg(ctx);
  const int count =
      (last && last->store_owner) ? last->store_owner->GetRefCount() : -1;
  pthread_mutex_unlock(&g_context_map_mutex);
  return count;
}

bool QJSWebAssembly::SetCurrentPrismReleaseCountForTesting(
    LEPUSContext* ctx, std::atomic_int* release_count) {
  pthread_mutex_lock(&g_context_map_mutex);
  ContextRegNode* last = FindLastContextReg(ctx);
  if (!last || !last->store_owner) {
    pthread_mutex_unlock(&g_context_map_mutex);
    return false;
  }
  last->store_owner->SetReleaseCountForTesting(release_count);
  pthread_mutex_unlock(&g_context_map_mutex);
  return true;
}

void QJSWebAssembly::InvalidateWasmRootForTesting(LEPUSContext* ctx) {
  pthread_mutex_lock(&g_context_map_mutex);
  ContextRegNode* last = FindLastContextReg(ctx);
  if (last && last->js_env) {
    last->js_env->InvalidateWasmRoot();
  }
  pthread_mutex_unlock(&g_context_map_mutex);
}

void QJSWebAssembly::ResetPrismImportBindingCountersForTesting() {
  wasm::WasmStoreOwner::import_descriptor_enumerations_for_testing_ = 0;
  wasm::WasmStoreOwner::rolled_back_import_functions_for_testing_ = 0;
  wasm::WasmStoreOwner::rolled_back_import_callbacks_for_testing_ = 0;
}

size_t QJSWebAssembly::PrismImportDescriptorEnumerationsForTesting() {
  return wasm::WasmStoreOwner::import_descriptor_enumerations_for_testing_;
}

size_t QJSWebAssembly::PrismRolledBackImportFunctionsForTesting() {
  return wasm::WasmStoreOwner::rolled_back_import_functions_for_testing_;
}

size_t QJSWebAssembly::PrismRolledBackImportCallbackRootsForTesting() {
  return wasm::WasmStoreOwner::rolled_back_import_callbacks_for_testing_;
}

size_t QJSWebAssembly::ActivePrismImportCallbackRootsForTesting(
    LEPUSContext* ctx) {
  (void)ctx;
  return 0;
}
#endif

}  // namespace primjs::qjs
