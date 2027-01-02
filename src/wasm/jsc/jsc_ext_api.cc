// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/jsc_ext_api.h"

#include <cmath>
#include <cstdlib>
#include <limits>

#include "common/js_type.h"
#include "common/messages.h"
#include "common/wasm_utils.h"
#include "jsc/js_env_jsc.h"
#include "jsc/jsc_builtin_objects.h"
#include "jsc/jsc_class_creator.h"
#include "jsc/jsc_wasm.h"

namespace primjs::jsc {

WASM_MINSIZE_HOT JSString::JSString(const wasm_name_t& name) {
  // UTF-16 never needs more units than UTF-8 needs bytes.
  JSChar inline_units[64];
  JSChar* units =
      name.size <= sizeof(inline_units) / sizeof(JSChar)
          ? inline_units
          : static_cast<JSChar*>(std::malloc(name.size * sizeof(JSChar)));
  size_t count = 0;
  // Module validation has already rejected malformed UTF-8.
  for (size_t i = 0; units && i < name.size;) {
    uint32_t c = static_cast<uint8_t>(name.data[i++]);
    if (c >= 0x80) {
      const int trailing = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
      c &= 0x3f >> trailing;
      for (int k = 0; k < trailing && i < name.size; ++k) {
        c = c << 6 | (name.data[i++] & 0x3f);
      }
    }
    if (c >= 0x10000) {
      c -= 0x10000;
      units[count++] = static_cast<JSChar>(0xd800 | c >> 10);
      c = 0xdc00 | (c & 0x3ff);
    }
    units[count++] = static_cast<JSChar>(c);
  }
  string_ = JSStringCreateWithCharacters(units, count);
  if (units != inline_units) std::free(units);
}

JSObjectRef JSFunctionMake(JSContextRef ctx, const char* name,
                           JSObjectCallAsFunctionCallback cb) {
  return JSObjectMakeFunctionWithCallback(ctx, JSString(name), cb);
}

void InitConstructor(JSContextRef ctx, JSObjectRef ctor, const char* name,
                     JSObjectRef prototype, JSValueRef* exception) {
  JSObjectSetProperty(
      ctx, ctor, JSString("length"), JSValueMakeNumber(ctx, 1),
      kJSPropertyAttributeReadOnly | kJSPropertyAttributeDontEnum, exception);
  JSValueRef name_str = JSValueMakeString(ctx, JSString(name));
  JSObjectSetProperty(ctx, ctor, JSString("name"), name_str,
                      kJSPropertyAttributeReadOnly |
                          kJSPropertyAttributeDontEnum |
                          kJSPropertyAttributeDontDelete,
                      exception);
  JSObjectSetProperty(ctx, ctor, JSCBuiltinObjects::PrototypeStr(), prototype,
                      kJSPropertyAttributeReadOnly |
                          kJSPropertyAttributeDontEnum |
                          kJSPropertyAttributeDontDelete,
                      exception);
  JSObjectSetProperty(ctx, prototype, JSString("constructor"), ctor,
                      kJSPropertyAttributeDontEnum, exception);

  SetConstructorProto(ctx, ctor, exception);
}

void Attach(JSContextRef ctx, const char* name, JSObjectRef obj,
            JSPropertyAttributes attrs, JSObjectRef parent,
            JSValueRef* exception) {
  if (!parent) {
    parent = JSContextGetGlobalObject(ctx);
  }
  JSObjectSetProperty(ctx, parent, JSString(name), obj, attrs, exception);
}

void DefineProperties(JSContextRef ctx, JSObjectRef object,
                      const PropertyDescriptor* descriptor,
                      JSValueRef* exception) {
  JSObjectRef fn = JSCBuiltinObjects::GetFnDefineProperty(ctx, exception);
  if (!fn) return;
  while (descriptor && descriptor->name) {
    DefineProperty(ctx, object, fn, *descriptor, exception);
    ++descriptor;
  }
}

void DefineProperty(JSContextRef ctx, JSObjectRef object,
                    JSObjectRef fnDefineProperty,
                    const PropertyDescriptor& descriptor,
                    JSValueRef* exception) {
  JSObjectRef desc_ref = JSObjectMake(ctx, nullptr, nullptr);
  JSObjectSetProperty(
      ctx, desc_ref, JSString("enumerable"),
      JSValueMakeBoolean(
          ctx, descriptor.attributes & PropertyAttributes::Enumerable),
      kJSPropertyAttributeNone, exception);
  JSObjectSetProperty(
      ctx, desc_ref, JSString("configurable"),
      JSValueMakeBoolean(
          ctx, descriptor.attributes & PropertyAttributes::Configurable),
      kJSPropertyAttributeNone, exception);
  if (descriptor.getter) {
    JSObjectRef getter =
        JSObjectMakeFunctionWithCallback(ctx, nullptr, descriptor.getter);
    JSObjectSetProperty(ctx, desc_ref, JSString("get"), getter,
                        kJSPropertyAttributeNone, exception);
  }
  if (descriptor.setter) {
    JSObjectRef setter =
        JSObjectMakeFunctionWithCallback(ctx, nullptr, descriptor.setter);
    JSObjectSetProperty(ctx, desc_ref, JSString("set"), setter,
                        kJSPropertyAttributeNone, exception);
  }

  JSValueRef args[] = {
      object, JSValueMakeString(ctx, JSString(descriptor.name)), desc_ref};
  JSObjectCallAsFunction(ctx, fnDefineProperty, nullptr, 3, args, exception);
}

bool HasInstance(JSContextRef ctx, JSObjectRef constructor, JSValueRef value,
                 JSValueRef* exception) {
  constexpr const char* kCodeMessages = "object instanceof WebAssembly.XXX";

  JSValueRef proto = JSObjectGetProperty(
      ctx, constructor, JSCBuiltinObjects::PrototypeStr(), exception);
  if (exception && *exception) return false;

  if (!JSValueIsObject(ctx, value)) {
    return false;
  }

  if (!JSValueIsObject(ctx, proto)) {
    ThrowIfException(
        ctx, ErrorTypes::kTypeError, kCodeMessages,
        "instanceof called on an object with an invalid prototype property",
        exception);
    return false;
  }

  JSObjectRef object = JSValueToObject(ctx, value, exception);
  if ((exception && *exception) || !object) {
    return false;
  }

  while (true) {
    JSValueRef object_value = JSObjectGetPrototype(ctx, object);
    if (!JSValueIsObject(ctx, object_value)) {
      return false;
    }

    object = JSValueToObject(ctx, object_value, exception);
    if ((exception && *exception) || !object) {
      return false;
    }

    if (JSValueIsStrictEqual(ctx, proto, object)) {
      return true;
    }
  }
}

JSValueRef ThrowCallException(JSContextRef ctx, JSObjectRef function,
                              JSObjectRef thisObject, size_t argc,
                              const JSValueRef argv[], JSValueRef* exception) {
  (void)function;
  (void)thisObject;
  (void)argc;
  (void)argv;
  return ThrowJSCError(ctx, ErrorTypes::kTypeError, "",
                       "Constructor requires 'new'", exception);
}

WASM_MINSIZE_HOT bool JSValueToUint32(JSContextRef ctx, JSValueRef value,
                                      const char* code, uint32_t* out,
                                      JSValueRef* exception) {
  JSValueRef local_exc = nullptr;
  const double number = std::trunc(JSValueToNumber(ctx, value, &local_exc));
  if (local_exc) {
    *exception = local_exc;
    return false;
  }
  // JSValueToNumber() converts a BigInt that ToNumber() would reject.
  if (!(number >= 0 && number <= std::numeric_limits<uint32_t>::max()) ||
      JSCEnv::IsBigInt(ctx, value)) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     ErrorMessages::kNoConvertibleNum_1002, exception);
    return false;
  }
  *out = static_cast<uint32_t>(number);
  return true;
}

WASM_MINSIZE bool ReadLimits(JSContextRef ctx, JSValueRef descriptor,
                             const char* code, uint32_t* initial,
                             uint32_t* maximum, bool* has_maximum,
                             JSValueRef* exception) {
  if (!JSValueIsObject(ctx, descriptor)) {
    ThrowIfException(ctx, ErrorTypes::kTypeError, code,
                     ErrorMessages::kDescriptorNeeded_1002, exception);
    return false;
  }
  JSObjectRef object = JSValueToObject(ctx, descriptor, nullptr);
  // A missing `initial` converts to NaN, which is out of range.
  JSValueRef min =
      JSObjectGetProperty(ctx, object, JSString("initial"), exception);
  if (*exception || !JSValueToUint32(ctx, min, code, initial, exception)) {
    return false;
  }
  JSValueRef max =
      JSObjectGetProperty(ctx, object, JSString("maximum"), exception);
  if (*exception) return false;
  *has_maximum = !JSValueIsUndefined(ctx, max);
  if (!*has_maximum) return true;
  if (!JSValueToUint32(ctx, max, code, maximum, exception)) return false;
  if (*maximum < *initial) {
    ThrowIfException(ctx, ErrorTypes::kRangeError, code,
                     "maximum must not be smaller than initial", exception);
    return false;
  }
  return true;
}

namespace {
// The intrinsic captured at registration. A context that has been released has
// only its globals left.
WASM_MINSIZE JSValueRef ErrorPrototype(JSContextRef ctx, const JSCEnv* env,
                                       ErrorTypes type) {
  if (!env) env = JSCWasmExt::FindEnv(ctx);
  if (env) return env->error_prototype(type);
  JSValueRef ctor = JSObjectGetProperty(ctx, JSContextGetGlobalObject(ctx),
                                        JSString(ErrorTypeName(type)), nullptr);
  if (!ctor || !JSValueIsObject(ctx, ctor)) return nullptr;
  return JSObjectGetProperty(ctx, JSValueToObject(ctx, ctor, nullptr),
                             JSCBuiltinObjects::PrototypeStr(), nullptr);
}

// Adds an own property to `object`, which has no prototype: an inherited setter
// would take the value instead, and could release the context.
WASM_MINSIZE void AddOwnProperty(JSContextRef ctx, JSObjectRef object,
                                 const char* name, JSValueRef value,
                                 JSPropertyAttributes attributes,
                                 JSValueRef prototype) {
  JSObjectSetPrototype(ctx, object, JSValueMakeNull(ctx));
  JSObjectSetProperty(ctx, object, JSString(name), value, attributes, nullptr);
  JSObjectSetPrototype(ctx, object, prototype);
}
}  // namespace

JSObjectRef ThrowIfException(JSContextRef ctx, ErrorTypes err, const char* code,
                             const char* msg, JSValueRef* exception,
                             const JSCEnv* env) {
  const char* safe_code = code ? code : "";
  const char* safe_msg = msg ? msg : "unknown error";
  WLOGE("%s: %s: %s", ErrorTypeName(err), safe_code, safe_msg);
  if (wasm_unlikely(!exception)) return nullptr;

  JSValueRef msg_value = JSValueMakeString(ctx, JSString(safe_msg));
  JSValueRef local_exc = nullptr;
  JSObjectRef error = JSObjectMakeError(ctx, 1, &msg_value, &local_exc);
  if (wasm_unlikely(!error)) {
    *exception = local_exc;
    return nullptr;
  }
  // JSObjectMakeError() already uses the intrinsic Error.prototype.
  JSValueRef proto =
      err != ErrorTypes::kError ? ErrorPrototype(ctx, env, err) : nullptr;
  if (!proto) proto = JSObjectGetPrototype(ctx, error);
  if (err == ErrorTypes::kTypeError || err == ErrorTypes::kRangeError) {
    JSObjectSetPrototype(ctx, error, proto);
  } else {
    JSObjectRef cause = JSObjectMake(ctx, nullptr, nullptr);
    AddOwnProperty(ctx, cause, "code",
                   JSValueMakeString(ctx, JSString(safe_code)),
                   kJSPropertyAttributeNone, JSObjectGetPrototype(ctx, cause));
    AddOwnProperty(ctx, error, "cause", cause, kJSPropertyAttributeDontEnum,
                   proto);
  }
  *exception = error;
  return nullptr;
}

JSValueRef ThrowJSCError(JSContextRef ctx, ErrorTypes err, const char* code,
                         const char* msg, JSValueRef* exception,
                         const JSCEnv* env) {
  ThrowIfException(ctx, err, code, msg, exception, env);
  return JSValueMakeUndefined(ctx);
}

void SetConstructorProto(JSContextRef ctx, JSObjectRef object,
                         JSValueRef* exception) {
  JSObjectRef global = JSContextGetGlobalObject(ctx);
  JSValueRef value =
      JSObjectGetProperty(ctx, global, JSString("Function"), exception);
  if (exception && *exception) return;
  JSObjectRef func_ctor = JSValueToObject(ctx, value, exception);
  if (exception && *exception) return;
  if (func_ctor) {
    JSValueRef func_proto = JSObjectGetPrototype(ctx, func_ctor);
    JSObjectSetPrototype(ctx, object, func_proto);
  }
}

bool RetainWasmRootOnJSCObject(JSContextRef ctx, JSObjectRef obj,
                               JSObjectRef wasm_root, JSValueRef* exception) {
  if (wasm_unlikely(!obj || !wasm_root)) return false;
  static JSStringRef root_prop =
      JSStringCreateWithUTF8CString(kWasmRootProperty);
  JSValueRef local_exc = nullptr;
  JSObjectSetProperty(ctx, obj, root_prop, wasm_root,
                      kJSPropertyAttributeReadOnly |
                          kJSPropertyAttributeDontEnum |
                          kJSPropertyAttributeDontDelete,
                      &local_exc);
  if (local_exc) {
    if (exception) *exception = local_exc;
    return false;
  }
  return true;
}

}  // namespace primjs::jsc
