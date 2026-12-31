// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_QJS_QJS_WASM_MODULE_H_
#define SRC_WASM_QJS_QJS_WASM_MODULE_H_

#include "common/wasm_store_owner.h"
#include "common/wasm_type.h"
#include "qjs/qjs_ext_api.h"

namespace primjs::qjs {

class QJSEnv;

class QJSWasmModule : public QJSWasmWrapperBase {
 public:
  QJSWasmModule(LEPUSRuntime* rt, LEPUSValue wasm_root,
                wasm::WasmStoreOwner* store_owner, wasm_module_t* module);
  ~QJSWasmModule();

  static LEPUSClassID class_id() {
    return GetWasmClassId(WasmQJSClass::kModule);
  }

  static bool Register(LEPUSContext* ctx, LEPUSValue wasm_root);
  // The LEPUSClassCall of the `WebAssembly.Module` object.
  static LEPUSValue CallConstructor(LEPUSContext* ctx, LEPUSValueConst func_obj,
                                    LEPUSValueConst new_target, int argc,
                                    LEPUSValueConst* argv, int flags);

  static QJSWasmModule* FromValue(LEPUSValueConst value) {
    return static_cast<QJSWasmModule*>(LEPUS_GetOpaque(value, class_id()));
  }

  // Reads a BufferSource, or a base64 string when `options.encode` asks for it.
  // The caller roots `buffer` while using the bytes. An overridden DataView
  // getter can return a buffer that the source itself does not retain.
  // Returns the registration still active after coercion, or throws.
  static QJSEnv* ReadBytes(LEPUSContext* ctx, LEPUSValueConst wasm_root,
                           LEPUSValueConst source, LEPUSValueConst options,
                           const char* code, LEPUSValue& buffer,
                           wasm::WireBytes* out);
  static LEPUSValue Compile(LEPUSContext* ctx, QJSEnv* env,
                            const wasm::WireBytes& bytes, const char* code);

  wasm_module_t* module() const { return module_; }
  const wasm_importtype_vec_t* ImportTypes();

 private:
  static void DetachModule(QJSWasmWrapperBase* base, LEPUSRuntime* rt,
                           bool destroy_self);
  static LEPUSValue SupportBase64(LEPUSContext* ctx, LEPUSValueConst this_val);

  wasm_module_t* module_ = nullptr;
  wasm_importtype_vec_t import_types_ = {0, nullptr};
  bool imports_loaded_ = false;
};

}  // namespace primjs::qjs

#endif  // SRC_WASM_QJS_QJS_WASM_MODULE_H_
