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

inline bool LimitsMatch(const wasm_limits_t* expected, uint32_t actual_size,
                        uint32_t actual_max) {
  if (!expected || actual_size < expected->min) return false;
  if (expected->max == wasm_limits_max_default) return true;
  return actual_max != wasm_limits_max_default && actual_max <= expected->max;
}

inline void DeleteWasmValRefIfNeeded(wasm_val_t& val) {
  if (wasm_unlikely(wasm_valkind_is_ref(val.kind) && val.of.ref != nullptr)) {
    wasm_ref_delete(val.of.ref);
    val.of.ref = nullptr;
  }
}

inline bool FuncHasRefType(const wasm_func_t* func) {
  if (!func) return false;
  wasm_functype_t* ft = wasm_func_type(func);
  if (!ft) return false;
  bool has_ref = false;
  const wasm_valtype_vec_t* params = wasm_functype_params(ft);
  for (size_t i = 0; !has_ref && params && i < params->size; ++i) {
    if (wasm_valkind_is_ref(wasm_valtype_kind(params->data[i]))) {
      has_ref = true;
    }
  }
  const wasm_valtype_vec_t* results = wasm_functype_results(ft);
  for (size_t i = 0; !has_ref && results && i < results->size; ++i) {
    if (wasm_valkind_is_ref(wasm_valtype_kind(results->data[i]))) {
      has_ref = true;
    }
  }
  wasm_functype_delete(ft);
  return has_ref;
}

inline char* PrepareWasmCName(const wasm_name_t* name,
                              char (&inline_buf)[128]) {
  const char* data = name ? name->data : "";
  const size_t size = name ? name->size : 0;
  char* ptr = (size < sizeof(inline_buf))
                  ? inline_buf
                  : static_cast<char*>(std::malloc(size + 1));
  if (ptr) {
    if (size) std::memcpy(ptr, data, size);
    ptr[size] = '\0';
  }
  return ptr;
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

constexpr const int kWasmPageSize = 65536;
constexpr const uint32_t kMaxPagesNum = 65536;

using WasmResult = const char*;
constexpr const char* WasmSucceed = nullptr;

}  // namespace primjs

#endif  // SRC_WASM_COMMON_WASM_TYPE_H_
