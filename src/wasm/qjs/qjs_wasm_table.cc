// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_wasm_table.h"

#include <algorithm>
#include <cstring>

#include "common/messages.h"
#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"
#include "qjs/qjs_wasm_function.h"

namespace primjs::qjs {

QJSWasmTable::QJSWasmTable(LEPUSRuntime* rt, LEPUSValue wasm_root, QJSEnv* env,
                           wasm_table_t* table, uint32_t maximum,
                           LEPUSValue js_obj)
    : QJSWasmWrapperBase(rt, wasm_root, env->store_owner(), DetachTable),
      table_(table),
      maximum_(maximum),
      js_obj_(js_obj) {
  wasm_table_set_host_info(table_, this);
}

QJSWasmTable::~QJSWasmTable() { UnlinkAndDetach(); }

void QJSWasmTable::DetachTable(QJSWasmWrapperBase* base, LEPUSRuntime*,
                               bool destroy_self) {
  auto* self = static_cast<QJSWasmTable*>(base);
  if (destroy_self) {
    delete self;
    return;
  }
  if (self->table_) {
    if (Of(self->table_) == self) {
      wasm_table_set_host_info(self->table_, nullptr);
    }
    wasm_table_delete(self->table_);
    self->table_ = nullptr;
  }
}

bool QJSWasmTable::Register(LEPUSContext* ctx, LEPUSValue wasm_root) {
  static const LEPUSCFunctionListEntry proto_funcs[] = {
      LEPUS_CFUNC_DEF("set", 2, SetIndexCallback),
      LEPUS_CFUNC_DEF("get", 1, GetIndexCallback),
      LEPUS_CFUNC_DEF("grow", 1, GrowCallback),
      LEPUS_CGETSET_DEF("length", GetLengthCallback, nullptr),
  };
  return RegisterWasmClass(ctx, wasm_root, WasmQJSClass::kTable,
                           "WebAssembly.Table", CallAsConstructor, proto_funcs,
                           countof(proto_funcs));
}

LEPUSValue QJSWasmTable::WrapOwnedTable(LEPUSContext* ctx, QJSEnv* env,
                                        wasm_table_t* table, uint32_t maximum) {
  LEPUSValue obj = NewWasmWrapperObject(ctx, env, WasmQJSClass::kTable,
                                        "WebAssembly.Table()");
  if (LEPUS_IsException(obj)) {
    wasm_table_delete(table);
    return LEPUS_EXCEPTION;
  }
  LEPUS_SetOpaque(obj, new QJSWasmTable(LEPUS_GetRuntime(ctx), env->wasm_root(),
                                        env, table, maximum, obj));
  return obj;
}

LEPUSValue QJSWasmTable::GetOrWrapOwnedTable(LEPUSContext* ctx, QJSEnv* env,
                                             wasm_table_t* table) {
  if (QJSWasmTable* existing = Of(table)) {
    wasm_table_delete(table);
    return DupValueIfRC(ctx, existing->js_object());
  }
  uint32_t maximum = wasm_limits_max_default;
  if (wasm_tabletype_t* ttype = wasm_table_type(table)) {
    maximum = wasm_tabletype_limits(ttype)->max;
    wasm_tabletype_delete(ttype);
  }
  return WrapOwnedTable(ctx, env, table, maximum);
}

WASM_MINSIZE_HOT LEPUSValue
QJSWasmTable::CallAsConstructor(LEPUSContext* ctx, LEPUSValueConst new_target,
                                int argc, LEPUSValueConst* argv) {
  constexpr const char* code = "WebAssembly.Table()";

  ScopedValue root(ctx, new_target, kPrivateWasmRootProp);
  LEPUSValueConst table_desc = ArgumentAt(argc, argv, 0);
  wasm_limits_t limits = {0, 0};
  bool has_max = false;
  if (root.IsException() ||
      !ReadLimits(ctx, table_desc, code, &limits, &has_max)) {
    return LEPUS_EXCEPTION;
  }
  const uint32_t declared_max = has_max ? limits.max : wasm_limits_max_default;
  limits.max = std::min(declared_max, kMaxSaneTableSize);
  if (limits.min > limits.max) {
    return ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                            ErrorMessages::kInvalidTableLimits_1002);
  }

  ScopedValue element(ctx, table_desc, "element");
  if (element.IsException()) return LEPUS_EXCEPTION;
  const char* type_str = LEPUS_ToCString(ctx, element.value);
  if (!type_str) return LEPUS_EXCEPTION;
  const bool supported = (std::strcmp(type_str, "anyfunc") == 0 ||
                          std::strcmp(type_str, "funcref") == 0);
  FreeCStringIfRC(ctx, type_str);
  if (!supported) {
    return LEPUS_ThrowTypeError(ctx, ErrorMessages::kUnsupportedElemType_1002);
  }

  QJSEnv* env = RequireActiveEnv(ctx, root.value, code);
  if (!env) return LEPUS_EXCEPTION;

  // The sane cap bounds growth; importers see the declared maximum.
  wasm_table_t* table = nullptr;
  if (wasm_valtype_t* elem_type = wasm_valtype_new(WASM_FUNCREF)) {
    if (wasm_tabletype_t* ttype = wasm_tabletype_new(elem_type, &limits)) {
      table = wasm_table_new(env->wasm_store(), ttype, nullptr);
      wasm_tabletype_delete(ttype);
    } else {
      wasm_valtype_delete(elem_type);
    }
  }
  if (wasm_unlikely(!table)) {
    return LEPUS_ThrowRangeError(ctx, "Unable to create WebAssembly.Table");
  }
  return WrapOwnedTable(ctx, env, table, declared_max);
}

LEPUSValue QJSWasmTable::GetLengthCallback(LEPUSContext* ctx,
                                           LEPUSValueConst this_val) {
  auto* tbl =
      static_cast<QJSWasmTable*>(LEPUS_GetOpaque2(ctx, this_val, class_id()));
  if (!tbl ||
      !RequireActiveEnv(ctx, tbl->wasm_root(), "WebAssembly.Table.length")) {
    return LEPUS_EXCEPTION;
  }
  return LEPUS_NewInt32(ctx, static_cast<int32_t>(tbl->size()));
}

QJSWasmTable::ActiveTable QJSWasmTable::Unwrap(LEPUSContext* ctx,
                                               LEPUSValueConst this_val,
                                               int argc, LEPUSValueConst* argv,
                                               const char* code,
                                               uint32_t* number, int min_argc) {
  auto* tbl =
      static_cast<QJSWasmTable*>(LEPUS_GetOpaque2(ctx, this_val, class_id()));
  if (!tbl || !RequireActiveEnv(ctx, tbl->wasm_root(), code)) return {};
  if (argc < min_argc) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     ErrorMessages::kInvalidArgs_1007);
  } else if (JSValueToUint32(ctx, ArgumentAt(argc, argv, 0), code, number)) {
    if (QJSEnv* env = RequireActiveEnv(ctx, tbl->wasm_root(), code)) {
      return {tbl, env};
    }
  }
  return {};
}

LEPUSValue QJSWasmTable::GetIndexCallback(LEPUSContext* ctx,
                                          LEPUSValueConst this_val, int argc,
                                          LEPUSValueConst* argv) {
  constexpr const char* code = "WebAssembly.Table.get()";

  uint32_t index = 0;
  auto [tbl, env] = Unwrap(ctx, this_val, argc, argv, code, &index);
  if (!tbl) return LEPUS_EXCEPTION;

  if (wasm_unlikely(index >= tbl->size())) {
    return ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                            ErrorMessages::kOutOfBoundOperation_1006);
  }

  wasm_ref_t* ref = wasm_table_get(tbl->table_, index);
  if (!ref) return LEPUS_NULL;
  wasm_func_t* func_ref = wasm_ref_as_func(ref);
  if (!func_ref) {
    wasm_ref_delete(ref);
    return LEPUS_NULL;
  }

  const bool was_wrapped = (QJSWasmFunction::Of(func_ref) != nullptr);
  LEPUSValue wrapped = QJSWasmFunction::GetOrWrapOwnedFunc(ctx, env, func_ref);
  if (!was_wrapped) {
    if (auto* fn = static_cast<QJSWasmFunction*>(
            LEPUS_GetOpaque(wrapped, QJSWasmFunction::class_id()))) {
      HandleScope wrap_scope(ctx, &wrapped, HANDLE_TYPE_LEPUS_VALUE);
      if (!tbl->EnsureKeepNode(ctx)) {
        fn->ClearHostInfoCache();
        FreeValueIfRC(ctx, wrapped);
        return LEPUS_ThrowOutOfMemory(ctx);
      }
      fn->BindKeepNode(ctx, tbl->keep_node());
    }
  }
  return wrapped;
}

LEPUSValue QJSWasmTable::SetIndexCallback(LEPUSContext* ctx,
                                          LEPUSValueConst this_val, int argc,
                                          LEPUSValueConst* argv) {
  constexpr const char* code = "WebAssembly.Table.set()";

  uint32_t index = 0;
  auto* tbl = Unwrap(ctx, this_val, argc, argv, code, &index, 2).table;
  if (!tbl) return LEPUS_EXCEPTION;

  if (wasm_unlikely(index >= tbl->size())) {
    return ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                            ErrorMessages::kOutOfBoundOperation_1008);
  }

  const char* reason = nullptr;
  wasm_ref_t* ref = nullptr;
  if (!LEPUS_IsNull(argv[1])) {
    auto* fn = static_cast<QJSWasmFunction*>(
        LEPUS_GetOpaque(argv[1], QJSWasmFunction::class_id()));
    if (!fn) {
      reason = ErrorMessages::kInvalidTableElem_1007;
    } else if (fn->store_owner() != tbl->store_owner()) {
      reason = "Table value belongs to a different runtime";
    } else {
      const bool linked =
          fn->EnsureSignature() && fn->signature().has_ref_type()
              ? tbl->LinkKeepNodeTo(ctx, *fn, true)
              : tbl->AddKeepItem(ctx, fn->keep_node());
      if (!linked) return LEPUS_ThrowOutOfMemory(ctx);
      ref = wasm_func_as_ref(fn->function());
    }
  }
  if (!reason && !wasm_table_set(tbl->table_, index, ref)) {
    reason = "Unable to set WebAssembly.Table value";
  }
  return reason ? ThrowIfException(ctx, ErrorTypes::kTypeError, code, reason)
                : LEPUS_UNDEFINED;
}

LEPUSValue QJSWasmTable::GrowCallback(LEPUSContext* ctx,
                                      LEPUSValueConst this_val, int argc,
                                      LEPUSValueConst* argv) {
  constexpr const char* code = "WebAssembly.Table.grow()";

  uint32_t delta = 0;
  auto* tbl = Unwrap(ctx, this_val, argc, argv, code, &delta).table;
  if (!tbl) return LEPUS_EXCEPTION;

  const uint32_t old_size = tbl->size();
  if (static_cast<uint64_t>(old_size) + delta > tbl->maximum_ ||
      !wasm_table_grow(tbl->table_, delta, nullptr)) {
    return ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                            ErrorMessages::kGrowFailed_1005);
  }
  return LEPUS_NewInt32(ctx, static_cast<int32_t>(old_size));
}

}  // namespace primjs::qjs
