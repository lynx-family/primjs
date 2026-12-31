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

enum JSCNamespaceOp {
  kValidate,
  kCompile,
  kInstantiate,
  kIsModule,
  kReportUnsupported,
};

// Reports that a script read the missing property `key`. The console is
// whatever a script or host installed: what it throws is dropped, and it may
// release the context.
WASM_MINSIZE void ReportUnsupported(JSContextRef ctx, JSObjectRef function,
                                    JSValueRef key, bool on_module) {
  // Null once the context has been released.
  auto* env = static_cast<JSCEnv*>(JSObjectGetPrivate(function));
  JSStringRef text = env ? JSValueToStringCopy(ctx, key, nullptr) : nullptr;
  if (!text) return;
  // JSC cuts a longer name between two characters.
  char name[wasm::UnsupportedApiTracker::kMaxNameBytes + 1];
  if (JSStringGetUTF8CString(text, name, sizeof(name)) == 0) name[0] = '\0';
  JSStringRelease(text);
  wasm::UnsupportedApiTracker& tracker = env->unsupported_apis();
  char message[wasm::UnsupportedApiTracker::kMessageSize];
  if (!tracker.RecordAndLogNative(on_module, name, message)) return;
  tracker.in_console = true;
  JSValueRef value = JSObjectGetProperty(ctx, JSContextGetGlobalObject(ctx),
                                         JSString("console"), nullptr);
  if (value && JSValueIsObject(ctx, value)) {
    JSObjectRef console = JSValueToObject(ctx, value, nullptr);
    static constexpr const char* kMethods[] = {"warn", "error"};
    for (const char* method : kMethods) {
      value = JSObjectGetProperty(ctx, console, JSString(method), nullptr);
      if (!value || !JSValueIsObject(ctx, value)) continue;
      JSObjectRef warn = JSValueToObject(ctx, value, nullptr);
      if (!JSObjectIsFunction(ctx, warn)) continue;
      JSValueRef argument = JSValueMakeString(ctx, JSString(message));
      JSObjectCallAsFunction(ctx, warn, console, 1, &argument, nullptr);
      break;
    }
  }
  env = static_cast<JSCEnv*>(JSObjectGetPrivate(function));
  if (env) env->unsupported_apis().in_console = false;
}

// The native part of validate(), compile() and instantiate(). The JS wrappers
// built with the env's helpers pass the operation as the first argument and
// turn exceptions into rejections.
WASM_MINSIZE JSValueRef CallNamespaceOp(JSContextRef ctx, JSObjectRef function,
                                        JSObjectRef thisObject, size_t argc,
                                        const JSValueRef argv[],
                                        JSValueRef* exception) {
  (void)thisObject;
  static constexpr const char* kCodes[] = {"WebAssembly.validate()",
                                           "WebAssembly.compile()",
                                           "WebAssembly.instantiate()"};
  const int op = static_cast<int>(
      JSValueToNumber(ctx, ArgumentAt(ctx, argc, argv, 0), nullptr));
  JSValueRef source = ArgumentAt(ctx, argc, argv, 1);
  JSValueRef second = ArgumentAt(ctx, argc, argv, 2);
  JSValueRef undef = JSValueMakeUndefined(ctx);
  if (op == kIsModule) {
    return JSValueMakeBoolean(ctx,
                              JSCWasmModule::IsWasmModuleObject(ctx, source));
  }
  if (op == kReportUnsupported) {
    ReportUnsupported(ctx, function, source, JSValueToBoolean(ctx, second));
    return undef;
  }
  const char* code = kCodes[op];

  JSObjectRef result = nullptr;
  if (op == kInstantiate) {
    JSCEnv* env = JSCEnv::RequireActive(ctx, function, code, exception);
    if (!env) return undef;
    result = JSCWasmInstance::Instantiate(ctx, env, source, second, exception);
    return result ? result : undef;
  }

  wasm::WireBytes bytes;
  JSCEnv* env = JSCWasmModule::ReadBytes(ctx, function, source, second, code,
                                         &bytes, exception);
  if (!env) return undef;
  if (op == kValidate) {
    wasm_module_t* module = NewWasmModule(env->wasm_store(), bytes);
    if (module) wasm_module_delete(module);
    return JSValueMakeBoolean(ctx, module != nullptr);
  }
  // instantiate(bytes, imports) rejects a bad import object before compiling.
  if (JSCWasmInstance::CheckImportObject(env, ArgumentAt(ctx, argc, argv, 3),
                                         exception)) {
    result = JSCWasmModule::Compile(ctx, env, bytes, code, exception);
  }
  return result ? result : undef;
}

// Completes `wasm_root`, which already has the constructors, and returns the
// object to expose as `WebAssembly`, or nullptr.
WASM_MINSIZE JSObjectRef InstallNamespace(JSContextRef ctx, JSCEnv* env,
                                          JSObjectRef wasm_root,
                                          JSValueRef* exception) {
  static JSClassRef function_class = [] {
    JSClassDefinition def = kJSClassDefinitionEmpty;
    def.className = "WebAssembly.Namespace";
    def.callAsFunction = CallNamespaceOp;
    return JSClassCreate(&def);
  }();
  JSObjectRef install = env->helper(JSCEnv::kInstallNamespace);
  if (!install) return nullptr;
  JSObjectRef function = JSObjectMake(ctx, function_class, env);
  env->SetNamespaceFunction(function);
  if (!RetainWasmRootOnJSCObject(ctx, function, wasm_root, exception)) {
    return nullptr;
  }
  JSValueRef args[] = {wasm_root, function};
  JSValueRef exposed =
      JSObjectCallAsFunction(ctx, install, nullptr, 2, args, exception);
  return *exception ? nullptr : JSValueToObject(ctx, exposed, exception);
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
  if (wasm_unlikely(!ctx || (ctx_invalid &&
                             ctx_invalid->load(std::memory_order_acquire)))) {
    return;
  }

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

  if (JSCEnv::Active(store_owner) != env) {
    ReleaseRootEnv(wasm_obj, env, true);
    return;
  }
  JSObjectRef exposed = InstallNamespace(ctx, env, wasm_obj, &exception);
  if (!exposed || JSCEnv::Active(store_owner) != env) {
    WLOGE("Creating the WebAssembly namespace failed!");
    ReleaseRootEnv(wasm_obj, env, true);
    return;
  }
  Attach(ctx, kWasmName, exposed, default_attr, nullptr, &exception);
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

WASM_MINSIZE JSCEnv* JSCWasmExt::FindEnv(JSContextRef ctx) {
  JSContextRef global = JSContextGetGlobalContext(ctx);
  JSCEnv* env = nullptr;
  pthread_mutex_lock(&g_jsc_root_mutex);
  // Registering again appends, so the last match is the current namespace.
  for (TrackedRootNode* cur = g_jsc_root_head; cur; cur = cur->next) {
    if (cur->ctx == ctx || cur->ctx == global) env = cur->env;
  }
  pthread_mutex_unlock(&g_jsc_root_mutex);
  return env;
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
