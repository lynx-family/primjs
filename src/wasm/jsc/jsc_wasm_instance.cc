// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/jsc_wasm_instance.h"

#include <cstdlib>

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

JSObjectRef ThrowReleased(JSContextRef ctx, JSValueRef* exception) {
  return ThrowIfException(
      ctx, ErrorTypes::kTypeError, kInstanceCode,
      "WebAssembly context was released during instantiation", exception);
}

struct JSCImportScratch {
  JSContextRef ctx = nullptr;
  void** raw = nullptr;
  wasm_extern_t** externs = nullptr;
  wasm_func_t** bridges = nullptr;
  wasm_global_t** globals = nullptr;
  JSCWasmTable** imported_tables = nullptr;
  JSCWasmFunction** imported_funcs = nullptr;
  JSValueRef* keep_items = nullptr;
  JSObjectRef* temp_protected = nullptr;
  size_t n_bridges = 0;
  size_t n_globals = 0;
  size_t n_tables = 0;
  size_t n_imported_funcs = 0;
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
    // +1 extra slot in temp_protected for the pre-created instance keep node.
    if (cap > (SIZE_MAX - sizeof(void*)) / (7 * sizeof(void*))) return false;
    raw = static_cast<void**>(std::calloc(cap * 7 + 1, sizeof(void*)));
    if (!raw) return false;
    externs = reinterpret_cast<wasm_extern_t**>(raw);
    bridges = reinterpret_cast<wasm_func_t**>(raw + cap);
    globals = reinterpret_cast<wasm_global_t**>(raw + cap * 2);
    imported_tables = reinterpret_cast<JSCWasmTable**>(raw + cap * 3);
    imported_funcs = reinterpret_cast<JSCWasmFunction**>(raw + cap * 4);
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
    ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                     "Imports argument must be present and must be an object",
                     exception, env);
    return false;
  }

  for (size_t i = 0; i < import_types->size; ++i) {
    const wasm_importtype_t* imp = import_types->data[i];
    const wasm_externtype_t* ity = wasm_importtype_type(imp);

    // Import getters can release the context, which invalidates `import_types`
    // and `env`.
    const JSString field(*wasm_importtype_name(imp));
    JSValueRef mod_val = JSObjectGetProperty(
        ctx, import_obj, JSString(*wasm_importtype_module(imp)), exception);
    if (wasm_unlikely(JSCEnv::Active(call_owner) != env)) {
      if (!*exception) ThrowReleased(ctx, exception);
      return false;
    }
    if (*exception) return false;
    if (!JSValueIsObject(ctx, mod_val)) {
      ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                       "import module must be an object", exception, env);
      return false;
    }
    JSValueRef target = JSObjectGetProperty(
        ctx, JSValueToObject(ctx, mod_val, nullptr), field, exception);
    if (wasm_unlikely(JSCEnv::Active(call_owner) != env)) {
      if (!*exception) ThrowReleased(ctx, exception);
      return false;
    }
    if (*exception) return false;
    JSObjectRef target_obj = JSValueIsObject(ctx, target)
                                 ? JSValueToObject(ctx, target, nullptr)
                                 : nullptr;

    const char* reason = nullptr;
    switch (wasm_externtype_kind(ity)) {
      case WASM_EXTERN_FUNC: {
        const wasm_functype_t* expected_ft =
            wasm_externtype_as_functype_const(ity);
        if (!target_obj || !JSObjectIsFunction(ctx, target_obj)) {
          reason = "function import requires a callable";
          break;
        }
        scratch->PinTemp(target_obj);
        if (JSCWasmFunction::IsWasmFunction(ctx, target_obj)) {
          auto* exported =
              static_cast<JSCWasmFunction*>(JSObjectGetPrivate(target_obj));
          if (!exported || exported->store_owner() != env->store_owner()) {
            reason = "function import uses a different runtime";
          } else if (!exported->EnsureSignature() ||
                     !exported->signature().Matches(expected_ft)) {
            reason = "imported function does not match the expected type";
          } else {
            if (!exported->keep_set().empty() ||
                exported->signature().has_ref_type()) {
              scratch->imported_funcs[scratch->n_imported_funcs++] = exported;
            }
            scratch->externs[i] = wasm_func_as_extern(exported->function());
          }
        } else {
          scratch->keep_items[scratch->n_keep_items++] = target_obj;
          wasm_func_t* bridge =
              JSCWasmFunction::CreateImportBridge(env, target_obj, expected_ft);
          if (wasm_unlikely(!bridge)) {
            reason = "Unable to create host function import";
          } else {
            scratch->bridges[scratch->n_bridges++] = bridge;
            scratch->externs[i] = wasm_func_as_extern(bridge);
          }
        }
        break;
      }
      case WASM_EXTERN_TABLE: {
        if (!JSCWasmTable::IsJSCWasmTable(ctx, target)) {
          reason = "table import requires a WebAssembly.Table";
          break;
        }
        auto* tbl = static_cast<JSCWasmTable*>(JSObjectGetPrivate(target_obj));
        if (tbl->store_owner() != env->store_owner()) {
          reason = "table import uses a different runtime";
        } else if (!LimitsMatch(wasm_tabletype_limits(
                                    wasm_externtype_as_tabletype_const(ity)),
                                tbl->size(), tbl->maximum())) {
          reason = "table import limits do not match";
        } else {
          scratch->PinTemp(target_obj);
          scratch->imported_tables[scratch->n_tables++] = tbl;
          scratch->externs[i] = wasm_table_as_extern(tbl->table());
        }
        break;
      }
      case WASM_EXTERN_MEMORY: {
        if (!JSCWasmMemory::IsJSCWasmMemory(ctx, target)) {
          reason = "memory import requires a WebAssembly.Memory";
          break;
        }
        auto* mem = static_cast<JSCWasmMemory*>(JSObjectGetPrivate(target_obj));
        if (mem->store_owner() != env->store_owner()) {
          reason = "memory import uses a different runtime";
        } else if (!LimitsMatch(wasm_memorytype_limits(
                                    wasm_externtype_as_memorytype_const(ity)),
                                static_cast<uint32_t>(mem->pages()),
                                mem->maximum())) {
          reason = "memory import limits do not match";
        } else {
          scratch->PinTemp(target_obj);
          scratch->externs[i] = wasm_memory_as_extern(mem->memory());
        }
        break;
      }
      case WASM_EXTERN_GLOBAL: {
        const wasm_globaltype_t* expected_gt =
            wasm_externtype_as_globaltype_const(ity);
        wasm_val_t val = WASM_INIT_VAL;
        val.kind = wasm_valtype_kind(wasm_globaltype_content(expected_gt));
        if (wasm_globaltype_mutability(expected_gt) != WASM_CONST) {
          reason = "mutable global import is unsupported";
        } else if (wasm_valkind_is_ref(val.kind)) {
          reason = "global import value type is unsupported";
        } else if (val.kind == WASM_I64 ? !JSCEnv::IsBigInt(ctx, target)
                                        : !JSValueIsNumber(ctx, target)) {
          reason = val.kind == WASM_I64
                       ? "i64 global import requires a BigInt"
                       : "numeric global import requires a Number";
        } else {
          if (!env->ToWasmValue(target, val.kind, &val, exception)) {
            return false;
          }
          wasm_global_t* g =
              wasm_global_new(env->wasm_store(), expected_gt, &val);
          if (wasm_unlikely(!g)) {
            reason = "Unable to allocate global import";
          } else {
            scratch->globals[scratch->n_globals++] = g;
            scratch->externs[i] = wasm_global_as_extern(g);
          }
        }
        break;
      }
      default:
        reason = "Unsupported import kind";
        break;
    }
    if (reason) {
      ThrowIfException(ctx, ErrorTypes::kLinkError, kInstanceCode, reason,
                       exception, env);
      return false;
    }
  }
  return true;
}

WASM_MINSIZE_HOT bool PopulateJSCExports(
    JSContextRef ctx, JSCEnv* env, JSObjectRef instance_obj,
    JSObjectRef exports_obj, wasm_module_t* module, wasm_instance_t* instance,
    JSCKeepSet& instance_keep, JSValueRef* exception) {
  wasm_exporttype_vec_t export_types = {0, nullptr};
  wasm_extern_vec_t externs = {0, nullptr};
  wasm_module_exports(module, &export_types);
  wasm_instance_exports(instance, &externs);

  struct ExportVecGuard {
    wasm_exporttype_vec_t* types;
    wasm_extern_vec_t* exts;
    size_t transferred = 0;
    ~ExportVecGuard() {
      wasm_exporttype_vec_delete(types);
      for (size_t i = 0; i < transferred && i < exts->size; ++i) {
        exts->data[i] = nullptr;
      }
      wasm_extern_vec_delete(exts);
    }
  } vec_guard{&export_types, &externs, 0};

  if (export_types.size != externs.size) return false;

  bool need_inst_node = !instance_keep.empty();
  for (size_t i = 0; !need_inst_node && i < externs.size; ++i) {
    wasm_extern_t* ext = externs.data[i];
    if (!ext) continue;
    const wasm_externkind_t kind = wasm_extern_kind(ext);
    if (kind == WASM_EXTERN_TABLE ||
        (kind == WASM_EXTERN_FUNC &&
         FuncHasRefType(wasm_extern_as_func(ext)))) {
      need_inst_node = true;
    }
  }
  if (need_inst_node &&
      !instance_keep.EnsureNode(env, instance_obj, exception)) {
    return false;
  }
  struct ProtectedKeepNode {
    JSContextRef ctx;
    JSObjectRef node;
    ~ProtectedKeepNode() {
      if (node) JSValueUnprotect(ctx, node);
    }
  } keep_node_guard{ctx, instance_keep.node()};
  if (keep_node_guard.node) {
    JSValueProtect(ctx, keep_node_guard.node);
  }

  for (size_t i = 0; i < externs.size; ++i) {
    wasm_extern_t* ext = externs.data[i];
    const wasm_name_t* name = wasm_exporttype_name(export_types.data[i]);
    const JSString export_name_str(*name);

    JSObjectRef wrapped = nullptr;
    switch (wasm_extern_kind(ext)) {
      case WASM_EXTERN_FUNC: {
        vec_guard.transferred = i + 1;
        bool reused = false;
        wrapped = JSCWasmFunction::GetOrWrapOwnedFunc(
            ctx, env, wasm_extern_as_func(ext), exception, export_name_str,
            &reused);
        if (wrapped && !reused) {
          auto* fn = static_cast<JSCWasmFunction*>(JSObjectGetPrivate(wrapped));
          if (fn && !instance_keep.empty() &&
              !fn->keep_set().BindNode(env, wrapped, instance_keep.node(),
                                       exception)) {
            fn->ClearHostInfoCache();
            return false;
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
            if (tbl->keep_set().empty()) {
              if (!tbl->keep_set().BindNode(env, wrapped, instance_keep.node(),
                                            exception)) {
                return false;
              }
            } else if (!instance_keep.LinkTo(env, instance_obj, tbl->keep_set(),
                                             wrapped, true, exception)) {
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
        wrapped = JSObjectMake(env->js_ctx(), nullptr, nullptr);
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
    JSObjectSetProperty(
        ctx, exports_obj, export_name_str, wrapped,
        kJSPropertyAttributeReadOnly | kJSPropertyAttributeDontDelete,
        exception);
    if (exception && *exception) return false;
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

WASM_MINSIZE JSObjectRef JSCWasmInstance::CallAsConstructor(
    JSContextRef ctx, JSObjectRef constructor, size_t argc,
    const JSValueRef argv[], JSValueRef* exception) {
  JSCEnv* env =
      JSCEnv::RequireActive(ctx, constructor, kInstanceCode, exception);
  return env ? Instantiate(ctx, env, ArgumentAt(ctx, argc, argv, 0),
                           ArgumentAt(ctx, argc, argv, 1), exception)
             : nullptr;
}

WASM_MINSIZE bool JSCWasmInstance::CheckImportObject(JSCEnv* env,
                                                     JSValueRef imports,
                                                     JSValueRef* exception) {
  JSContextRef ctx = env->js_ctx();
  if (JSValueIsUndefined(ctx, imports) || JSValueIsObject(ctx, imports)) {
    return true;
  }
  ThrowIfException(ctx, ErrorTypes::kTypeError, kInstanceCode,
                   "import object must be an object", exception, env);
  return false;
}

WASM_MINSIZE_HOT JSObjectRef
JSCWasmInstance::Instantiate(JSContextRef ctx, JSCEnv* env, JSValueRef module,
                             JSValueRef imports, JSValueRef* exception) {
  auto* mod = JSCWasmModule::IsWasmModuleObject(ctx, module)
                  ? static_cast<JSCWasmModule*>(JSObjectGetPrivate(
                        JSValueToObject(ctx, module, nullptr)))
                  : nullptr;
  if (!mod || mod->store_owner() != env->store_owner()) {
    return ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError,
                            kInstanceCode, ErrorMessages::kModuleNeeded_1001,
                            exception, env);
  }
  if (!CheckImportObject(env, imports, exception)) return nullptr;
  JSObjectRef import_obj = JSValueIsObject(ctx, imports)
                               ? JSValueToObject(ctx, imports, nullptr)
                               : nullptr;

  wasm::WasmStoreOwner* call_owner = env->store_owner();
  JSCWasmCall call(ctx, env);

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

  JSObjectRef inst_node = nullptr;
  if (import_count > 0) {
    if (!BindJSCImports(ctx, env, call_owner, import_obj, import_types,
                        &scratch, exception)) {
      return nullptr;
    }
    if (scratch.n_keep_items > 0) {
      imports_keep = JSObjectMakeArray(ctx, scratch.n_keep_items,
                                       scratch.keep_items, exception);
      if ((exception && *exception) || !imports_keep) return nullptr;
      JSValueProtect(ctx, imports_keep);
    }
    if (scratch.n_keep_items > 0 || scratch.n_tables > 0 ||
        scratch.n_imported_funcs > 0) {
      inst_node =
          env->UpdateKeepNode(nullptr, nullptr, imports_keep, exception);
      if (!inst_node) return nullptr;
      scratch.PinTemp(inst_node);
      for (size_t i = 0; i < scratch.n_tables; ++i) {
        JSCWasmTable* tbl = scratch.imported_tables[i];
        if (!tbl->keep_set().EnsureNode(env, tbl->js_object(), exception)) {
          return nullptr;
        }
        JSObjectRef tbl_node = tbl->keep_set().node();
        if (tbl_node != inst_node) {
          if (!env->UpdateKeepNode(nullptr, inst_node, tbl_node, exception) ||
              !env->UpdateKeepNode(nullptr, tbl_node, inst_node, exception)) {
            return nullptr;
          }
        }
      }
      for (size_t k = 0; k < scratch.n_imported_funcs; ++k) {
        JSCWasmFunction* fn = scratch.imported_funcs[k];
        if (fn->signature().has_ref_type()) {
          if (!fn->keep_set().EnsureNode(env, fn->js_object(), exception)) {
            return nullptr;
          }
          JSObjectRef fn_node = fn->keep_set().node();
          if (fn_node != inst_node) {
            if (!env->UpdateKeepNode(nullptr, inst_node, fn_node, exception) ||
                !env->UpdateKeepNode(nullptr, fn_node, inst_node, exception)) {
              return nullptr;
            }
          }
        } else if (!fn->keep_set().empty()) {
          JSObjectRef fn_node = fn->keep_set().node();
          if (fn_node != inst_node &&
              !env->UpdateKeepNode(nullptr, inst_node, fn_node, exception)) {
            return nullptr;
          }
        }
      }
    }
  }

  if (wasm_unlikely(JSCEnv::Active(call_owner) != env || !mod->module())) {
    return ThrowReleased(ctx, exception);
  }

  wasm_extern_vec_t imports_vec = {import_count, scratch.externs};
  wasm_trap_t* inst_trap = nullptr;
  wasm_instance_t* wasm_inst = wasm_instance_new(
      env->wasm_store(), mod->module(), &imports_vec, &inst_trap);
  const bool threw = call.Rethrow(exception);
  if (wasm_unlikely(threw || JSCEnv::Active(call_owner) != env ||
                    !mod->module())) {
    if (inst_trap) wasm_trap_delete(inst_trap);
    if (wasm_inst) wasm_instance_delete(wasm_inst);
    return threw ? nullptr : ThrowReleased(ctx, exception);
  }
  if (wasm_unlikely(!wasm_inst)) {
    if (inst_trap) {
      env->ThrowTrap(inst_trap, kInstanceCode, exception);
      return nullptr;
    }
    return ThrowIfException(ctx, ErrorTypes::kRuntimeError, kInstanceCode,
                            "start or initialization trapped", exception, env);
  }

  auto* inst_data = new JSCWasmInstance(env, wasm_inst);
  struct InstDataGuard {
    JSCWasmInstance* ptr;
    ~InstDataGuard() { delete ptr; }
  } inst_guard{inst_data};

  JSValueRef prototype =
      JSObjectGetProperty(ctx, env->js_instance_constructor(),
                          JSCBuiltinObjects::PrototypeStr(), exception);
  if (*exception) return nullptr;

  // JSObjectSetProperty() assigns instead of defining when the prototype chain
  // already has the name, so own properties come before the prototype.
  JSObjectRef instance_obj = JSObjectMake(ctx, class_ref(), nullptr);
  JSObjectSetPrototype(ctx, instance_obj, JSValueMakeNull(ctx));
  if (!RetainWasmRootOnJSCObject(ctx, instance_obj, env->wasm_root(),
                                 exception) ||
      (inst_node && !inst_data->keep_set().BindNode(env, instance_obj,
                                                    inst_node, exception))) {
    return nullptr;
  }

  JSObjectRef exports_obj = JSObjectMake(env->js_ctx(), nullptr, nullptr);
  JSValueRef exports_proto = JSObjectGetPrototype(ctx, exports_obj);
  JSObjectSetPrototype(ctx, exports_obj, JSValueMakeNull(ctx));
  if (!PopulateJSCExports(ctx, env, instance_obj, exports_obj, mod->module(),
                          wasm_inst, inst_data->keep_set(), exception)) {
    if (!*exception) {
      ThrowIfException(ctx, ErrorTypes::kError, kInstanceCode,
                       ErrorMessages::kInstantiationFailed_1001, exception);
    }
    return nullptr;
  }
  JSObjectSetPrototype(ctx, exports_obj, exports_proto);
  JSValueRef freeze_args[] = {exports_obj};
  JSObjectCallAsFunction(ctx, env->helper(JSCEnv::kFreeze), nullptr, 1,
                         freeze_args, exception);
  if (*exception) return nullptr;

  JSObjectSetProperty(
      ctx, instance_obj, JSString("exports"), exports_obj,
      kJSPropertyAttributeReadOnly | kJSPropertyAttributeDontDelete, exception);
  if (*exception) return nullptr;
  JSObjectSetPrototype(ctx, instance_obj, prototype);

  WASM_CHECK(JSObjectSetPrivate(instance_obj, inst_data));
  inst_guard.ptr = nullptr;
  return instance_obj;
}

}  // namespace primjs::jsc
