// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_QJS_QJS_WASM_INSTANCE_H_
#define SRC_WASM_QJS_QJS_WASM_INSTANCE_H_

#include "common/wasm_store_owner.h"
#include "qjs/qjs_ext_api.h"

namespace primjs::qjs {

class QJSWasmInstance : public QJSWasmWrapperBase {
 public:
  QJSWasmInstance(LEPUSRuntime* rt, LEPUSValue wasm_root,
                  wasm::WasmStoreOwner* store_owner, wasm_instance_t* instance);
  ~QJSWasmInstance();

  static LEPUSClassID class_id() {
    return GetWasmClassId(WasmQJSClass::kInstance);
  }

  static bool Register(LEPUSContext* ctx, LEPUSValue wasm_root);
  static LEPUSValue CallAsConstructor(LEPUSContext* ctx,
                                      LEPUSValueConst new_target, int argc,
                                      LEPUSValueConst* argv);

  // Throws TypeError unless `imports` is undefined or an object.
  static bool CheckImportObject(QJSEnv* env, LEPUSValueConst imports);
  static LEPUSValue Instantiate(LEPUSContext* ctx, QJSEnv* env,
                                LEPUSValueConst module,
                                LEPUSValueConst imports);

 private:
  static void DetachInstance(QJSWasmWrapperBase* base, LEPUSRuntime* rt,
                             bool destroy_self);

  wasm_instance_t* instance_ = nullptr;
};

}  // namespace primjs::qjs

#endif  // SRC_WASM_QJS_QJS_WASM_INSTANCE_H_
