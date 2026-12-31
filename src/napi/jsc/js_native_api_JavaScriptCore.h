/**
 * Copyright (c) 2017 Node.js API collaborators. All Rights Reserved.
 *
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file in the root of the source tree.
 */

// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifndef SRC_NAPI_JSC_JS_NATIVE_API_JAVASCRIPTCORE_H_
#define SRC_NAPI_JSC_JS_NATIVE_API_JAVASCRIPTCORE_H_

#include <JavaScriptCore/JavaScript.h>

#include <functional>
#include <list>
#include <unordered_map>
#include <vector>

#define NAPI_COMPILE_UNIT jsc

#include "js_native_api.h"
#include "napi_env_jsc.h"
#include "napi_state.h"

#ifdef NAPI_ENABLE_WASM
#include <atomic>
#endif  // NAPI_ENABLE_WASM

#include "quickjs/include/primjs_monitor.h"

#ifdef USE_PRIMJS_NAPI
#include "primjs_napi_defines.h"
#endif

namespace jscimpl {

class RefTracker {
 public:
  RefTracker() {}
  virtual ~RefTracker() {}
  virtual void Finalize(bool isEnvTeardown) {}

  typedef RefTracker RefList;

  inline void Link(RefList* list) {
    prev_ = list;
    next_ = list->next_;
    if (next_ != nullptr) {
      next_->prev_ = this;
    }
    list->next_ = this;
  }

  inline void Unlink() {
    if (prev_ != nullptr) {
      prev_->next_ = next_;
    }
    if (next_ != nullptr) {
      next_->prev_ = prev_;
    }
    prev_ = nullptr;
    next_ = nullptr;
  }

  static void FinalizeAll(RefList* list) {
    while (list->next_ != nullptr) {
      list->next_->Finalize(true);
    }
  }

 private:
  RefList* next_ = nullptr;
  RefList* prev_ = nullptr;
};

class Reference;
}  // end of namespace jscimpl

struct napi_context__jsc {
  napi_env env;
  JSGlobalContextRef context{};

  napi_context__jsc(napi_env env, JSGlobalContextRef context)
      : env(env), context{context} {
    JSGlobalContextRetain(context);

    static JSStringRef func = JSStringCreateWithUTF8CString("Function");
    JSValueRef exc = nullptr;
    JSObjectRef global = JSContextGetGlobalObject(context);
    JSValueRef value = JSObjectGetProperty(context, global, func, &exc);
    // If we don't have Function then something bad is going on.
    assert(exc == nullptr);
    JSObjectRef func_ctor = JSValueToObject(context, value, &exc);
    if (func_ctor) {
      func_proto = JSObjectGetPrototype(context, func_ctor);
      if (func_proto) {
        JSValueProtect(context, func_proto);
      }
    }
    InitIntrinsics();
    new_string_utf8_flag =
        GetSettingsWithKey("new_jsc_napi_create_string_utf8");
  }

  ~napi_context__jsc() {
    is_tearing_down = true;
#ifdef NAPI_ENABLE_WASM
    ctx_invalid = true;
#endif  // NAPI_ENABLE_WASM
    if (func_proto) {
      JSValueUnprotect(context, func_proto);
      func_proto = nullptr;
    }
    // Every pending entry belongs to a ref that FinalizeAll() below will
    // finalize anyway; drop the queue first so ~RefBase does not need to
    // cancel anything.
    pending_finalizers.clear();
    pending_finalizer_index.clear();
    jscimpl::RefTracker::FinalizeAll(&finalizing_reflist);
    jscimpl::RefTracker::FinalizeAll(&reflist);
    for (JSObjectRef fn : {define_property, weak_ref_ctor, weak_ref_deref}) {
      if (fn) JSValueUnprotect(context, fn);
    }
    JSGlobalContextRelease(context);
  }

  inline void Ref() { refs++; }
  inline void Unref() {
    if (--refs == 0) delete this;
  }

  struct PendingFinalizer {
    std::function<void(void*)> cb;
    void* cb_arg = nullptr;
  };

  void QueueFinalizer(std::function<void(void*)> cb, void* cb_arg) {
    if (is_tearing_down) return;
    // A cb_arg is queued at most once: NativeInfo resets the Persistent before
    // queueing, so the same Reference can never become weak again.
    pending_finalizer_index[cb_arg] = pending_finalizers.size();
    pending_finalizers.push_back(PendingFinalizer{std::move(cb), cb_arg});
  }

  // O(1). Called from every ~RefBase, including the ones triggered by the
  // finalizers being drained, so it must not scan the queue.
  void CancelPendingFinalizer(void* cb_arg) {
    if (pending_finalizer_index.empty()) return;
    auto it = pending_finalizer_index.find(cb_arg);
    if (it == pending_finalizer_index.end()) return;
    PendingFinalizer& item = pending_finalizers[it->second];
    item.cb = nullptr;
    item.cb_arg = nullptr;
    pending_finalizer_index.erase(it);
  }

  bool CanDrainFinalizers() const {
    return !is_tearing_down && !draining_finalizers && engine_call_depth == 0 &&
           context_scope_depth == 0 && module_call_depth == 0 &&
           !pending_finalizers.empty();
  }

  void DrainFinalizers() {
    if (is_tearing_down || draining_finalizers || pending_finalizers.empty()) {
      return;
    }
    draining_finalizers = true;
    napi_extended_error_info saved_error = env->state->last_error;
    JSValueRef saved_exception = last_exception;
    if (saved_exception) {
      JSValueProtect(context, saved_exception);
      last_exception = nullptr;
    }
    size_t idx = 0;
    while (idx < pending_finalizers.size()) {
      PendingFinalizer item = std::move(pending_finalizers[idx++]);
      if (item.cb_arg) {
        pending_finalizer_index.erase(item.cb_arg);
      }
      if (item.cb) {
        item.cb(item.cb_arg);
      }
      if (is_tearing_down) break;
    }
    pending_finalizers.clear();
    pending_finalizer_index.clear();
    if (saved_exception) {
      last_exception = saved_exception;
      JSValueUnprotect(context, saved_exception);
      env->state->last_error = saved_error;
    } else if (!last_exception) {
      env->state->last_error = saved_error;
    }
    draining_finalizers = false;
  }

  template <typename T, typename U = std::function<void(napi_env, JSValueRef)>>
  inline void CallIntoModule(T&& call, U&& handle_exception) {
    ++module_call_depth;
    napi_clear_last_error(this->env);
    call(this->env);
    if (last_exception) {
      handle_exception(this->env, last_exception);
      last_exception = nullptr;
    }
    --module_call_depth;
  }

  void CallFinalizer(napi_finalize cb, void* data, void* hint) {
    cb(this->env, data, hint);
  }

  jscimpl::RefTracker::RefList reflist;
  jscimpl::RefTracker::RefList finalizing_reflist;
  std::vector<PendingFinalizer> pending_finalizers;
  // cb_arg -> slot in pending_finalizers, only for entries not yet run.
  std::unordered_map<void*, size_t> pending_finalizer_index;
  int engine_call_depth = 0;
  int context_scope_depth = 0;
  int module_call_depth = 0;
  bool draining_finalizers = false;
  bool is_tearing_down = false;

  JSValueRef last_exception{};

  JSValueRef func_proto{};

  // Built-ins captured before user code can replace them. The WeakRef ones are
  // null on systems without WeakRef (before iOS 14.5 and macOS 11.3).
  // define_property is Reflect.defineProperty, which reports failure without
  // creating a costly exception.
  JSObjectRef define_property{};
  JSObjectRef weak_ref_ctor{};
  JSObjectRef weak_ref_deref{};

  std::unordered_map<uint64_t, void*> instance_data_registry;

 private:
  void InitIntrinsics();

  int refs = 1;
#ifdef NAPI_ENABLE_WASM
  std::atomic<bool> ctx_invalid;
#endif  // NAPI_ENABLE_WASM

 public:
  bool new_string_utf8_flag;
};

struct napi_class__jsc {
  explicit napi_class__jsc(JSContextRef context, JSObjectRef proto,
                           JSObjectRef ctor)
      : _ctx(context), _proto(proto), _ctor(ctor) {
    JSValueProtect(context, _ctor);
    JSValueProtect(context, _proto);
  }

  ~napi_class__jsc() {
    JSValueUnprotect(_ctx, _proto);
    JSValueUnprotect(_ctx, _ctor);
  }

  JSContextRef _ctx;
  JSObjectRef _proto;
  JSObjectRef _ctor;
};

#define RETURN_STATUS_IF_FALSE(env, condition, status) \
  do {                                                 \
    if (!(condition)) {                                \
      return napi_set_last_error((env), (status));     \
    }                                                  \
  } while (0)

#define CHECK_ARG(env, arg) \
  RETURN_STATUS_IF_FALSE((env), ((arg) != nullptr), napi_invalid_arg)

#define CHECK_JSC(env, exception)                \
  do {                                           \
    if ((exception) != nullptr) {                \
      return napi_set_exception(env, exception); \
    }                                            \
  } while (0)

// This does not call napi_set_last_error because the expression
// is assumed to be a NAPI function call that already did.
#define CHECK_NAPI(expr)                  \
  do {                                    \
    napi_status status = (expr);          \
    if (status != napi_ok) return status; \
  } while (0)

namespace jscimpl {
// Adapter for napi_finalize callbacks.
class Finalizer {
 public:
  // Some Finalizers are run during shutdown when the napi_env is destroyed,
  // and some need to keep an explicit reference to the napi_env because they
  // are run independently.
  enum EnvReferenceMode { kNoEnvReference, kKeepEnvReference };

 protected:
  Finalizer(napi_env env, napi_finalize finalize_callback, void* finalize_data,
            void* finalize_hint, EnvReferenceMode refmode = kNoEnvReference)
      : _env(env),
        _finalize_callback(finalize_callback),
        _finalize_data(finalize_data),
        _finalize_hint(finalize_hint),
        _has_env_reference(refmode == kKeepEnvReference) {
    if (_has_env_reference) _env->ctx->Ref();
  }

  ~Finalizer() {
    if (_has_env_reference) _env->ctx->Unref();
  }

 public:
  static Finalizer* New(napi_env env, napi_finalize finalize_callback = nullptr,
                        void* finalize_data = nullptr,
                        void* finalize_hint = nullptr,
                        EnvReferenceMode refmode = kNoEnvReference) {
    return new Finalizer(env, finalize_callback, finalize_data, finalize_hint,
                         refmode);
  }

  static void Delete(Finalizer* finalizer) { delete finalizer; }

 protected:
  napi_env _env;
  napi_finalize _finalize_callback;
  void* _finalize_data;
  void* _finalize_hint;
  bool _finalize_ran = false;
  bool _has_env_reference = false;
};
}  // namespace jscimpl

#ifdef USE_PRIMJS_NAPI
#include "primjs_napi_undefs.h"
#endif

#endif  // SRC_NAPI_JSC_JS_NATIVE_API_JAVASCRIPTCORE_H_
