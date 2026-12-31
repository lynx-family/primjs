// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_WASM_JSC_EXT_API_H_
#define SRC_WASM_JSC_EXT_API_H_

#include <JavaScriptCore/JavaScriptCore.h>

#include "common/js_type.h"
#include "common/wasm_c_api_dispatch.h"
#include "common/wasm_utils.h"

namespace primjs::jsc {
class JSCEnv;

constexpr const char* kWasmRootProperty = "__PRIMJS_WASM_ROOT__";

typedef enum {
  None = 0,
  Writable = 1 << 0,
  Enumerable = 1 << 1,
  Configurable = 1 << 2,
  DefaultMethod = Enumerable | Configurable,
  DefaultProperty = Enumerable | Configurable | Writable,
} PropertyAttributes;

using JSObjectPropertyGetter = JSObjectCallAsFunctionCallback;
using JSObjectPropertySetter = JSObjectCallAsFunctionCallback;

typedef struct {
  const char* name;
  JSObjectPropertyGetter getter;
  JSObjectPropertySetter setter;
  PropertyAttributes attributes;
} PropertyDescriptor;

JSObjectRef JSFunctionMake(JSContextRef ctx, const char* name,
                           JSObjectCallAsFunctionCallback cb);

void InitConstructor(JSContextRef ctx, JSObjectRef ctor, const char* name,
                     JSObjectRef prototype, JSValueRef* exception);

void Attach(JSContextRef ctx, const char* name, JSObjectRef obj,
            JSPropertyAttributes attrs, JSObjectRef parent = nullptr,
            JSValueRef* exception = nullptr);

void DefineProperties(JSContextRef ctx, JSObjectRef object,
                      const PropertyDescriptor* descriptor,
                      JSValueRef* exception);

JSValueRef ThrowCallException(JSContextRef ctx, JSObjectRef function,
                              JSObjectRef thisObject, size_t argc,
                              const JSValueRef argv[], JSValueRef* exception);

bool HasInstance(JSContextRef ctx, JSObjectRef constructor,
                 JSValueRef possibleInstance, JSValueRef* exception);

// Callback argument `index`, or undefined when the caller passed fewer.
inline JSValueRef ArgumentAt(JSContextRef ctx, size_t argc,
                             const JSValueRef argv[], size_t index) {
  return index < argc ? argv[index] : JSValueMakeUndefined(ctx);
}

// WebIDL `[EnforceRange] unsigned long`. Runs user conversion code at most
// once and reports whatever it throws unchanged.
bool JSValueToUint32(JSContextRef ctx, JSValueRef value, const char* code,
                     uint32_t* out, JSValueRef* exception);

// Reads `initial` and `maximum` of a Memory/Table descriptor. Runs user code.
bool ReadLimits(JSContextRef ctx, JSValueRef descriptor, const char* code,
                uint32_t* initial, uint32_t* maximum, bool* has_maximum,
                JSValueRef* exception);

void DefineProperty(JSContextRef ctx, JSObjectRef object,
                    JSObjectRef fnDefineProperty,
                    const PropertyDescriptor& descriptor,
                    JSValueRef* exception = nullptr);

class JSString {
 public:
  explicit JSString(const char* name)
      : string_(JSStringCreateWithUTF8CString(name)) {}
  // Import and export names are length-delimited UTF-8 and may embed NULs.
  explicit JSString(const wasm_name_t& name);
  ~JSString() { JSStringRelease(string_); }
  operator JSStringRef() const { return string_; }

 private:
  JSStringRef string_;
};

// The WebAssembly error types take the `env` whose prototypes to use: several
// registrations can share a realm, and `ctx` can belong to another one.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold, noinline))
#endif
JSObjectRef
ThrowIfException(JSContextRef ctx, ErrorTypes err, const char* code,
                 const char* msg, JSValueRef* exception,
                 const JSCEnv* env = nullptr);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((cold, noinline))
#endif
JSValueRef
ThrowJSCError(JSContextRef ctx, ErrorTypes err, const char* code,
              const char* msg, JSValueRef* exception,
              const JSCEnv* env = nullptr);

void SetConstructorProto(JSContextRef ctx, JSObjectRef object,
                         JSValueRef* exception);

bool RetainWasmRootOnJSCObject(JSContextRef ctx, JSObjectRef obj,
                               JSObjectRef wasm_root, JSValueRef* exception);

}  // namespace primjs::jsc

#endif  // SRC_WASM_JSC_EXT_API_H_
