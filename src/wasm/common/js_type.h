// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_COMMON_JS_TYPE_H_
#define SRC_WASM_COMMON_JS_TYPE_H_

#include <cstring>

#if defined(__APPLE__)
#include <JavaScriptCore/JavaScriptCore.h>
#endif

namespace primjs {

#if !defined(__APPLE__)
struct DefaultType;
using JSValueRef = const DefaultType*;
using JSObjectRef = DefaultType*;
using JSContextRef = DefaultType*;
#endif

enum class ErrorTypes {
  kError = 0,
  kCompileError,
  kLinkError,
  kRuntimeError,
  kTypeError,
  kRangeError,
};

// One string in ErrorTypes order, as a table of pointers needs relocations.
inline const char* ErrorTypeName(ErrorTypes type) {
  const char* name =
      "Error\0CompileError\0LinkError\0RuntimeError\0TypeError\0RangeError";
  for (int i = static_cast<int>(type); i > 0; --i) {
    name += std::strlen(name) + 1;
  }
  return name;
}

}  // namespace primjs

#endif  // SRC_WASM_COMMON_JS_TYPE_H_
