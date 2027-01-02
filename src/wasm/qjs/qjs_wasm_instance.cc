// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_wasm_instance.h"

#include <cstdlib>
#include <cstring>

#include "common/messages.h"
#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"
#include "qjs/qjs_wasm_function.h"
#include "qjs/qjs_wasm_memory.h"
#include "qjs/qjs_wasm_module.h"
#include "qjs/qjs_wasm_table.h"

namespace primjs::qjs {

namespace {
constexpr const char* kInstanceCode = "new WebAssembly.Instance()";

JSAtom NewNameAtom(LEPUSContext* ctx, const wasm_name_t* name) {
  return LEPUS_NewAtomLen(ctx, name->size ? name->data : "", name->size);
}

LEPUSValue GetPropertyByWasmName(LEPUSContext* ctx, LEPUSValueConst obj,
                                 const wasm_name_t* name) {
  HandleScope scope(ctx);
  const JSAtom atom = NewNameAtom(ctx, name);
  scope.PushLEPUSAtom(atom);
  LEPUSValue v = LEPUS_GetProperty(ctx, obj, atom);
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeAtom(ctx, atom);
  return v;
}

int DefineExportProperty(LEPUSContext* ctx, LEPUSValue exports_obj,
                         const wasm_name_t* name, LEPUSValue val) {
  HandleScope scope(ctx);
  const JSAtom atom = NewNameAtom(ctx, name);
  scope.PushLEPUSAtom(atom);
  const int rc = LEPUS_DefinePropertyValue(ctx, exports_obj, atom, val,
                                           LEPUS_PROP_ENUMERABLE);
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeAtom(ctx, atom);
  return rc;
}

struct ImportScratch {
  void** raw = nullptr;
  wasm_extern_t** externs = nullptr;
  wasm_func_t** bridges = nullptr;
  wasm_global_t** globals = nullptr;
  QJSWasmTable** imported_tables = nullptr;
  QJSWasmFunction** imported_funcs = nullptr;
  size_t n_bridges = 0;
  size_t n_globals = 0;
  size_t n_tables = 0;
  size_t n_imported_funcs = 0;
  bool committed = false;

  bool Init(size_t count) {
    const size_t cap = count > 0 ? count : 1;
    if (cap > SIZE_MAX / (5 * sizeof(void*))) return false;
    raw = static_cast<void**>(std::calloc(cap, 5 * sizeof(void*)));
    if (!raw) return false;
    externs = reinterpret_cast<wasm_extern_t**>(raw);
    bridges = reinterpret_cast<wasm_func_t**>(raw + cap);
    globals = reinterpret_cast<wasm_global_t**>(raw + cap * 2);
    imported_tables = reinterpret_cast<QJSWasmTable**>(raw + cap * 3);
    imported_funcs = reinterpret_cast<QJSWasmFunction**>(raw + cap * 4);
    return true;
  }

  void Cleanup() {
    for (size_t i = 0; i < n_bridges; ++i) {
      wasm_func_delete(bridges[i]);
#if defined(QJS_UNITTEST)
      if (!committed) {
        ++wasm::WasmStoreOwner::rolled_back_import_functions_for_testing_;
      }
#endif
    }
    for (size_t i = 0; i < n_globals; ++i) {
      wasm_global_delete(globals[i]);
    }
    std::free(raw);
    raw = nullptr;
  }
};

bool AppendJSKeepItem(LEPUSContext* ctx, LEPUSValue* keep_arr,
                      uint32_t* keep_len, LEPUSValueConst item) {
  if (LEPUS_IsUndefined(item) || LEPUS_IsNull(item)) return true;
  if (LEPUS_IsUndefined(*keep_arr)) {
    *keep_arr = LEPUS_NewArray(ctx);
    if (LEPUS_IsException(*keep_arr)) return false;
  }
  return LEPUS_DefinePropertyValueUint32(ctx, *keep_arr, (*keep_len)++,
                                         DupValueIfRC(ctx, item),
                                         LEPUS_PROP_C_W_E) >= 0;
}

WASM_MINSIZE_HOT bool BindModuleImports(
    const QJSWasmCall& call, QJSWasmModule* mod, LEPUSValueConst import_obj,
    ImportScratch* scratch, LEPUSValue* imports_keep,
    uint32_t* imports_keep_len, LEPUSValue* temp_keep,
    uint32_t* temp_keep_len) {
  LEPUSContext* ctx = call.context();
  const wasm_importtype_vec_t* import_types = mod->ImportTypes();
  for (size_t i = 0; i < import_types->size; ++i) {
    const wasm_importtype_t* imp = import_types->data[i];
    const wasm_externtype_t* ity = wasm_importtype_type(imp);

    // Either getter can release the context, which detaches `mod`, frees
    // `import_types` and destroys `env`.
    ValueScope<2> values(ctx);
    auto& mod_val = values.v[0];
    auto& target = values.v[1];
    mod_val =
        GetPropertyByWasmName(ctx, import_obj, wasm_importtype_module(imp));
    if (LEPUS_IsException(mod_val)) return false;
    QJSEnv* env = call.Resume(kInstanceCode);
    if (!env) return false;
    if (!LEPUS_IsObject(mod_val)) {
      ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                       "import module must be an object");
      return false;
    }
    target = GetPropertyByWasmName(ctx, mod_val, wasm_importtype_name(imp));
    if (LEPUS_IsException(target)) return false;
    env = call.Resume(kInstanceCode);
    if (!env) return false;

    // A link failure sets `reason`; otherwise !ok means an exception is
    // pending.
    const char* reason = nullptr;
    bool ok = true;
    switch (wasm_externtype_kind(ity)) {
      case WASM_EXTERN_FUNC: {
        const wasm_functype_t* expected_ft =
            wasm_externtype_as_functype_const(ity);
        if (!LEPUS_IsFunction(ctx, target)) {
          reason = "function import requires a callable";
        } else if (LEPUS_GetClassID(ctx, target) ==
                   QJSWasmFunction::class_id()) {
          auto* exported = static_cast<QJSWasmFunction*>(
              LEPUS_GetOpaque(target, QJSWasmFunction::class_id()));
          if (!exported || exported->store_owner() != env->store_owner()) {
            reason = "function import uses a different runtime";
          } else if (!exported->EnsureSignature() ||
                     !exported->signature().Matches(expected_ft)) {
            reason = "imported function does not match the expected type";
          } else {
            ok = AppendJSKeepItem(ctx, temp_keep, temp_keep_len, target);
            if (exported->HasKeepNode() ||
                exported->signature().has_ref_type()) {
              scratch->imported_funcs[scratch->n_imported_funcs++] = exported;
            }
            scratch->externs[i] = wasm_func_as_extern(exported->function());
          }
        } else if (AppendJSKeepItem(ctx, imports_keep, imports_keep_len,
                                    target)) {
          wasm_func_t* bridge =
              QJSWasmFunction::CreateImportBridge(env, target, expected_ft);
          if (wasm_unlikely(!bridge)) {
            reason = "Unable to create host function import";
          } else {
            scratch->bridges[scratch->n_bridges++] = bridge;
            scratch->externs[i] = wasm_func_as_extern(bridge);
          }
        } else {
          ok = false;
        }
        break;
      }
      case WASM_EXTERN_TABLE: {
        auto* tbl = static_cast<QJSWasmTable*>(
            LEPUS_GetOpaque(target, QJSWasmTable::class_id()));
        if (!tbl) {
          reason = "table import requires a WebAssembly.Table";
        } else if (tbl->store_owner() != env->store_owner()) {
          reason = "table import uses a different runtime";
        } else if (!LimitsMatch(wasm_tabletype_limits(
                                    wasm_externtype_as_tabletype_const(ity)),
                                tbl->size(), tbl->maximum())) {
          reason = "table import limits do not match";
        } else {
          ok = AppendJSKeepItem(ctx, temp_keep, temp_keep_len, target);
          scratch->imported_tables[scratch->n_tables++] = tbl;
          scratch->externs[i] = wasm_table_as_extern(tbl->table());
        }
        break;
      }
      case WASM_EXTERN_MEMORY: {
        auto* mem = static_cast<QJSWasmMemory*>(
            LEPUS_GetOpaque(target, QJSWasmMemory::class_id()));
        if (!mem) {
          reason = "memory import requires a WebAssembly.Memory";
        } else if (mem->store_owner() != env->store_owner()) {
          reason = "memory import uses a different runtime";
        } else if (!LimitsMatch(wasm_memorytype_limits(
                                    wasm_externtype_as_memorytype_const(ity)),
                                static_cast<uint32_t>(mem->pages()),
                                mem->maximum())) {
          reason = "memory import limits do not match";
        } else {
          ok = AppendJSKeepItem(ctx, temp_keep, temp_keep_len, target);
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
        } else if (val.kind == WASM_I64 ? !LEPUS_IsBigInt(target)
                                        : !LEPUS_IsNumber(target)) {
          reason = val.kind == WASM_I64
                       ? "i64 global import requires a BigInt"
                       : "numeric global import requires a Number";
        } else if (QJSEnv::ToWasmValueSlow(ctx, target, val.kind, &val)) {
          wasm_global_t* g =
              wasm_global_new(env->wasm_store(), expected_gt, &val);
          if (wasm_unlikely(!g)) {
            reason = "Unable to allocate global import";
          } else {
            scratch->globals[scratch->n_globals++] = g;
            scratch->externs[i] = wasm_global_as_extern(g);
          }
        } else {
          ok = false;
        }
        break;
      }
      default:
        reason = "Unsupported import kind";
        break;
    }
    if (reason) {
      ThrowIfException(env->js_ctx(), ErrorTypes::kLinkError, kInstanceCode,
                       reason, env);
      return false;
    }
    if (!ok) return false;
  }
  return true;
}

WASM_MINSIZE_HOT bool PopulateInstanceExports(LEPUSContext* ctx, QJSEnv* env,
                                              LEPUSValue exports_obj,
                                              wasm_module_t* module,
                                              wasm_instance_t* instance,
                                              QJSWasmWrapperBase& instance_keep,
                                              LEPUSValue& inst_node) {
  wasm_exporttype_vec_t export_types = {0, nullptr};
  wasm_extern_vec_t externs = {0, nullptr};
  wasm_module_exports(module, &export_types);
  wasm_instance_exports(instance, &externs);

  size_t transferred = 0;
  bool ok = (export_types.size == externs.size);
  if (!ok) {
    ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                     "wasm instance exporting failed.");
  }

  LEPUSValue wrapped = LEPUS_UNDEFINED;
  HandleScope wrap_scope(ctx, &wrapped, HANDLE_TYPE_LEPUS_VALUE);

  // Share one rooted keep node across imports and exports. A module without
  // imports may still need one for a table or reference-valued function.
  if (ok && LEPUS_IsUndefined(inst_node)) {
    for (size_t i = 0; i < externs.size; ++i) {
      wasm_extern_t* ext = externs.data[i];
      if (!ext) continue;
      const wasm_externkind_t kind = wasm_extern_kind(ext);
      if (kind == WASM_EXTERN_TABLE ||
          (kind == WASM_EXTERN_FUNC &&
           FuncHasRefType(wasm_extern_as_func(ext)))) {
        inst_node = NewQJSKeepNodeObject(ctx);
        ok = !LEPUS_IsException(inst_node);
        break;
      }
    }
  }
  if (ok && !LEPUS_IsUndefined(inst_node)) {
    instance_keep.BindKeepNode(ctx, inst_node);
  }

  QJSWasmFunction* inline_fns[16];
  QJSWasmFunction** heap_fns = nullptr;
  QJSWasmFunction** exp_fns = inline_fns;
  size_t n_exp_fns = 0;
  if (ok && externs.size > countof(inline_fns)) {
    heap_fns = static_cast<QJSWasmFunction**>(
        std::malloc(externs.size * sizeof(QJSWasmFunction*)));
    if (!heap_fns) {
      LEPUS_ThrowOutOfMemory(ctx);
      ok = false;
    } else {
      exp_fns = heap_fns;
    }
  }

  for (size_t i = 0; ok && i < externs.size; ++i) {
#if defined(QJS_UNITTEST)
    const int limit = wasm::WasmStoreOwner::fail_export_after_for_testing_;
    if (limit >= 0 && static_cast<int>(i) >= limit) {
      ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                       "wasm instance exporting failed.");
      ok = false;
      break;
    }
#endif
    wasm_extern_t* ext = externs.data[i];
    const wasm_name_t* name = wasm_exporttype_name(export_types.data[i]);
    wrapped = LEPUS_EXCEPTION;
    transferred = i + 1;

    switch (wasm_extern_kind(ext)) {
      case WASM_EXTERN_FUNC: {
        wasm_func_t* ext_func = wasm_extern_as_func(ext);
        const bool was_wrapped = (QJSWasmFunction::Of(ext_func) != nullptr);
        wrapped = QJSWasmFunction::GetOrWrapOwnedFunc(ctx, env, ext_func);
        if (!LEPUS_IsException(wrapped) && LEPUS_IsObject(wrapped)) {
          if (auto* fn = static_cast<QJSWasmFunction*>(
                  LEPUS_GetOpaque(wrapped, QJSWasmFunction::class_id()))) {
            if (!was_wrapped) {
              exp_fns[n_exp_fns++] = fn;
              if (!LEPUS_IsUndefined(inst_node))
                fn->BindKeepNode(ctx, inst_node);
            }
          }
        }
        break;
      }
      case WASM_EXTERN_MEMORY:
        wrapped = QJSWasmMemory::GetOrWrapOwnedMemory(
            ctx, env, wasm_extern_as_memory(ext));
        break;
      case WASM_EXTERN_TABLE:
        wrapped = QJSWasmTable::GetOrWrapOwnedTable(ctx, env,
                                                    wasm_extern_as_table(ext));
        if (!LEPUS_IsException(wrapped) && LEPUS_IsObject(wrapped)) {
          if (auto* tbl = static_cast<QJSWasmTable*>(
                  LEPUS_GetOpaque(wrapped, QJSWasmTable::class_id()))) {
            if (!tbl->HasKeepNode()) {
              tbl->BindKeepNode(ctx, inst_node);
            } else if (!instance_keep.LinkKeepNodeTo(ctx, *tbl, true)) {
              FreeValueIfRC(ctx, wrapped);
              wrapped = LEPUS_ThrowOutOfMemory(ctx);
            }
          }
        }
        break;
      case WASM_EXTERN_GLOBAL: {
        wasm_global_t* g = wasm_extern_as_global(ext);
        wasm_val_t gv = WASM_INIT_VAL;
        wasm_global_get(g, &gv);
        wasm_global_delete(g);
        LEPUSValue js_val = QJSEnv::FromWasmValueSlow(ctx, gv);
        DeleteWasmValRefIfNeeded(gv);
        if (!LEPUS_IsException(js_val)) {
          HandleScope gv_scope(ctx, &js_val, HANDLE_TYPE_LEPUS_VALUE);
          wrapped = LEPUS_NewObject(env->js_ctx());
          if (LEPUS_IsException(wrapped)) {
            FreeValueIfRC(ctx, js_val);
          } else if (LEPUS_DefinePropertyValueStr(ctx, wrapped, "value", js_val,
                                                  LEPUS_PROP_ENUMERABLE) < 0) {
            FreeValueIfRC(ctx, wrapped);
            wrapped = LEPUS_EXCEPTION;
          }
        }
        break;
      }
      default:
        transferred = i;
        ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                         "wasm instance exporting failed.");
        break;
    }

    if (LEPUS_IsException(wrapped) ||
        DefineExportProperty(ctx, exports_obj, name, wrapped) < 0) {
      ok = false;
      break;
    }
    wrapped = LEPUS_UNDEFINED;
  }
#if defined(QJS_UNITTEST)
  const int final_limit = wasm::WasmStoreOwner::fail_export_after_for_testing_;
  if (ok && final_limit >= 0 &&
      static_cast<size_t>(final_limit) <= externs.size) {
    ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                     "wasm instance exporting failed.");
    ok = false;
  }
#endif
  if (!ok) {
    for (size_t fi = 0; fi < n_exp_fns; ++fi) {
      exp_fns[fi]->ClearHostInfoCache();
    }
  }
  std::free(heap_fns);
  wasm_exporttype_vec_delete(&export_types);
  for (size_t i = 0; i < transferred && i < externs.size; ++i) {
    externs.data[i] = nullptr;
  }
  wasm_extern_vec_delete(&externs);
  return ok;
}
}  // namespace

QJSWasmInstance::QJSWasmInstance(LEPUSRuntime* rt, LEPUSValue wasm_root,
                                 wasm::WasmStoreOwner* store_owner,
                                 wasm_instance_t* instance)
    : QJSWasmWrapperBase(rt, wasm_root, store_owner, DetachInstance),
      instance_(instance) {
#if defined(QJS_UNITTEST)
  wasm::WasmStoreOwner::live_instances_for_testing_.fetch_add(1);
#endif
}

QJSWasmInstance::~QJSWasmInstance() { UnlinkAndDetach(); }

void QJSWasmInstance::DetachInstance(QJSWasmWrapperBase* base, LEPUSRuntime*,
                                     bool destroy_self) {
  auto* self = static_cast<QJSWasmInstance*>(base);
  if (destroy_self) {
    delete self;
    return;
  }
  if (self->instance_) {
    wasm_instance_delete(self->instance_);
    self->instance_ = nullptr;
#if defined(QJS_UNITTEST)
    wasm::WasmStoreOwner::live_instances_for_testing_.fetch_sub(1);
#endif
  }
}

bool QJSWasmInstance::Register(LEPUSContext* ctx, LEPUSValue wasm_root) {
  return RegisterWasmClass(ctx, wasm_root, WasmQJSClass::kInstance,
                           "WebAssembly.Instance", CallAsConstructor);
}

WASM_MINSIZE LEPUSValue QJSWasmInstance::CallAsConstructor(
    LEPUSContext* ctx, LEPUSValueConst new_target, int argc,
    LEPUSValueConst* argv) {
  ScopedValue root(ctx, new_target, kPrivateWasmRootProp);
  QJSEnv* env = root.IsException()
                    ? nullptr
                    : RequireActiveEnv(ctx, root.value, kInstanceCode);
  return env ? Instantiate(ctx, env, ArgumentAt(argc, argv, 0),
                           ArgumentAt(argc, argv, 1))
             : LEPUS_EXCEPTION;
}

WASM_MINSIZE bool QJSWasmInstance::CheckImportObject(QJSEnv* env,
                                                     LEPUSValueConst imports) {
  if (LEPUS_IsUndefined(imports) || LEPUS_IsObject(imports)) return true;
  ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
                   "import object must be an object");
  return false;
}

WASM_MINSIZE_HOT LEPUSValue QJSWasmInstance::Instantiate(
    LEPUSContext* ctx, QJSEnv* env, LEPUSValueConst module,
    LEPUSValueConst import_obj) {
  QJSWasmModule* mod = QJSWasmModule::FromValue(module);
  if (!mod || !mod->module() || mod->store_owner() != env->store_owner()) {
    return ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError,
                            kInstanceCode, ErrorMessages::kModuleNeeded_1006);
  }
  if (!CheckImportObject(env, import_obj)) return LEPUS_EXCEPTION;

  const size_t import_count = mod->ImportTypes()->size;
  if (import_count && LEPUS_IsUndefined(import_obj)) {
    return ThrowIfException(
        env->js_ctx(), ErrorTypes::kTypeError, kInstanceCode,
        "Imports argument must be present and must be an object");
  }

  ImportScratch scratch;
  if (wasm_unlikely(!scratch.Init(import_count))) {
    return LEPUS_ThrowOutOfMemory(ctx);
  }
  // User code below can release the context; the store has to outlive the
  // externs held in `scratch`.
  QJSWasmCall call(ctx, env);

  enum { kImports, kTemp, kNode, kInstance, kExports, kCount };
  ValueScope<kCount> scope(ctx);
  auto& imports_keep = scope.v[kImports];
  auto& temp_keep = scope.v[kTemp];
  auto& inst_node = scope.v[kNode];
  auto& instance_obj = scope.v[kInstance];
  auto& exported_obj = scope.v[kExports];
  uint32_t imports_keep_len = 0;
  uint32_t temp_keep_len = 0;
  LEPUSValue ret_val = LEPUS_EXCEPTION;

  if (import_count > 0) {
    if (!BindModuleImports(call, mod, import_obj, &scratch, &imports_keep,
                           &imports_keep_len, &temp_keep, &temp_keep_len)) {
      goto cleanup;
    }
    if (!LEPUS_IsUndefined(imports_keep) || scratch.n_tables > 0 ||
        scratch.n_imported_funcs > 0) {
      inst_node = NewQJSKeepNodeObject(ctx);
      if (LEPUS_IsException(inst_node)) goto cleanup;
      bool linked = QJSKeepNodeAddItem(ctx, inst_node, imports_keep);
      for (size_t i = 0; linked && i < scratch.n_tables; ++i) {
        QJSWasmTable* tbl = scratch.imported_tables[i];
        linked = tbl->EnsureKeepNode(ctx) &&
                 QJSKeepNodeLink(ctx, inst_node, tbl->keep_node(), true);
      }
      for (size_t k = 0; linked && k < scratch.n_imported_funcs; ++k) {
        // Functions without reference types are only here for their keep node.
        QJSWasmFunction* fn = scratch.imported_funcs[k];
        linked = fn->EnsureKeepNode(ctx) &&
                 QJSKeepNodeLink(ctx, inst_node, fn->keep_node(),
                                 fn->signature().has_ref_type());
      }
      if (!linked) {
        LEPUS_ThrowOutOfMemory(ctx);
        goto cleanup;
      }
    }
  }

  {
    wasm_extern_vec_t imports_vec = {import_count, scratch.externs};
    wasm_trap_t* inst_trap = nullptr;
    wasm_instance_t* wasm_inst = wasm_instance_new(call.store(), mod->module(),
                                                   &imports_vec, &inst_trap);
    env = call.Resume(kInstanceCode);
    if (wasm_unlikely(!env)) {
      // The start function released the context.
      if (inst_trap) wasm_trap_delete(inst_trap);
      if (wasm_inst) wasm_instance_delete(wasm_inst);
      goto cleanup;
    }
    if (wasm_unlikely(!wasm_inst)) {
      if (inst_trap) {
        ret_val = env->ThrowTrap(inst_trap, kInstanceCode);
      } else {
        LEPUSValue pending;
        ret_val =
            env->TakeWasmException(&pending)
                ? LEPUS_Throw(ctx, pending)
                : ThrowIfException(env->js_ctx(), ErrorTypes::kRuntimeError,
                                   kInstanceCode,
                                   "start or initialization trapped", env);
      }
      goto cleanup;
    }

    scratch.committed = true;

    instance_obj =
        NewWasmWrapperObject(ctx, env, WasmQJSClass::kInstance, kInstanceCode);
    if (LEPUS_IsException(instance_obj)) {
      wasm_instance_delete(wasm_inst);
      goto cleanup;
    }

    auto* opaque = new QJSWasmInstance(LEPUS_GetRuntime(ctx), env->wasm_root(),
                                       env->store_owner(), wasm_inst);

    exported_obj = LEPUS_NewObject(env->js_ctx());
    // Every entry is read-only, so preventing extensions freezes the namespace.
    if (!LEPUS_IsException(exported_obj) &&
        PopulateInstanceExports(ctx, env, exported_obj, mod->module(),
                                wasm_inst, *opaque, inst_node) &&
        LEPUS_PreventExtensions(ctx, exported_obj) >= 0 &&
        LEPUS_DefinePropertyValueStr(ctx, instance_obj, "exports",
                                     DupValueIfRC(ctx, exported_obj),
                                     LEPUS_PROP_ENUMERABLE) >= 0) {
      LockQJSEnvMark();
      LEPUS_SetOpaque(instance_obj, opaque);
      UnlockQJSEnvMark();
      ret_val = scope.Take(kInstance);
    } else {
      opaque->ReleaseRoot(LEPUS_GetRuntime(ctx));
      delete opaque;
    }
  }

cleanup:
#if defined(QJS_UNITTEST)
  if (!scratch.committed && scratch.n_tables == 0) {
    wasm::WasmStoreOwner::rolled_back_import_callbacks_for_testing_ +=
        imports_keep_len;
  }
#endif
  scratch.Cleanup();
  return ret_val;
}

}  // namespace primjs::qjs
