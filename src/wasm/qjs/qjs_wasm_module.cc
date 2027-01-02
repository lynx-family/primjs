// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "qjs/qjs_wasm_module.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "common/messages.h"
#include "common/wasm_utils.h"
#include "gc/trace-gc.h"
#include "qjs/js_env_qjs.h"

namespace primjs::qjs {

namespace {
// The captured DataView getters can be user functions. Keep the current
// getter and result rooted, and resolve the environment anew after each call.
LEPUSValue GetDataViewBuffer(LEPUSContext* ctx, LEPUSValueConst root,
                             LEPUSValueConst view, size_t* offset,
                             size_t* length) {
  ValueScope<2> scope(ctx);
  for (uint32_t slot = kViewByteOffsetGetter;; ++slot) {
    QJSEnv* env = ActiveEnv(root);
    if (!env) return LEPUS_EXCEPTION;
    scope.Set(0, DupValueIfRC(ctx, env->slot(slot)));
    LEPUSValue value = LEPUS_Call(ctx, scope.v[0], view, 0, nullptr);
    if (slot == kViewBufferGetter || LEPUS_IsException(value)) return value;
    scope.Set(1, value);
    uint64_t index;
    if (!ActiveEnv(root) || LEPUS_ToIndex(ctx, &index, value) < 0 ||
        index > SIZE_MAX) {
      return LEPUS_EXCEPTION;
    }
    *(slot == kViewByteOffsetGetter ? offset : length) =
        static_cast<size_t>(index);
  }
}

// Returns false when `source` is not a BufferSource. A detached one reads as
// zero bytes, as WebIDL copies it, without leaving the engine's exception
// pending.
bool ReadBufferSource(LEPUSContext* ctx, LEPUSValueConst root,
                      LEPUSValueConst source, bool is_view, LEPUSValue& buffer,
                      wasm::WireBytes* out) {
  size_t offset = 0;
  const bool whole = LEPUS_IsArrayBuffer(source);
  if (whole) {
    buffer = DupValueIfRC(ctx, source);
  } else if (LEPUS_IsTypedArray(ctx, source)) {
    buffer =
        LEPUS_GetTypedArrayBuffer(ctx, source, &offset, &out->size, nullptr);
  } else if (is_view) {
    buffer = GetDataViewBuffer(ctx, root, source, &offset, &out->size);
  } else {
    return false;
  }
  const uint8_t* base = nullptr;
  size_t buffer_size = 0;
  if (!LEPUS_IsException(buffer)) {
    base = LEPUS_GetArrayBuffer(ctx, &buffer_size, buffer);
  }
  if (base && offset <= buffer_size &&
      (whole || out->size <= buffer_size - offset)) {
    out->data = base + offset;
    if (whole) out->size = buffer_size;
  } else {
    out->size = 0;
    FreeValueIfRC(ctx, LEPUS_GetException(ctx));
  }
  return true;
}
}  // namespace

QJSWasmModule::QJSWasmModule(LEPUSRuntime* rt, LEPUSValue wasm_root,
                             wasm::WasmStoreOwner* store_owner,
                             wasm_module_t* module)
    : QJSWasmWrapperBase(rt, wasm_root, store_owner, DetachModule),
      module_(module) {
#if defined(QJS_UNITTEST)
  wasm::WasmStoreOwner::live_modules_for_testing_.fetch_add(1);
#endif
}

QJSWasmModule::~QJSWasmModule() { UnlinkAndDetach(); }

void QJSWasmModule::DetachModule(QJSWasmWrapperBase* base, LEPUSRuntime*,
                                 bool destroy_self) {
  auto* self = static_cast<QJSWasmModule*>(base);
  if (destroy_self) {
    delete self;
    return;
  }
  if (self->imports_loaded_) {
    wasm_importtype_vec_delete(&self->import_types_);
    self->imports_loaded_ = false;
  }
  if (self->module_) {
    wasm_module_delete(self->module_);
    self->module_ = nullptr;
#if defined(QJS_UNITTEST)
    wasm::WasmStoreOwner::live_modules_for_testing_.fetch_sub(1);
#endif
  }
}

const wasm_importtype_vec_t* QJSWasmModule::ImportTypes() {
  if (!imports_loaded_) {
    wasm_module_imports(module_, &import_types_);
    imports_loaded_ = true;
#if defined(QJS_UNITTEST)
    ++wasm::WasmStoreOwner::import_descriptor_enumerations_for_testing_;
#endif
  }
  return &import_types_;
}

bool QJSWasmModule::Register(LEPUSContext* ctx, LEPUSValue wasm_root) {
  static const LEPUSCFunctionListEntry static_funcs[] = {
      LEPUS_PROP_INT32_DEF("length", 1, LEPUS_PROP_CONFIGURABLE),
      LEPUS_PROP_STRING_DEF("name", "Module", LEPUS_PROP_CONFIGURABLE),
      LEPUS_CGETSET_DEF("supportBase64", SupportBase64, nullptr),
  };
  return RegisterWasmClass(ctx, wasm_root, WasmQJSClass::kModule,
                           "WebAssembly.Module", nullptr, nullptr, 0,
                           static_funcs, countof(static_funcs));
}

WASM_NOINLINE WASM_MINSIZE QJSEnv* QJSWasmModule::ReadBytes(
    LEPUSContext* ctx, LEPUSValueConst wasm_root, LEPUSValueConst source,
    LEPUSValueConst options, const char* code, LEPUSValue& buffer,
    wasm::WireBytes* out) {
  bool use_base64 = false;
  if (LEPUS_IsObject(options)) {
    ScopedValue encode(ctx, options, "encode");
    if (encode.IsException()) return nullptr;
    size_t length = 0;
    const char* text = LEPUS_ToCStringLen(ctx, &length, encode.value);
    if (!text) return nullptr;
    use_base64 = length == 6 && std::memcmp(text, "base64", 6) == 0;
    FreeCStringIfRC(ctx, text);
  }

  // The options getter and string conversion may have released the owner.
  QJSEnv* env = RequireActiveEnv(ctx, wasm_root, code);
  if (!env) return nullptr;
  const char* text = nullptr;
  bool valid = true;
  if (use_base64 && LEPUS_IsString(source)) {
    text = LEPUS_ToCStringLen(ctx, &out->size, source);
    if (!text) return nullptr;
    out->data = reinterpret_cast<const uint8_t*>(text);
  } else {
    const bool is_view = LEPUS_IsDataView(ctx, source);
    valid = ReadBufferSource(ctx, wasm_root, source, is_view, buffer, out);
    if (is_view) {
      env = RequireActiveEnv(ctx, wasm_root, code);
      if (!env) return nullptr;
    }
  }
  if (valid && use_base64) {
    valid = wasm::DecodeBase64(out->data, out->size, &out->owned, &out->size);
    FreeCStringIfRC(ctx, text);
    out->data = out->owned;
  }
  if (valid) return env;
  ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, code,
                   ErrorMessages::kArrayBufferNeeded_1005);
  return nullptr;
}

WASM_MINSIZE LEPUSValue QJSWasmModule::Compile(LEPUSContext* ctx, QJSEnv* env,
                                               const wasm::WireBytes& bytes,
                                               const char* code) {
  wasm_module_t* module = NewWasmModule(env->wasm_store(), bytes);
  if (wasm_unlikely(!module)) {
    return ThrowIfException(env->js_ctx(), ErrorTypes::kCompileError, code,
                            ModuleRejectReason(bytes), env);
  }
  LEPUSValue module_obj =
      NewWasmWrapperObject(ctx, env, WasmQJSClass::kModule, code);
  if (LEPUS_IsException(module_obj)) {
    wasm_module_delete(module);
    return LEPUS_EXCEPTION;
  }
  LEPUS_SetOpaque(module_obj,
                  new QJSWasmModule(LEPUS_GetRuntime(ctx), env->wasm_root(),
                                    env->store_owner(), module));
  return module_obj;
}

WASM_MINSIZE LEPUSValue QJSWasmModule::CallConstructor(
    LEPUSContext* ctx, LEPUSValueConst, LEPUSValueConst new_target, int argc,
    LEPUSValueConst* argv, int flags) {
  constexpr const char* code = "WebAssembly.Module()";

  if ((flags & LEPUS_CALL_FLAG_CONSTRUCTOR) == 0) {
    return LEPUS_ThrowTypeError(ctx, "must be called with new");
  }
  enum { kRoot, kBuffer, kCount };
  ValueScope<kCount> scope(ctx);
  LEPUSValue root = scope.Get(kRoot, new_target, kPrivateWasmRootProp);
  if (LEPUS_IsException(root)) return LEPUS_EXCEPTION;
  wasm::WireBytes bytes;
  QJSEnv* env =
      ReadBytes(ctx, root, ArgumentAt(argc, argv, 0), ArgumentAt(argc, argv, 1),
                code, scope.v[kBuffer], &bytes);
  return env ? Compile(ctx, env, bytes, code) : LEPUS_EXCEPTION;
}

LEPUSValue QJSWasmModule::SupportBase64(LEPUSContext* ctx,
                                        LEPUSValueConst this_val) {
  (void)this_val;
  return LEPUS_NewBool(ctx, true);
}

}  // namespace primjs::qjs
