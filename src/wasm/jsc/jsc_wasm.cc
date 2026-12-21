// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/jsc_wasm.h"

#include <pthread.h>

#include "common/wasm_log.h"
#include "common/wasm_store_owner.h"
#include "jsc/js_env_jsc.h"
#include "jsc/jsc_class_creator.h"
#include "jsc/jsc_ext_api.h"
#include "jsc/jsc_wasm_instance.h"
#include "jsc/jsc_wasm_memory.h"
#include "jsc/jsc_wasm_module.h"
#include "jsc/jsc_wasm_table.h"

namespace primjs::jsc {

namespace {
struct TrackedRootNode {
  TrackedRootNode* next = nullptr;
  JSContextRef ctx = nullptr;
  JSObjectRef root = nullptr;
  JSCEnv* env = nullptr;
};

pthread_mutex_t g_jsc_root_mutex = PTHREAD_MUTEX_INITIALIZER;
TrackedRootNode* g_jsc_root_head = nullptr;

void TrackRoot(JSContextRef ctx, JSObjectRef root, JSCEnv* env) {
  auto* node = new TrackedRootNode{nullptr, ctx, root, env};
  pthread_mutex_lock(&g_jsc_root_mutex);
  TrackedRootNode** tail = &g_jsc_root_head;
  while (*tail) tail = &(*tail)->next;
  *tail = node;
  pthread_mutex_unlock(&g_jsc_root_mutex);
}

TrackedRootNode* TakeRoots(JSContextRef ctx) {
  pthread_mutex_lock(&g_jsc_root_mutex);
  TrackedRootNode* taken_head = nullptr;
  TrackedRootNode** taken_tail = &taken_head;
  TrackedRootNode** pp = &g_jsc_root_head;
  while (TrackedRootNode* cur = *pp) {
    if (cur->ctx == ctx) {
      *pp = cur->next;
      cur->next = nullptr;
      *taken_tail = cur;
      taken_tail = &cur->next;
    } else {
      pp = &cur->next;
    }
  }
  pthread_mutex_unlock(&g_jsc_root_mutex);
  return taken_head;
}

void UntrackRoot(JSObjectRef root) {
  pthread_mutex_lock(&g_jsc_root_mutex);
  TrackedRootNode** pp = &g_jsc_root_head;
  while (TrackedRootNode* cur = *pp) {
    if (cur->root == root) {
      *pp = cur->next;
      delete cur;
    } else {
      pp = &cur->next;
    }
  }
  pthread_mutex_unlock(&g_jsc_root_mutex);
}

WASM_MINSIZE void ReleaseRootEnv(JSObjectRef root, JSCEnv* env,
                                 bool can_use_jsc_api) {
  if (!env) return;
  if (root && JSObjectGetPrivate(root) == env) {
    JSObjectSetPrivate(root, nullptr);
  }
  wasm::WasmStoreOwner* owner = env->store_owner();
  if (owner && owner->active_jsc_env() == env) {
    owner->SetActiveJSCEnv(nullptr);
  }
  if (can_use_jsc_api) {
    env->DetachAllWasmMemoryBuffers();
  }
  if (owner) {
    owner->DrainHandlesOnExit(nullptr);
  }
  if (can_use_jsc_api) {
    env->Finalize();
  }
  delete env;
  if (owner) {
    owner->DetachJSThread();
  }
  wasm::WasmStoreOwner::RequestReleaseAndConsumeRef(owner);
}
}  // namespace

JSClassRef JSCWasmExt::wasm_class_ref() {
  static JSClassRef class_ref = InitWasmClassRef();
  return class_ref;
}

JSClassRef JSCWasmExt::InitWasmClassRef() {
  JSClassDefinition def =
      JSClassCreator::GetClassDefinition(kWasmName, Finalize);
  static const JSStaticFunction static_funcs[] = {{nullptr, nullptr, 0}};
  def.staticFunctions = static_funcs;
  return JSClassCreate(&def);
}

WASM_MINSIZE void JSCWasmExt::RegisterWebAssembly(
    JSContextRef ctx, std::atomic_bool* ctx_invalid) {
  if (wasm_unlikely(!ctx)) return;

  wasm::WasmStoreOwner* store_owner = wasm::WasmStoreOwner::Create();
  if (wasm_unlikely(!store_owner)) {
    WLOGE("Creating WebAssembly store failed!");
    return;
  }
  wasm::WasmStoreOwner::Retain(store_owner);

  auto* env = new JSCEnv(ctx, ctx_invalid, store_owner);
  store_owner->SetActiveJSCEnv(env);
  JSObjectRef wasm_obj = JSObjectMake(ctx, wasm_class_ref(), env);
  env->SetWasmRoot(wasm_obj);

  JSValueRef exception = nullptr;
  const JSPropertyAttributes default_attr = kJSPropertyAttributeDontEnum;
  struct CtorEntry {
    const char* name;
    JSObjectRef ctor;
  } constructors[4] = {
      {kModuleName, JSCWasmModule::CreateConstructor(ctx, env, &exception)},
      {kInstanceName, JSCWasmInstance::CreateConstructor(ctx, env, &exception)},
      {kMemoryName, JSCWasmMemory::CreateConstructor(ctx, env, &exception)},
      {kTableName, JSCWasmTable::CreateConstructor(ctx, env, &exception)},
  };

  for (const CtorEntry& entry : constructors) {
    if (!entry.ctor || exception ||
        !RetainWasmRootOnJSCObject(ctx, entry.ctor, wasm_obj, &exception)) {
      WLOGE("Retaining WebAssembly root for %s failed!", entry.name);
      ReleaseRootEnv(wasm_obj, env, true);
      return;
    }
    Attach(ctx, entry.name, entry.ctor, default_attr, wasm_obj, &exception);
    if (exception) {
      WLOGE("Attach WebAssembly.%s failed!", entry.name);
      ReleaseRootEnv(wasm_obj, env, true);
      return;
    }
  }

  Attach(ctx, kWasmName, wasm_obj,
         kJSPropertyAttributeReadOnly | kJSPropertyAttributeDontEnum, nullptr,
         &exception);
  if (exception) {
    WLOGE("Attach WebAssembly failed!");
    ReleaseRootEnv(wasm_obj, env, true);
    return;
  }
  TrackRoot(ctx, wasm_obj, env);
}

WASM_MINSIZE void JSCWasmExt::PrepareForContextRelease(JSContextRef ctx) {
  TrackedRootNode* cur = TakeRoots(ctx);
  while (cur) {
    TrackedRootNode* next = cur->next;
    ReleaseRootEnv(cur->root, cur->env, true);
    delete cur;
    cur = next;
  }
}

void JSCWasmExt::Finalize(JSObjectRef obj) {
  auto* env = static_cast<JSCEnv*>(JSObjectGetPrivate(obj));
  if (!env) return;
  JSObjectSetPrivate(obj, nullptr);
  UntrackRoot(obj);
  ReleaseRootEnv(nullptr, env, false);
}

#if defined(QJS_UNITTEST)
bool JSCWasmExt::SetCurrentPrismReleaseCountForTesting(
    JSContextRef ctx, std::atomic_int* release_count) {
  pthread_mutex_lock(&g_jsc_root_mutex);
  bool ok = false;
  for (TrackedRootNode* cur = g_jsc_root_head; cur != nullptr;
       cur = cur->next) {
    if (cur->ctx == ctx && cur->env && cur->env->store_owner()) {
      cur->env->store_owner()->SetReleaseCountForTesting(release_count);
      ok = true;
      break;
    }
  }
  pthread_mutex_unlock(&g_jsc_root_mutex);
  return ok;
}

wasm::WasmStoreOwner* JSCWasmExt::GetCurrentStoreOwnerForTesting(
    JSContextRef ctx) {
  pthread_mutex_lock(&g_jsc_root_mutex);
  wasm::WasmStoreOwner* owner = nullptr;
  for (TrackedRootNode* cur = g_jsc_root_head; cur != nullptr;
       cur = cur->next) {
    if (cur->ctx == ctx && cur->env) {
      owner = cur->env->store_owner();
      break;
    }
  }
  pthread_mutex_unlock(&g_jsc_root_mutex);
  return owner;
}
#endif

}  // namespace primjs::jsc
