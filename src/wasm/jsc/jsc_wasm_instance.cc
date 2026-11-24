// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/jsc_wasm_instance.h"

#include <cstdlib>
#include <cstring>

#include "common/messages.h"
#include "common/wasm_utils.h"
#include "jsc/js_env_jsc.h"
#include "jsc/jsc_builtin_objects.h"
#include "jsc/jsc_class_creator.h"
#include "jsc/jsc_ext_api.h"
#include "jsc/jsc_wasm_function.h"
#include "jsc/jsc_wasm_memory.h"
#include "jsc/jsc_wasm_module.h"
#include "jsc/jsc_wasm_table.h"

namespace primjs::jsc {

namespace {
constexpr const char* kInstanceCode = "WebAssembly.Instance()";

JSValueRef GetJSCPropertyByWasmName(JSContextRef ctx, JSObjectRef obj,
                                    const wasm_name_t* name,
                                    JSValueRef* exception) {
  char inline_buf[128];
  char* cname = PrepareWasmCName(name, inline_buf);
  if (wasm_unlikely(!cname)) {
    ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                     ErrorMessages::kMemoryAllocFailed_1001, exception);
    return nullptr;
  }
  JSValueRef v = JSObjectGetProperty(ctx, obj, JSString(cname), exception);
  if (cname != inline_buf) std::free(cname);
  return v;
}

struct JSCImportScratch {
  JSContextRef ctx = nullptr;
  void** raw = nullptr;
  wasm_extern_t** externs = nullptr;
  wasm_func_t** bridges = nullptr;
  wasm_global_t** globals = nullptr;
  JSCWasmTable** imported_tables = nullptr;
  const JSCKeepSet** inherited_keeps = nullptr;
  JSValueRef* keep_items = nullptr;
  JSObjectRef* temp_protected = nullptr;
  size_t n_bridges = 0;
  size_t n_globals = 0;
  size_t n_tables = 0;
  size_t n_keeps = 0;
  size_t n_keep_items = 0;
  size_t n_protected = 0;

  explicit JSCImportScratch(JSContextRef c) : ctx(c) {}
  ~JSCImportScratch() {
    for (size_t i = 0; i < n_bridges; ++i) wasm_func_delete(bridges[i]);
    for (size_t i = 0; i < n_globals; ++i) wasm_global_delete(globals[i]);
    if (ctx) {
      for (size_t i = 0; i < n_protected; ++i) {
        JSValueUnprotect(ctx, temp_protected[i]);
      }
    }
    std::free(raw);
  }

  bool Init(size_t count) {
    const size_t cap = count > 0 ? count : 1;
    if (cap > SIZE_MAX / (7 * sizeof(void*))) return false;
    raw = static_cast<void**>(std::calloc(cap, 7 * sizeof(void*)));
    if (!raw) return false;
    externs = reinterpret_cast<wasm_extern_t**>(raw);
    bridges = reinterpret_cast<wasm_func_t**>(raw + cap);
    globals = reinterpret_cast<wasm_global_t**>(raw + cap * 2);
    imported_tables = reinterpret_cast<JSCWasmTable**>(raw + cap * 3);
    inherited_keeps =
        static_cast<const JSCKeepSet**>(static_cast<void*>(raw + cap * 4));
    keep_items = static_cast<JSValueRef*>(static_cast<void*>(raw + cap * 5));
    temp_protected = reinterpret_cast<JSObjectRef*>(raw + cap * 6);
    return true;
  }

  void PinTemp(JSObjectRef obj) {
    if (obj && ctx) {
      JSValueProtect(ctx, obj);
      temp_protected[n_protected++] = obj;
    }
  }
};

WASM_MINSIZE_HOT bool BindJSCImports(JSContextRef ctx, JSCEnv* env,
                                     wasm::WasmStoreOwner* call_owner,
                                     JSObjectRef import_obj,
                                     const wasm_importtype_vec_t* import_types,
                                     JSCImportScratch* scratch,
                                     JSValueRef* exception) {
  if (!import_obj) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                     "Imports argument must be present and must be an object",
                     exception);
    return false;
  }

  for (size_t i = 0; i < import_types->size; ++i) {
    const wasm_importtype_t* imp = import_types->data[i];
    const wasm_externtype_t* ity = wasm_importtype_type(imp);
    if (wasm_unlikely(!ity)) return false;

    JSValueRef mod_val = GetJSCPropertyByWasmName(
        ctx, import_obj, wasm_importtype_module(imp), exception);
    if ((exception && *exception) || !mod_val) return false;
    if (wasm_unlikely(!call_owner || call_owner->active_jsc_env() != env)) {
      ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                       "WebAssembly context was released during instantiation",
                       exception);
      return false;
    }
    if (!JSValueIsObject(ctx, mod_val)) {
      ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                       "import module must be an object", exception);
      return false;
    }
    JSObjectRef mod_obj = JSValueToObject(ctx, mod_val, exception);
    if ((exception && *exception) || !mod_obj) return false;

    JSValueRef target = GetJSCPropertyByWasmName(
        ctx, mod_obj, wasm_importtype_name(imp), exception);
    if ((exception && *exception) || !target) return false;
    if (wasm_unlikely(!call_owner || call_owner->active_jsc_env() != env)) {
      ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                       "WebAssembly context was released during instantiation",
                       exception);
      return false;
    }

    switch (wasm_externtype_kind(ity)) {
      case WASM_EXTERN_FUNC: {
        const wasm_functype_t* expected_ft =
            wasm_externtype_as_functype_const(ity);
        if (wasm_unlikely(!expected_ft)) return false;
        if (!JSValueIsObject(ctx, target)) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "function import requires a callable", exception);
          return false;
        }
        JSObjectRef fn_obj = JSValueToObject(ctx, target, nullptr);
        if (!fn_obj || !JSObjectIsFunction(ctx, fn_obj)) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "function import requires a callable", exception);
          return false;
        }
        scratch->PinTemp(fn_obj);
        if (JSCWasmFunction::IsWasmFunction(ctx, fn_obj)) {
          auto* exported =
              static_cast<JSCWasmFunction*>(JSObjectGetPrivate(fn_obj));
          if (!exported || exported->store_owner() != env->store_owner()) {
            ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                             "function import uses a different runtime",
                             exception);
            return false;
          }
          if (!exported->EnsureSignature() ||
              !exported->signature().Matches(expected_ft)) {
            ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                             "imported function does not match expected type",
                             exception);
            return false;
          }
          if (!exported->keep_set().empty()) {
            scratch->inherited_keeps[scratch->n_keeps++] =
                &exported->keep_set();
          }
          scratch->externs[i] = wasm_func_as_extern(exported->function());
        } else {
          scratch->keep_items[scratch->n_keep_items++] = fn_obj;
          wasm_func_t* bridge =
              JSCWasmFunction::CreateImportBridge(env, fn_obj, expected_ft);
          if (wasm_unlikely(!bridge)) {
            ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                             "Unable to create host function import",
                             exception);
            return false;
          }
          scratch->bridges[scratch->n_bridges++] = bridge;
          scratch->externs[i] = wasm_func_as_extern(bridge);
        }
        break;
      }
      case WASM_EXTERN_TABLE: {
        const wasm_tabletype_t* expected_tt =
            wasm_externtype_as_tabletype_const(ity);
        if (!JSCWasmTable::IsJSCWasmTable(ctx, target)) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "table import requires a WebAssembly.Table",
                           exception);
          return false;
        }
        JSObjectRef tbl_obj = JSValueToObject(ctx, target, nullptr);
        auto* tbl = static_cast<JSCWasmTable*>(JSObjectGetPrivate(tbl_obj));
        if (!tbl || tbl->store_owner() != env->store_owner()) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "table import uses a different runtime", exception);
          return false;
        }
        if (!LimitsMatch(wasm_tabletype_limits(expected_tt), tbl->size(),
                         tbl->maximum())) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "table import limits do not match", exception);
          return false;
        }
        scratch->PinTemp(tbl_obj);
        scratch->imported_tables[scratch->n_tables++] = tbl;
        scratch->externs[i] = wasm_table_as_extern(tbl->table());
        break;
      }
      case WASM_EXTERN_MEMORY: {
        const wasm_memorytype_t* expected_mt =
            wasm_externtype_as_memorytype_const(ity);
        if (!JSCWasmMemory::IsJSCWasmMemory(ctx, target)) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "memory import requires a WebAssembly.Memory",
                           exception);
          return false;
        }
        JSObjectRef mem_obj = JSValueToObject(ctx, target, nullptr);
        auto* mem = static_cast<JSCWasmMemory*>(JSObjectGetPrivate(mem_obj));
        if (!mem || mem->store_owner() != env->store_owner()) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "memory import uses a different runtime", exception);
          return false;
        }
        if (!LimitsMatch(wasm_memorytype_limits(expected_mt),
                         static_cast<uint32_t>(mem->pages()), mem->maximum())) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "memory import limits do not match", exception);
          return false;
        }
        scratch->PinTemp(mem_obj);
        scratch->externs[i] = wasm_memory_as_extern(mem->memory());
        break;
      }
      case WASM_EXTERN_GLOBAL: {
        const wasm_globaltype_t* expected_gt =
            wasm_externtype_as_globaltype_const(ity);
        if (wasm_unlikely(!expected_gt)) return false;
        if (wasm_globaltype_mutability(expected_gt) != WASM_CONST) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "mutable global import is unsupported", exception);
          return false;
        }
        wasm_val_t val = WASM_INIT_VAL;
        val.kind = wasm_valtype_kind(wasm_globaltype_content(expected_gt));
        if (val.kind == WASM_I64) {
          if (!env->IsBigInt(target)) {
            ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                             "i64 global import requires a BigInt", exception);
            return false;
          }
        } else if (val.kind == WASM_I32 || val.kind == WASM_F32 ||
                   val.kind == WASM_F64) {
          if (!JSValueIsNumber(ctx, target)) {
            ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                             "numeric global import requires a Number",
                             exception);
            return false;
          }
        } else {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "global import value type is unsupported",
                           exception);
          return false;
        }
        if (!env->ToWasmValue(target, val.kind, &val, exception)) {
          return false;
        }
        wasm_global_t* g =
            wasm_global_new(env->wasm_store(), expected_gt, &val);
        if (wasm_unlikely(!g)) {
          ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                           "Unable to allocate global import", exception);
          return false;
        }
        scratch->globals[scratch->n_globals++] = g;
        scratch->externs[i] = wasm_global_as_extern(g);
        break;
      }
      default:
        return false;
    }
  }
  return true;
}

WASM_MINSIZE_HOT bool PopulateJSCExports(JSContextRef ctx, JSCEnv* env,
                                         JSObjectRef exports_obj,
                                         wasm_module_t* module,
                                         wasm_instance_t* instance,
                                         const JSCKeepSet& instance_keep,
                                         JSValueRef* exception) {
  wasm_exporttype_vec_t export_types = {0, nullptr};
  wasm_extern_vec_t externs = {0, nullptr};
  wasm_module_exports(module, &export_types);
  wasm_instance_exports(instance, &externs);

  struct ExportVecGuard {
    wasm_exporttype_vec_t* types;
    wasm_extern_vec_t* exts;
    size_t transferred = 0;
    JSCWasmFunction** heap_fns = nullptr;
    JSCWasmTable** heap_tbls = nullptr;
    ~ExportVecGuard() {
      std::free(heap_fns);
      std::free(heap_tbls);
      wasm_exporttype_vec_delete(types);
      for (size_t i = 0; i < transferred && i < exts->size; ++i) {
        exts->data[i] = nullptr;
      }
      wasm_extern_vec_delete(exts);
    }
  } vec_guard{&export_types, &externs, 0, nullptr, nullptr};

  if (export_types.size != externs.size) return false;

  bool has_exported_table = false;
  for (size_t i = 0; i < externs.size; ++i) {
    if (externs.data[i] &&
        wasm_extern_kind(externs.data[i]) == WASM_EXTERN_TABLE) {
      has_exported_table = true;
      break;
    }
  }
  JSCWasmFunction* inline_fns[16];
  JSCWasmTable* inline_tbls[4];
  JSCWasmFunction** exp_fns = inline_fns;
  JSCWasmTable** exp_tbls = inline_tbls;
  size_t n_exp_fns = 0;
  size_t n_exp_tbls = 0;
  if (has_exported_table && externs.size > 16) {
    vec_guard.heap_fns = static_cast<JSCWasmFunction**>(
        std::malloc(externs.size * sizeof(JSCWasmFunction*)));
    if (!vec_guard.heap_fns) return false;
    exp_fns = vec_guard.heap_fns;
  }
  if (has_exported_table && externs.size > 4) {
    vec_guard.heap_tbls = static_cast<JSCWasmTable**>(
        std::malloc(externs.size * sizeof(JSCWasmTable*)));
    if (!vec_guard.heap_tbls) return false;
    exp_tbls = vec_guard.heap_tbls;
  }

  JSValueRef cached_func_proto = nullptr;
  for (size_t i = 0; i < externs.size; ++i) {
    wasm_extern_t* ext = externs.data[i];
    const wasm_name_t* name = wasm_exporttype_name(export_types.data[i]);
    char name_buf[128];
    char* c_name = PrepareWasmCName(name, name_buf);
    if (!c_name) return false;
    JSString export_name_str(c_name);
    if (c_name != name_buf) std::free(c_name);

    JSObjectRef wrapped = nullptr;
    switch (wasm_extern_kind(ext)) {
      case WASM_EXTERN_FUNC: {
        vec_guard.transferred = i + 1;
        bool reused = false;
        wrapped = JSCWasmFunction::GetOrWrapOwnedFunc(
            ctx, env, wasm_extern_as_func(ext), nullptr, exception,
            export_name_str, &cached_func_proto, &reused);
        if (wrapped && !reused) {
          auto* fn = static_cast<JSCWasmFunction*>(JSObjectGetPrivate(wrapped));
          if (fn) {
            if (has_exported_table) exp_fns[n_exp_fns++] = fn;
            if (!instance_keep.empty() &&
                !fn->keep_set().MergeFrom(env, wrapped, instance_keep,
                                          exception)) {
              fn->ClearHostInfoCache();
              return false;
            }
          }
        }
        break;
      }
      case WASM_EXTERN_MEMORY:
        vec_guard.transferred = i + 1;
        wrapped = JSCWasmMemory::GetOrWrapOwnedMemory(
            ctx, env, wasm_extern_as_memory(ext), exception);
        break;
      case WASM_EXTERN_TABLE:
        vec_guard.transferred = i + 1;
        wrapped = JSCWasmTable::GetOrWrapOwnedTable(
            ctx, env, wasm_extern_as_table(ext), exception);
        if (wrapped) {
          auto* tbl = static_cast<JSCWasmTable*>(JSObjectGetPrivate(wrapped));
          if (tbl) {
            bool seen_tbl = false;
            for (size_t ti = 0; ti < n_exp_tbls; ++ti) {
              if (exp_tbls[ti] == tbl) {
                seen_tbl = true;
                break;
              }
            }
            if (!seen_tbl) exp_tbls[n_exp_tbls++] = tbl;
            if (!instance_keep.empty() &&
                !tbl->keep_set().MergeFrom(env, wrapped, instance_keep,
                                           exception, wrapped)) {
              return false;
            }
          }
        }
        break;
      case WASM_EXTERN_GLOBAL: {
        vec_guard.transferred = i + 1;
        wasm_global_t* g = wasm_extern_as_global(ext);
        wasm_val_t gv = WASM_INIT_VAL;
        wasm_global_get(g, &gv);
        wasm_global_delete(g);
        JSValueRef js_val = env->FromWasmValue(gv, exception);
        DeleteWasmValRefIfNeeded(gv);
        if (!js_val || (exception && *exception)) return false;
        wrapped = JSObjectMake(ctx, nullptr, nullptr);
        if (!wrapped) return false;
        JSValueRef orig_g_proto = JSObjectGetPrototype(ctx, wrapped);
        JSObjectSetPrototype(ctx, wrapped, JSValueMakeNull(ctx));
        JSObjectSetProperty(
            ctx, wrapped, JSString("value"), js_val,
            kJSPropertyAttributeReadOnly | kJSPropertyAttributeDontDelete,
            exception);
        JSObjectSetPrototype(ctx, wrapped, orig_g_proto);
        if (exception && *exception) return false;
        break;
      }
      default:
        return false;
    }

    if (!wrapped || (exception && *exception)) return false;
    JSObjectSetProperty(ctx, exports_obj, export_name_str, wrapped,
                        kJSPropertyAttributeNone, exception);
    if (exception && *exception) return false;
  }

  for (size_t fi = 0; fi < n_exp_fns; ++fi) {
    for (size_t ti = 0; ti < n_exp_tbls; ++ti) {
      if (!exp_fns[fi]->keep_set().AddToken(env, exp_fns[fi]->js_object(),
                                            exp_tbls[ti]->js_object(),
                                            exception)) {
        for (size_t k = fi; k < n_exp_fns; ++k) {
          exp_fns[k]->ClearHostInfoCache();
        }
        return false;
      }
    }
  }
  return true;
}
}  // namespace

JSClassRef JSCWasmInstance::class_ref() {
  static JSClassRef ref = InitClassRef();
  return ref;
}

JSClassRef JSCWasmInstance::constructor_class_ref() {
  static JSClassRef ref = InitCtorClassRef();
  return ref;
}

JSClassRef JSCWasmInstance::InitClassRef() {
  JSClassDefinition def =
      JSClassCreator::GetClassDefinition("Instance", Finalize);
  return JSClassCreate(&def);
}

JSClassRef JSCWasmInstance::InitCtorClassRef() {
  JSClassDefinition def = JSClassCreator::GetClassDefinition(
      "WebAssembly.Instance", nullptr, CallAsConstructor);
  return JSClassCreate(&def);
}

JSCWasmInstance::JSCWasmInstance(JSCEnv* env, wasm_instance_t* instance)
    : store_owner_(env->store_owner()), instance_(instance) {
  wasm::WasmStoreOwner::Retain(store_owner_);
  store_owner_->LinkHandle(&tracked_, this, DetachOnExit);
}

JSCWasmInstance::~JSCWasmInstance() {
  if (store_owner_) {
    store_owner_->UnlinkHandle(&tracked_);
  }
  DetachWasmInstance();
}

void JSCWasmInstance::DetachWasmInstance() {
  if (instance_) {
    wasm_instance_delete(instance_);
    instance_ = nullptr;
  }
  wasm::WasmStoreOwner::Release(store_owner_);
}

void JSCWasmInstance::DetachOnExit(wasm::WasmTrackedHandle* handle,
                                   void* exit_ctx) {
  (void)exit_ctx;
  auto* self = static_cast<JSCWasmInstance*>(handle->owner_object);
  self->DetachWasmInstance();
}

void JSCWasmInstance::Finalize(JSObjectRef object) {
  auto* inst = static_cast<JSCWasmInstance*>(JSObjectGetPrivate(object));
  delete inst;
}

WASM_MINSIZE JSObjectRef JSCWasmInstance::CreateConstructor(
    JSContextRef ctx, JSCEnv* env, JSValueRef* exception) {
  JSObjectRef ctor = JSObjectMake(ctx, constructor_class_ref(), env);
  JSObjectRef prototype = JSObjectMake(ctx, nullptr, nullptr);
  InitConstructor(ctx, ctor, "Instance", prototype, exception);
  env->SetInstanceConstructor(ctor);
  return ctor;
}

WASM_MINSIZE_HOT JSObjectRef JSCWasmInstance::CallAsConstructor(
    JSContextRef ctx, JSObjectRef constructor, size_t argc,
    const JSValueRef argv[], JSValueRef* exception) {
  auto* env = static_cast<JSCEnv*>(JSObjectGetPrivate(constructor));
  if (!env || !env->wasm_store()) {
    return ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                            ErrorMessages::kModuleNeeded_1002, exception);
  }
  env->FlushDeferredUnprotects();

  if (argc == 0 || !JSCWasmModule::IsWasmModuleObject(ctx, argv[0])) {
    return ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                            ErrorMessages::kModuleNeeded_1001, exception);
  }

  JSObjectRef module_obj = JSValueToObject(ctx, argv[0], exception);
  if ((exception && *exception) || !module_obj) return nullptr;
  auto* mod = static_cast<JSCWasmModule*>(JSObjectGetPrivate(module_obj));
  if (!mod || !mod->module() || mod->store_owner() != env->store_owner()) {
    return ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                            ErrorMessages::kModuleNeeded_1003, exception);
  }

  if (argc > 1 && !JSValueIsUndefined(ctx, argv[1]) &&
      !JSValueIsObject(ctx, argv[1])) {
    return ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                            "import object must be an object", exception);
  }

  JSObjectRef import_obj = nullptr;
  if (argc > 1 && JSValueIsObject(ctx, argv[1])) {
    import_obj = JSValueToObject(ctx, argv[1], exception);
    if (exception && *exception) return nullptr;
  }

  wasm::WasmStoreOwner* call_owner = env->store_owner();
  wasm::WasmStoreOwner::Retain(call_owner);
  struct OwnerCallGuard {
    wasm::WasmStoreOwner* owner;
    ~OwnerCallGuard() { wasm::WasmStoreOwner::Release(owner); }
  } call_guard{call_owner};

  const wasm_importtype_vec_t* import_types = mod->ImportTypes();
  const size_t import_count = import_types->size;
  JSCImportScratch scratch(ctx);
  if (wasm_unlikely(!scratch.Init(import_count))) {
    return ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                            ErrorMessages::kMemoryAllocFailed_1001, exception);
  }

  JSObjectRef imports_keep = nullptr;
  struct ProtectedImportsKeep {
    JSContextRef ctx;
    JSObjectRef* obj;
    ~ProtectedImportsKeep() {
      if (*obj) JSValueUnprotect(ctx, *obj);
    }
  } imports_keep_guard{ctx, &imports_keep};

  if (import_count > 0) {
    if (!BindJSCImports(ctx, env, call_owner, import_obj, import_types,
                        &scratch, exception)) {
      if (!exception || !*exception) {
        ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                         ErrorMessages::kInstantiationFailed_1001, exception);
      }
      return nullptr;
    }
    if (scratch.n_keep_items > 0) {
      imports_keep = JSObjectMakeArray(ctx, scratch.n_keep_items,
                                       scratch.keep_items, exception);
      if ((exception && *exception) || !imports_keep) return nullptr;
      JSValueProtect(ctx, imports_keep);
    }
    for (size_t i = 0; i < scratch.n_tables; ++i) {
      JSCWasmTable* tbl = scratch.imported_tables[i];
      if (!tbl->keep_set().AddToken(env, tbl->js_object(), imports_keep,
                                    exception, tbl->js_object())) {
        return nullptr;
      }
      for (size_t k = 0; k < scratch.n_keeps; ++k) {
        if (!tbl->keep_set().MergeFrom(env, tbl->js_object(),
                                       *scratch.inherited_keeps[k], exception,
                                       tbl->js_object())) {
          return nullptr;
        }
      }
    }
  }

  if (wasm_unlikely(call_owner->active_jsc_env() != env || !mod->module())) {
    return ThrowIfException(
        ctx, ErrorTypes::kTypeError, kInstanceCode,
        "WebAssembly context was released during instantiation", exception);
  }

  wasm_extern_vec_t imports_vec = {import_count, scratch.externs};
  wasm_trap_t* inst_trap = nullptr;
  wasm_instance_t* wasm_inst = wasm_instance_new(
      env->wasm_store(), mod->module(), &imports_vec, &inst_trap);
  if (wasm_unlikely(!call_owner || call_owner->active_jsc_env() != env ||
                    !mod->module())) {
    if (inst_trap) wasm_trap_delete(inst_trap);
    if (wasm_inst) wasm_instance_delete(wasm_inst);
    return ThrowIfException(
        ctx, ErrorTypes::kTypeError, kInstanceCode,
        "WebAssembly context was released during instantiation", exception);
  }
  if (wasm_unlikely(!wasm_inst)) {
    if (inst_trap) {
      env->ThrowTrap(inst_trap, kInstanceCode, exception);
      return nullptr;
    }
    JSValueRef pending = env->TakeWasmException();
    if (pending) {
      if (exception) *exception = pending;
      JSValueUnprotect(ctx, pending);
      return nullptr;
    }
    return ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                            "start or initialization trapped", exception);
  }

  auto* inst_data = new JSCWasmInstance(env, wasm_inst);
  struct InstDataGuard {
    JSCWasmInstance* ptr;
    ~InstDataGuard() { delete ptr; }
  } inst_guard{inst_data};

  JSValueRef proto_val = JSObjectGetProperty(
      ctx, constructor, JSCBuiltinObjects::PrototypeStr(), exception);
  if (exception && *exception) return nullptr;
  JSObjectRef prototype = JSValueToObject(ctx, proto_val, exception);
  if ((exception && *exception) || !prototype) return nullptr;

  JSObjectRef instance_obj = JSObjectMake(ctx, class_ref(), nullptr);
  if (!RetainWasmRootOnJSCObject(ctx, instance_obj, env->wasm_root(),
                                 exception) ||
      !inst_data->keep_set().AddToken(env, instance_obj, imports_keep,
                                      exception)) {
    return nullptr;
  }
  for (size_t i = 0; i < scratch.n_tables; ++i) {
    if (!inst_data->keep_set().AddToken(env, instance_obj,
                                        scratch.imported_tables[i]->js_object(),
                                        exception)) {
      return nullptr;
    }
  }
  for (size_t k = 0; k < scratch.n_keeps; ++k) {
    if (!inst_data->keep_set().MergeFrom(
            env, instance_obj, *scratch.inherited_keeps[k], exception)) {
      return nullptr;
    }
  }
  JSObjectSetPrototype(ctx, instance_obj, prototype);

  JSObjectRef exports_obj = JSObjectMake(ctx, nullptr, nullptr);
  JSValueRef orig_exports_proto = JSObjectGetPrototype(ctx, exports_obj);
  JSObjectSetPrototype(ctx, exports_obj, JSValueMakeNull(ctx));
  if (!PopulateJSCExports(ctx, env, exports_obj, mod->module(), wasm_inst,
                          inst_data->keep_set(), exception)) {
    if (!exception || !*exception) {
      ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                       ErrorMessages::kInstantiationFailed_1001, exception);
    }
    return nullptr;
  }
  JSObjectSetPrototype(ctx, exports_obj, orig_exports_proto);

  JSObjectSetProperty(ctx, instance_obj, JSString("exports"), exports_obj,
                      JSClassCreator::DefaultAttr(), exception);
  if (exception && *exception) return nullptr;

  WASM_CHECK(JSObjectSetPrivate(instance_obj, inst_data));
  inst_guard.ptr = nullptr;
  return instance_obj;
}

}  // namespace primjs::jsc
