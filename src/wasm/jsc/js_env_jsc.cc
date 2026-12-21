// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "jsc/js_env_jsc.h"

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "common/wasm_log.h"
#include "jsc/jsc_ext_api.h"
#include "jsc/jsc_wasm_function.h"

#if (defined(__IPHONE_18_0) && defined(__IPHONE_OS_VERSION_MAX_ALLOWED) && \
     (__IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_18_0)) ||                \
    (defined(__MAC_15_0) && defined(__MAC_OS_X_VERSION_MAX_ALLOWED) &&     \
     (__MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_0))
#define PRIMJS_JSC_HAS_BIGINT_C_API 1
#else
#define PRIMJS_JSC_HAS_BIGINT_C_API 0
#endif

namespace primjs::jsc {

namespace {
bool PushObjSlot(JSObjectRef*& arr, size_t& count, size_t& cap,
                 JSObjectRef val) {
  if (count == cap) {
    if (cap > SIZE_MAX / (2 * sizeof(JSObjectRef))) return false;
    const size_t new_cap = cap ? cap * 2 : 8;
    auto* grown = static_cast<JSObjectRef*>(
        std::realloc(arr, new_cap * sizeof(JSObjectRef)));
    if (!grown) return false;
    arr = grown;
    cap = new_cap;
  }
  arr[count++] = val;
  return true;
}
}  // namespace

WASM_MINSIZE JSCEnv::JSCEnv(JSContextRef ctx, std::atomic_bool* ctx_invalid,
                            wasm::WasmStoreOwner* store_owner)
    : js_ctx_(ctx),
      undef_val_(ctx ? JSValueMakeUndefined(ctx) : nullptr),
      ctx_invalid_(ctx_invalid),
      store_owner_(store_owner) {
  (void)JSCWasmFunction::class_id();

  JSValueRef exception = nullptr;
  if (__builtin_available(macos 12.0, ios 15.0, *)) {
    js_bigint64_array_ = JSObjectMakeTypedArray(
        js_ctx_, kJSTypedArrayTypeBigInt64Array, 1, &exception);
    if (!exception && js_bigint64_array_) {
      JSValueProtect(js_ctx_, js_bigint64_array_);
    } else {
      js_bigint64_array_ = nullptr;
    }
  }

  static constexpr char kInitHelpersSrc[] =
      "(()=>{const m=new WeakMap(),s=Function.prototype.call.bind("
      "WeakMap.prototype.set,m),S=typeof Set==='function'?Set:null,"
      "A=S?Function.prototype.call.bind(Set.prototype.add):null,"
      "d=Object.defineProperty,"
      "W=typeof WeakRef==='function'?WeakRef:null,"
      "r=W?Function.prototype.call.bind(W.prototype.deref):null,"
      "w=W?(o)=>new W(o):null,"
      "t=(typeof ArrayBuffer==='function'&&ArrayBuffer.prototype&&"
      "typeof ArrayBuffer.prototype.transfer==='function')?"
      "Function.prototype.call.bind(ArrayBuffer.prototype.transfer):null,"
      "b=Object.setPrototypeOf([],null);let n=64;"
      "const k=(W&&t)?(x)=>{if(b.length>=n){let j=0;"
      "for(let i=0;i<b.length;++i)if(r(b[i])!==undefined)b[j++]=b[i];"
      "b.length=j;n=j<32?64:j*2;}b[b.length]=new W(x);}:null,"
      "x=(W&&t)?()=>{for(let i=0;i<b.length;++i){const y=r(b[i]);"
      "if(y!==undefined){try{t(y,0);}catch(_){}}}b.length=0;n=64;}:null,"
      "a=A?(o,u,v)=>{if(!u)u=new S();if(v!==undefined&&v!==null&&v!==u)A(u,v);"
      "if(o)s(o,u);return u;}"
      ":(o,u,v)=>{if(!u)u=Object.setPrototypeOf([],null);"
      "if(v!==undefined&&v!==null&&v!==u){let f=false;"
      "for(let i=0;i<u.length;++i)if(u[i]===v){f=true;break;}"
      "if(!f)d(u,u.length,{__proto__:null,value:v,configurable:true,"
      "enumerable:true,writable:true});}if(o)s(o,u);return u;};"
      "return[a,k,x,w,r];})()";
  JSValueRef helpers_exc = nullptr;
  JSValueRef helpers_val = JSEvaluateScript(js_ctx_, JSString(kInitHelpersSrc),
                                            nullptr, nullptr, 1, &helpers_exc);
  if (!helpers_exc && helpers_val && JSValueIsObject(js_ctx_, helpers_val)) {
    JSObjectRef helpers_obj = JSValueToObject(js_ctx_, helpers_val, nullptr);
    if (helpers_obj) {
      JSObjectRef* slots[5] = {&keep_attach_fn_, &track_buffer_fn_,
                               &detach_buffers_fn_, &make_weak_ref_fn_,
                               &deref_weak_ref_fn_};
      for (unsigned idx = 0; idx < 5; ++idx) {
        JSValueRef local_exc = nullptr;
        JSValueRef v =
            JSObjectGetPropertyAtIndex(js_ctx_, helpers_obj, idx, &local_exc);
        if (!local_exc && v && JSValueIsObject(js_ctx_, v)) {
          *slots[idx] = JSValueToObject(js_ctx_, v, nullptr);
          if (*slots[idx]) JSValueProtect(js_ctx_, *slots[idx]);
        }
      }
    }
  }
}

JSCEnv::~JSCEnv() {
  std::free(protected_roots_);
  std::free(deferred_unprotects_);
}

WASM_MINSIZE void JSCEnv::Finalize() {
  for (size_t i = 0; i < protected_count_; ++i) {
    JSValueUnprotect(js_ctx_, protected_roots_[i]);
  }
  std::free(protected_roots_);
  protected_roots_ = nullptr;
  protected_count_ = 0;
  protected_cap_ = 0;

  for (size_t i = 0; i < deferred_unprotect_count_; ++i) {
    JSValueUnprotect(js_ctx_, deferred_unprotects_[i]);
  }
  std::free(deferred_unprotects_);
  deferred_unprotects_ = nullptr;
  deferred_unprotect_count_ = 0;
  deferred_unprotect_cap_ = 0;

  if (pending_wasm_exception_) {
    JSValueUnprotect(js_ctx_, pending_wasm_exception_);
    pending_wasm_exception_ = nullptr;
  }
  JSObjectRef* helpers[] = {&js_bigint64_array_, &keep_attach_fn_,
                            &track_buffer_fn_,   &detach_buffers_fn_,
                            &make_weak_ref_fn_,  &deref_weak_ref_fn_};
  for (JSObjectRef* slot : helpers) {
    if (*slot) {
      JSValueUnprotect(js_ctx_, *slot);
      *slot = nullptr;
    }
  }
  JSObjectRef* ctors[] = {&js_memory_constructor_, &js_table_constructor_,
                          &js_module_constructor_, &js_instance_constructor_};
  for (JSObjectRef* ctor : ctors) {
    if (*ctor) {
      if (JSObjectGetPrivate(*ctor) == this) {
        JSObjectSetPrivate(*ctor, nullptr);
      }
      JSValueUnprotect(js_ctx_, *ctor);
      *ctor = nullptr;
    }
  }
  wasm_root_ = nullptr;
}

WASM_MINSIZE void JSCEnv::SetCachedConstructor(JSObjectRef& slot,
                                               JSObjectRef constructor) {
  if (slot) JSValueUnprotect(js_ctx_, slot);
  slot = constructor;
  if (constructor) JSValueProtect(js_ctx_, constructor);
}

void JSCEnv::FlushDeferredUnprotects() {
  if (store_owner_ && wasm_unlikely(store_owner_->HasDeferredKeeps())) {
    store_owner_->DrainDeferredKeepsOnJSThread();
  }
  if (wasm_likely(deferred_unprotect_count_ == 0)) return;
  JSObjectRef* batch = deferred_unprotects_;
  const size_t n = deferred_unprotect_count_;
  deferred_unprotects_ = nullptr;
  deferred_unprotect_count_ = 0;
  deferred_unprotect_cap_ = 0;
  for (size_t i = 0; i < n; ++i) {
    JSValueUnprotect(js_ctx_, batch[i]);
  }
  std::free(batch);
}

WASM_MINSIZE JSObjectRef JSCEnv::UpdateKeepNode(JSObjectRef owner_obj,
                                                JSObjectRef node_obj,
                                                JSObjectRef item_obj,
                                                JSValueRef* exception) {
  if (wasm_unlikely(!keep_attach_fn_ || !js_ctx_)) {
    ThrowIfException(js_ctx_, ErrorTypes::kError, "WebAssembly",
                     "Unable to retain WebAssembly import reference",
                     exception);
    return nullptr;
  }
  JSValueRef argv[3] = {
      owner_obj ? static_cast<JSValueRef>(owner_obj) : undef_val_,
      node_obj ? static_cast<JSValueRef>(node_obj) : undef_val_,
      item_obj ? static_cast<JSValueRef>(item_obj) : undef_val_};
  JSValueRef local_exc = nullptr;
  JSValueRef res = JSObjectCallAsFunction(js_ctx_, keep_attach_fn_, nullptr, 3,
                                          argv, &local_exc);
  if (wasm_unlikely(local_exc != nullptr || !res ||
                    !JSValueIsObject(js_ctx_, res))) {
    if (local_exc) {
      if (exception) *exception = local_exc;
    } else {
      ThrowIfException(js_ctx_, ErrorTypes::kError, "WebAssembly",
                       "Unable to retain WebAssembly import reference",
                       exception);
    }
    return nullptr;
  }
  return JSValueToObject(js_ctx_, res, exception);
}

WASM_MINSIZE bool JSCKeepSet::EnsureNode(JSCEnv* env, JSObjectRef owner_obj,
                                         JSValueRef* exception) {
  if (node_) return true;
  if (wasm_unlikely(!env || !owner_obj)) return false;
  node_ = env->UpdateKeepNode(owner_obj, nullptr, nullptr, exception);
  return node_ != nullptr;
}

WASM_MINSIZE bool JSCKeepSet::BindNode(JSCEnv* env, JSObjectRef owner_obj,
                                       JSObjectRef existing_node,
                                       JSValueRef* exception) {
  if (!existing_node) return true;
  if (wasm_unlikely(!env || !owner_obj)) return false;
  JSObjectRef bound =
      env->UpdateKeepNode(owner_obj, existing_node, nullptr, exception);
  if (!bound) return false;
  node_ = bound;
  return true;
}

WASM_MINSIZE bool JSCKeepSet::AddItem(JSCEnv* env, JSObjectRef owner_obj,
                                      JSObjectRef item, JSValueRef* exception) {
  if (!item) return true;
  if (wasm_unlikely(!env)) return false;
  JSObjectRef updated =
      env->UpdateKeepNode(node_ ? nullptr : owner_obj, node_, item, exception);
  if (!updated) return false;
  node_ = updated;
  return true;
}

WASM_MINSIZE bool JSCKeepSet::LinkTo(JSCEnv* env, JSObjectRef owner_obj,
                                     JSCKeepSet& target,
                                     JSObjectRef target_owner_obj,
                                     bool symmetric, JSValueRef* exception) {
  if (&target == this) return true;
  if (!EnsureNode(env, owner_obj, exception) ||
      !target.EnsureNode(env, target_owner_obj, exception)) {
    return false;
  }
  if (node_ == target.node_) return true;
  if (!env->UpdateKeepNode(nullptr, node_, target.node_, exception)) {
    return false;
  }
  if (symmetric &&
      !env->UpdateKeepNode(nullptr, target.node_, node_, exception)) {
    return false;
  }
  return true;
}

WASM_MINSIZE bool JSCEnv::ProtectWasmObject(JSObjectRef value,
                                            bool track_for_exit_detach) {
  FlushDeferredUnprotects();
  if (!value) return false;
  if (!PushObjSlot(protected_roots_, protected_count_, protected_cap_, value)) {
    return false;
  }
  JSValueProtect(js_ctx_, value);
  if (track_for_exit_detach && track_buffer_fn_) {
    JSValueRef argv[1] = {value};
    JSValueRef ignored_exc = nullptr;
    JSObjectCallAsFunction(js_ctx_, track_buffer_fn_, nullptr, 1, argv,
                           &ignored_exc);
  }
  return true;
}

WASM_MINSIZE void JSCEnv::DetachAllWasmMemoryBuffers() {
  if (!detach_buffers_fn_ || !js_ctx_) return;
  JSValueRef ignored_exc = nullptr;
  JSObjectCallAsFunction(js_ctx_, detach_buffers_fn_, nullptr, 0, nullptr,
                         &ignored_exc);
}

WASM_MINSIZE void JSCEnv::UnprotectWasmObjectLater(JSObjectRef value) {
  if (!value) return;
  for (size_t i = protected_count_; i-- > 0;) {
    if (protected_roots_[i] == value) {
      if (PushObjSlot(deferred_unprotects_, deferred_unprotect_count_,
                      deferred_unprotect_cap_, value)) {
        protected_roots_[i] = protected_roots_[--protected_count_];
      }
      return;
    }
  }
}

WASM_MINSIZE void JSCEnv::UnprotectWasmObject(JSObjectRef value) {
  if (!value) return;
  for (size_t i = protected_count_; i-- > 0;) {
    if (protected_roots_[i] == value) {
      protected_roots_[i] = protected_roots_[--protected_count_];
      JSValueUnprotect(js_ctx_, value);
      return;
    }
  }
}

WASM_MINSIZE JSObjectRef JSCEnv::CreateWeakWrapperRef(JSObjectRef target,
                                                      JSValueRef* exception) {
  FlushDeferredUnprotects();
  if (!target || !make_weak_ref_fn_ || !js_ctx_) return nullptr;
  JSValueRef argv[1] = {target};
  JSValueRef local_exc = nullptr;
  JSValueRef wr_val = JSObjectCallAsFunction(js_ctx_, make_weak_ref_fn_,
                                             nullptr, 1, argv, &local_exc);
  if (local_exc) {
    if (exception) *exception = local_exc;
    return nullptr;
  }
  if (!wr_val || !JSValueIsObject(js_ctx_, wr_val)) {
    ThrowIfException(js_ctx_, ErrorTypes::kError, "WebAssembly",
                     "Unable to create wrapper reference", exception);
    return nullptr;
  }
  JSObjectRef wr_obj = JSValueToObject(js_ctx_, wr_val, exception);
  if ((exception && *exception) || !wr_obj) return nullptr;
  if (!ProtectWasmObject(wr_obj, false)) {
    ThrowIfException(js_ctx_, ErrorTypes::kError, "WebAssembly",
                     "Out of memory", exception);
    return nullptr;
  }
  return wr_obj;
}

JSObjectRef JSCEnv::DerefWeakWrapperRef(JSObjectRef weak_ref,
                                        JSClassRef expected_class,
                                        void* expected_private,
                                        JSValueRef* exception) {
  if (!weak_ref || !deref_weak_ref_fn_ || !js_ctx_) return nullptr;
  JSValueRef argv[1] = {weak_ref};
  JSValueRef local_exc = nullptr;
  JSValueRef val = JSObjectCallAsFunction(js_ctx_, deref_weak_ref_fn_, nullptr,
                                          1, argv, &local_exc);
  if (local_exc) {
    if (exception) *exception = local_exc;
    return nullptr;
  }
  if (!val || !JSValueIsObjectOfClass(js_ctx_, val, expected_class)) {
    return nullptr;
  }
  JSObjectRef obj = JSValueToObject(js_ctx_, val, nullptr);
  if (!obj || JSObjectGetPrivate(obj) != expected_private) {
    return nullptr;
  }
  return obj;
}

bool JSCEnv::IsBigInt(JSValueRef val) const {
#if PRIMJS_JSC_HAS_BIGINT_C_API
  if (__builtin_available(macos 15.0, ios 18.0, *)) {
    return JSValueIsBigInt(js_ctx_, val);
  }
#endif
  if (__builtin_available(macos 10.15, ios 13.0, *)) {
    return val != nullptr && !JSValueIsObject(js_ctx_, val) &&
           !JSValueIsUndefined(js_ctx_, val) && !JSValueIsNull(js_ctx_, val) &&
           !JSValueIsBoolean(js_ctx_, val) && !JSValueIsNumber(js_ctx_, val) &&
           !JSValueIsString(js_ctx_, val) && !JSValueIsSymbol(js_ctx_, val);
  }
  return false;
}

bool JSCEnv::MakeBigInt64(int64_t num, JSValueRef* result,
                          JSValueRef* exception) {
  JSValueRef local_exception = nullptr;
  JSValueRef* exception_out = exception ? exception : &local_exception;
  *exception_out = nullptr;
#if PRIMJS_JSC_HAS_BIGINT_C_API
  if (__builtin_available(macos 15.0, ios 18.0, *)) {
    *result = JSBigIntCreateWithInt64(js_ctx_, num, exception_out);
    return *exception_out == nullptr && *result != nullptr;
  }
#endif
  if (!js_bigint64_array_) {
    ThrowIfException(js_ctx_, ErrorTypes::kTypeError, "",
                     "BigInt conversion is unavailable", exception_out);
    return false;
  }
  void* bytes =
      JSObjectGetTypedArrayBytesPtr(js_ctx_, js_bigint64_array_, exception_out);
  if (*exception_out || !bytes) return false;
  std::memcpy(bytes, &num, sizeof(num));
  *result =
      JSObjectGetPropertyAtIndex(js_ctx_, js_bigint64_array_, 0, exception_out);
  return *exception_out == nullptr && *result != nullptr;
}

void JSCEnv::ValueToBigInt64(int64_t& i64, JSValueRef val,
                             JSValueRef& exception) {
  exception = nullptr;
  if (!val || JSValueIsUndefined(js_ctx_, val) || JSValueIsNull(js_ctx_, val) ||
      JSValueIsNumber(js_ctx_, val)) {
    ThrowIfException(js_ctx_, ErrorTypes::kTypeError, "",
                     "Undefined or Null or Number cannot convert to BigInt",
                     &exception);
    return;
  }
#if PRIMJS_JSC_HAS_BIGINT_C_API
  if (__builtin_available(macos 15.0, ios 18.0, *)) {
    if (JSValueIsBigInt(js_ctx_, val)) {
      i64 = JSValueToInt64(js_ctx_, val, &exception);
      return;
    }
  }
#endif
  if (!js_bigint64_array_) {
    ThrowIfException(js_ctx_, ErrorTypes::kTypeError, "",
                     "BigInt conversion is unavailable", &exception);
    return;
  }
  JSObjectSetPropertyAtIndex(js_ctx_, js_bigint64_array_, 0, val, &exception);
  if (exception) return;
  void* bytes =
      JSObjectGetTypedArrayBytesPtr(js_ctx_, js_bigint64_array_, &exception);
  if (exception || !bytes) return;
  std::memcpy(&i64, bytes, sizeof(i64));
}

void JSCEnv::ValueToInt32(int32_t& i32, JSValueRef val, JSValueRef& exception) {
  exception = nullptr;
  double number = JSValueToNumber(js_ctx_, val, &exception);
  if (exception) return;
  uint64_t u64 = 0;
  std::memcpy(&u64, &number, sizeof(u64));
  const int e = static_cast<int>((u64 >> 52) & 0x7ff);
  if (wasm_likely(e <= (1023 + 30))) {
    i32 = static_cast<int32_t>(number);
  } else if (e <= (1023 + 30 + 53)) {
    uint64_t v = (u64 & ((1ULL << 52) - 1)) | (1ULL << 52);
    v = v << ((e - 1023) - 52 + 32);
    uint32_t tmp = static_cast<uint32_t>(v >> 32);
    if (u64 >> 63) {
      tmp = ~tmp + 1;
    }
    i32 = static_cast<int32_t>(tmp);
  } else {
    i32 = 0;
  }
}

bool JSCEnv::ToWasmValue(JSValueRef value, wasm_valkind_t kind, wasm_val_t* out,
                         JSValueRef* exception) {
  JSValueRef local_exc = nullptr;
  out->kind = kind;
  switch (kind) {
    case WASM_I32:
      ValueToInt32(out->of.i32, value, local_exc);
      if (local_exc) {
        if (exception) *exception = local_exc;
        return false;
      }
      return true;
    case WASM_F32: {
      double d = JSValueToNumber(js_ctx_, value, &local_exc);
      if (local_exc) {
        if (exception) *exception = local_exc;
        return false;
      }
      out->of.f32 = static_cast<float>(d);
      return true;
    }
    case WASM_F64: {
      double d = JSValueToNumber(js_ctx_, value, &local_exc);
      if (local_exc) {
        if (exception) *exception = local_exc;
        return false;
      }
      out->of.f64 = d;
      return true;
    }
    case WASM_I64:
      ValueToBigInt64(out->of.i64, value, local_exc);
      if (local_exc) {
        if (exception) *exception = local_exc;
        return false;
      }
      return true;
    default:
      ThrowIfException(js_ctx_, ErrorTypes::kTypeError, "WebAssembly value",
                       "Unsupported WebAssembly value type", exception);
      return false;
  }
}

WASM_MINSIZE JSValueRef JSCEnv::FromWasmValueSlow(const wasm_val_t& value,
                                                  JSValueRef* exception) {
  switch (value.kind) {
    case WASM_I64: {
      JSValueRef result = nullptr;
      if (!MakeBigInt64(value.of.i64, &result, exception)) {
        return undef_val_;
      }
      return result;
    }
    default:
      return ThrowJSCError(js_ctx_, ErrorTypes::kTypeError, "WebAssembly value",
                           "Unable to convert wasm result", exception);
  }
}

WASM_MINSIZE JSValueRef JSCEnv::ThrowTrap(wasm_trap_t* trap, const char* code,
                                          JSValueRef* exception) {
  JSValueRef pending = TakeWasmException();
  if (pending) {
    wasm_trap_delete(trap);
    if (exception) *exception = pending;
    JSValueUnprotect(js_ctx_, pending);
    return undef_val_;
  }
  wasm_message_t message = {0, nullptr};
  wasm_trap_message(trap, &message);
  constexpr char kPrefix[] = "WebAssembly Trap: ";
  char text[256];
  std::memcpy(text, kPrefix, sizeof(kPrefix) - 1);
  size_t n = 0;
  if (message.data && message.size) {
    n = strnlen(message.data, message.size);
    const size_t cap = sizeof(text) - sizeof(kPrefix);
    if (n > cap) n = cap;
    std::memcpy(text + sizeof(kPrefix) - 1, message.data, n);
  }
  text[sizeof(kPrefix) - 1 + n] = '\0';
  wasm_byte_vec_delete(&message);
  wasm_trap_delete(trap);
  return ThrowJSCError(js_ctx_, ErrorTypes::kError, code, text, exception);
}

WASM_MINSIZE void JSCEnv::StashWasmException(JSValueRef ex) {
  if (pending_wasm_exception_) {
    JSValueUnprotect(js_ctx_, pending_wasm_exception_);
    pending_wasm_exception_ = nullptr;
  }
  if (ex) {
    JSValueProtect(js_ctx_, ex);
    pending_wasm_exception_ = ex;
  }
}

JSValueRef JSCEnv::TakeWasmException() {
  JSValueRef ex = pending_wasm_exception_;
  pending_wasm_exception_ = nullptr;
  return ex;
}

}  // namespace primjs::jsc
