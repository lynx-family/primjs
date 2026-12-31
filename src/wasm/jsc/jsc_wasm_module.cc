// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/jsc_wasm_module.h"

#include <cstdlib>

#include "common/messages.h"
#include "common/wasm_utils.h"
#include "jsc/js_env_jsc.h"
#include "jsc/jsc_builtin_objects.h"
#include "jsc/jsc_class_creator.h"
#include "jsc/jsc_ext_api.h"

namespace primjs::jsc {

JSClassRef JSCWasmModule::class_ref() {
  static JSClassRef ref = InitClassRef();
  return ref;
}

JSClassRef JSCWasmModule::constructor_class_ref() {
  static JSClassRef ref = InitCtorClassRef();
  return ref;
}

JSClassRef JSCWasmModule::InitClassRef() {
  JSClassDefinition def =
      JSClassCreator::GetClassDefinition("Module", Finalize);
  return JSClassCreate(&def);
}

JSClassRef JSCWasmModule::InitCtorClassRef() {
  JSClassDefinition def = JSClassCreator::GetClassDefinition(
      "WebAssembly.Module", nullptr, CallAsConstructor);

  const JSPropertyAttributes default_attr = JSClassCreator::DefaultAttr();
  static const JSStaticValue static_values[] = {
      {"supportBase64", SupportBase64, nullptr, default_attr},
      {nullptr, nullptr, nullptr, 0}};

  def.staticValues = static_values;
  return JSClassCreate(&def);
}

JSCWasmModule::JSCWasmModule(JSCEnv* env, wasm_module_t* module)
    : store_owner_(env->store_owner()), module_(module) {
  wasm::WasmStoreOwner::Retain(store_owner_);
  store_owner_->LinkHandle(&tracked_, this, DetachOnExit);
}

JSCWasmModule::~JSCWasmModule() {
  if (store_owner_) {
    store_owner_->UnlinkHandle(&tracked_);
  }
  DetachWasmModule();
}

void JSCWasmModule::DetachWasmModule() {
  if (imports_loaded_) {
    wasm_importtype_vec_delete(&import_types_);
    imports_loaded_ = false;
  }
  if (module_) {
    wasm_module_delete(module_);
    module_ = nullptr;
  }
  wasm::WasmStoreOwner::Release(store_owner_);
}

void JSCWasmModule::DetachOnExit(wasm::WasmTrackedHandle* handle,
                                 void* exit_ctx) {
  (void)exit_ctx;
  auto* self = static_cast<JSCWasmModule*>(handle->owner_object);
  self->DetachWasmModule();
}

const wasm_importtype_vec_t* JSCWasmModule::ImportTypes() {
  if (!imports_loaded_) {
    wasm_module_imports(module_, &import_types_);
    imports_loaded_ = true;
  }
  return &import_types_;
}

bool JSCWasmModule::IsWasmModuleObject(JSContextRef ctx, JSValueRef target) {
  if (!target || !JSValueIsObjectOfClass(ctx, target, class_ref())) {
    return false;
  }
  auto* mod = static_cast<JSCWasmModule*>(
      JSObjectGetPrivate(JSValueToObject(ctx, target, nullptr)));
  return mod != nullptr && mod->module_ != nullptr;
}

void JSCWasmModule::Finalize(JSObjectRef object) {
  auto* mod = static_cast<JSCWasmModule*>(JSObjectGetPrivate(object));
  delete mod;
}

WASM_MINSIZE JSObjectRef JSCWasmModule::CreateConstructor(
    JSContextRef ctx, JSCEnv* env, JSValueRef* exception) {
  JSObjectRef ctor = JSObjectMake(ctx, constructor_class_ref(), env);
  JSObjectRef prototype = JSObjectMake(ctx, nullptr, nullptr);
  InitConstructor(ctx, ctor, "Module", prototype, exception);
  env->SetModuleConstructor(ctor);
  return ctor;
}

namespace {
// Returns false when `source` is not a BufferSource. A detached one reads as
// zero bytes, as WebIDL copies it, and never raises an exception.
WASM_MINSIZE bool ReadBufferSource(JSContextRef ctx, JSCEnv* env,
                                   JSValueRef source, wasm::WireBytes* out) {
  JSValueRef ignored_exc = nullptr;
  JSTypedArrayType type = JSValueGetTypedArrayType(ctx, source, &ignored_exc);
  if (type == kJSTypedArrayTypeNone) {
    // The C API has no DataView accessors.
    source = JSObjectCallAsFunction(ctx, env->helper(JSCEnv::kViewBytes),
                                    nullptr, 1, &source, &ignored_exc);
    if (!source || !JSValueIsObject(ctx, source)) return false;
    type = kJSTypedArrayTypeUint8Array;
  }
  JSObjectRef buffer = JSValueToObject(ctx, source, &ignored_exc);
  const uint8_t* base = nullptr;
  if (type == kJSTypedArrayTypeArrayBuffer) {
    base = static_cast<const uint8_t*>(
        JSObjectGetArrayBufferBytesPtr(ctx, buffer, &ignored_exc));
    out->size = JSObjectGetArrayBufferByteLength(ctx, buffer, &ignored_exc);
  } else {
    base = static_cast<const uint8_t*>(
        JSObjectGetTypedArrayBytesPtr(ctx, buffer, &ignored_exc));
    out->size = JSObjectGetTypedArrayByteLength(ctx, buffer, &ignored_exc);
    if (base)
      base += JSObjectGetTypedArrayByteOffset(ctx, buffer, &ignored_exc);
  }
  if (!base) out->size = 0;
  out->data = base;
  return true;
}
}  // namespace

WASM_MINSIZE JSCEnv* JSCWasmModule::ReadBytes(
    JSContextRef ctx, JSObjectRef holder, JSValueRef source, JSValueRef options,
    const char* code, wasm::WireBytes* out, JSValueRef* exception) {
  bool use_base64 = false;
  if (JSValueIsObject(ctx, options)) {
    JSValueRef encode =
        JSObjectGetProperty(ctx, JSValueToObject(ctx, options, nullptr),
                            JSString("encode"), exception);
    if (*exception) return nullptr;
    JSStringRef text = JSValueToStringCopy(ctx, encode, exception);
    if (*exception || !text) return nullptr;
    use_base64 = JSStringIsEqualToUTF8CString(text, "base64");
    JSStringRelease(text);
  }
  // No user code runs from here on.
  JSCEnv* env = JSCEnv::RequireActive(ctx, holder, code, exception);
  if (!env) return nullptr;

  wasm::WireBytes text_bytes;
  wasm::WireBytes* raw = use_base64 ? &text_bytes : out;
  if (use_base64 && JSValueIsString(ctx, source)) {
    JSStringRef text = JSValueToStringCopy(ctx, source, exception);
    if (*exception || !text) return nullptr;
    const size_t capacity = JSStringGetMaximumUTF8CStringSize(text);
    raw->owned = static_cast<uint8_t*>(std::malloc(capacity));
    const size_t written =
        raw->owned ? JSStringGetUTF8CString(
                         text, reinterpret_cast<char*>(raw->owned), capacity)
                   : 0;
    JSStringRelease(text);
    if (written == 0) {
      ThrowIfException(ctx, ErrorTypes::kError, code,
                       ErrorMessages::kMemoryAllocFailed_1001, exception);
      return nullptr;
    }
    raw->data = raw->owned;
    raw->size = written - 1;
  } else if (!ReadBufferSource(ctx, env, source, raw)) {
    ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, code,
                     ErrorMessages::kArrayBufferNeeded_1001, exception, env);
    return nullptr;
  }
  if (use_base64) {
    if (!wasm::DecodeBase64(raw->data, raw->size, &out->owned, &out->size)) {
      ThrowIfException(env->js_ctx(), ErrorTypes::kTypeError, code,
                       ErrorMessages::kArrayBufferNeeded_1003, exception, env);
      return nullptr;
    }
    out->data = out->owned;
  }
  return env;
}

WASM_MINSIZE JSObjectRef JSCWasmModule::Compile(JSContextRef ctx, JSCEnv* env,
                                                const wasm::WireBytes& bytes,
                                                const char* code,
                                                JSValueRef* exception) {
  wasm_module_t* module = NewWasmModule(env->wasm_store(), bytes);
  if (wasm_unlikely(!module)) {
    return ThrowIfException(ctx, ErrorTypes::kCompileError, code,
                            ModuleRejectReason(bytes), exception, env);
  }
  JSValueRef prototype =
      JSObjectGetProperty(ctx, env->js_module_constructor(),
                          JSCBuiltinObjects::PrototypeStr(), exception);
  JSObjectRef obj = JSObjectMake(ctx, class_ref(), nullptr);
  if (*exception ||
      !RetainWasmRootOnJSCObject(ctx, obj, env->wasm_root(), exception)) {
    wasm_module_delete(module);
    return nullptr;
  }
  JSObjectSetPrototype(ctx, obj, prototype);
  WASM_CHECK(JSObjectSetPrivate(obj, new JSCWasmModule(env, module)));
  return obj;
}

WASM_MINSIZE JSObjectRef JSCWasmModule::CallAsConstructor(
    JSContextRef ctx, JSObjectRef constructor, size_t argc,
    const JSValueRef argv[], JSValueRef* exception) {
  constexpr const char* code = "WebAssembly.Module()";
  wasm::WireBytes bytes;
  JSCEnv* env =
      ReadBytes(ctx, constructor, ArgumentAt(ctx, argc, argv, 0),
                ArgumentAt(ctx, argc, argv, 1), code, &bytes, exception);
  return env ? Compile(ctx, env, bytes, code, exception) : nullptr;
}

JSValueRef JSCWasmModule::SupportBase64(JSContextRef ctx, JSObjectRef object,
                                        JSStringRef propertyName,
                                        JSValueRef* exception) {
  (void)object;
  (void)propertyName;
  (void)exception;
  return JSValueMakeBoolean(ctx, true);
}

}  // namespace primjs::jsc
