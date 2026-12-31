// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_COMMON_WASM_TYPE_H_
#define SRC_WASM_COMMON_WASM_TYPE_H_

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "common/wasm_c_api_dispatch.h"
#include "common/wasm_utils.h"

namespace primjs {

inline WASM_MINSIZE bool LimitsMatch(const wasm_limits_t* expected,
                                     uint32_t actual_size,
                                     uint32_t actual_max) {
  if (!expected || actual_size < expected->min) return false;
  if (expected->max == wasm_limits_max_default) return true;
  return actual_max != wasm_limits_max_default && actual_max <= expected->max;
}

inline wasm_module_t* NewWasmModule(wasm_store_t* store,
                                    const wasm::WireBytes& bytes) {
  wasm_byte_vec_t binary = {
      bytes.size, reinterpret_cast<char*>(const_cast<uint8_t*>(bytes.data))};
  return wasm_module_new(store, &binary);
}

// Why `NewWasmModule` rejected `bytes`: not a Wasm binary, or an invalid one.
inline const char* ModuleRejectReason(const wasm::WireBytes& bytes) {
  static constexpr char kHeader[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
  return bytes.size < sizeof(kHeader) ||
                 std::memcmp(bytes.data, kHeader, sizeof(kHeader)) != 0
             ? "expected magic word 00 61 73 6d and version 01 00 00 00"
             : "module failed validation";
}

inline void DeleteWasmValRefIfNeeded(wasm_val_t& val) {
  if (wasm_unlikely(wasm_valkind_is_ref(val.kind) && val.of.ref != nullptr)) {
    wasm_ref_delete(val.of.ref);
    val.of.ref = nullptr;
  }
}

// Compact function signature cache without per-function std::vector overhead.
class WasmSignature {
 public:
  static constexpr size_t kInlineCap = 8;

  WasmSignature() = default;
  ~WasmSignature() { std::free(heap_kinds_); }
  WasmSignature(const WasmSignature&) = delete;
  WasmSignature& operator=(const WasmSignature&) = delete;

  bool Ensure(const wasm_func_t* func) {
    if (wasm_likely(ready_)) return true;
    return EnsureSlow(func);
  }

  bool Matches(const wasm_functype_t* expected) const;

  size_t param_count() const { return param_count_; }
  size_t result_count() const { return result_count_; }
  bool has_ref_param() const { return has_ref_param_; }
  bool has_ref_result() const { return has_ref_result_; }
  bool has_ref_type() const { return has_ref_param_ || has_ref_result_; }
  const wasm_valkind_t* param_kinds() const {
    return (param_count_ + result_count_ > kInlineCap) ? heap_kinds_
                                                       : inline_kinds_;
  }
  const wasm_valkind_t* result_kinds() const {
    return param_kinds() + param_count_;
  }

 private:
  bool EnsureSlow(const wasm_func_t* func);

  uint16_t param_count_ = 0;
  uint16_t result_count_ = 0;
  bool ready_ = false;
  bool has_ref_param_ = false;
  bool has_ref_result_ = false;
  wasm_valkind_t inline_kinds_[kInlineCap] = {};
  wasm_valkind_t* heap_kinds_ = nullptr;
};

inline bool FuncHasRefType(const wasm_func_t* func) {
  wasm_functype_t* type = func ? wasm_func_type(func) : nullptr;
  if (!type) return false;
  auto has_ref = [](const wasm_valtype_vec_t* types) {
    if (!types) return false;
    for (size_t i = 0; i < types->size; ++i) {
      if (wasm_valkind_is_ref(wasm_valtype_kind(types->data[i]))) return true;
    }
    return false;
  };
  const bool result = has_ref(wasm_functype_params(type)) ||
                      has_ref(wasm_functype_results(type));
  wasm_functype_delete(type);
  return result;
}

constexpr const int kWasmPageSize = 65536;
constexpr const uint32_t kMaxPagesNum = 65536;

}  // namespace primjs

#endif  // SRC_WASM_COMMON_WASM_TYPE_H_
