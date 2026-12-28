// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <gtest/gtest.h>

#include "napi/adapter/js_native_api_adapter.h"
#include "testlib.h"

#ifdef JS_ENGINE_V8

namespace {

class V8RuntimeWithoutOuterHandleScope : public test::NAPIRuntime {
 public:
  V8RuntimeWithoutOuterHandleScope() {
    // Reuse the harness's one-time platform initialization, then discard its
    // long-lived handle scope before constructing the production-like runtime.
    { test::NAPIRuntimeV8SingleMode initialize_platform; }
    allocator_.reset(v8::ArrayBuffer::Allocator::NewDefaultAllocator());
    v8::Isolate::CreateParams params;
    params.array_buffer_allocator = allocator_.get();
    isolate_ = v8::Isolate::New(params);
    isolate_scope_ = std::make_unique<test::IsolateScopeWrapper>(isolate_);
    v8::HandleScope scope(isolate_);
    auto context = v8::Context::New(isolate_);
    context->Enter();
    context_.Reset(isolate_, context);
    napi_attach_v8(_env, context);
  }

  ~V8RuntimeWithoutOuterHandleScope() override {
    Detach();
    {
      v8::Isolate::Scope isolate_scope(isolate_);
      v8::HandleScope scope(isolate_);
      context_.Get(isolate_)->Exit();
      context_.Reset();
    }
    isolate_->Dispose();
  }

  void Detach() {
    napi_detach_runtime(_env);
    // The embedder can exit the last isolate scope before detaching N-API.
    isolate_scope_.reset();
    napi_detach_v8(_env);
  }

  v8::Isolate* isolate() { return isolate_; }

 private:
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator_;
  v8::Isolate* isolate_ = nullptr;
  std::unique_ptr<test::IsolateScopeWrapper> isolate_scope_;
  v8::Global<v8::Context> context_;
};

TEST(NAPIV8LifecycleTest, AdapterCleanupCreatesHandlesWithoutOuterScope) {
  struct State {
    napi_env env = nullptr;
    v8::Isolate* isolate = nullptr;
    napi_ref reference = nullptr;
    int cleanup_calls = 0;
    int finalizers = 0;
    int legacy_calls = 0;
  } state;
  // Keep callback state alive if an assertion triggers early teardown.
  auto runtime = std::make_unique<V8RuntimeWithoutOuterHandleScope>();
  state.env = runtime->Env();
  state.isolate = runtime->isolate();
  {
    v8::HandleScope scope(runtime->isolate());
    napi_value object, number;
    ASSERT_EQ(napi_create_object_primjs(state.env, &object), napi_ok);
    ASSERT_EQ(napi_create_int32_primjs(state.env, 42, &number), napi_ok);
    ASSERT_EQ(
        napi_set_named_property_primjs(state.env, object, "answer", number),
        napi_ok);
    ASSERT_EQ(
        napi_create_reference_primjs(state.env, object, 1, &state.reference),
        napi_ok);
    ASSERT_EQ(napi_set_instance_data_primjs(
                  state.env, &state,
                  [](napi_env, void* data, void*) {
                    auto* state = static_cast<State*>(data);
                    EXPECT_EQ(v8::Isolate::TryGetCurrent(), state->isolate);
                    EXPECT_EQ(state->cleanup_calls, 1);
                    ++state->finalizers;
                  },
                  nullptr),
              napi_ok);
    ASSERT_EQ(
        napi_add_env_cleanup_hook_primjs(
            state.env,
            [](void* data) {
              auto* state = static_cast<State*>(data);
              EXPECT_EQ(v8::Isolate::TryGetCurrent(), state->isolate);
              ++state->cleanup_calls;
              ASSERT_EQ(state->finalizers, 0);
              napi_value object, value, created;
              ASSERT_EQ(napi_get_reference_value_primjs(
                            state->env, state->reference, &object),
                        napi_ok);
              ASSERT_EQ(napi_create_object_primjs(state->env, &created),
                        napi_ok);
              ASSERT_EQ(napi_get_named_property_primjs(state->env, object,
                                                       "answer", &value),
                        napi_ok);
              int32_t answer = 0;
              ASSERT_EQ(napi_get_value_int32_primjs(state->env, value, &answer),
                        napi_ok);
              EXPECT_EQ(answer, 42);
              ASSERT_EQ(
                  napi_delete_reference_primjs(state->env, state->reference),
                  napi_ok);
              state->reference = nullptr;
            },
            &state),
        napi_ok);
    Napi::Env(state.env).AddCleanupHook(
        [](void* data) {
          auto* state = static_cast<State*>(data);
          EXPECT_EQ(state->env->ctx, nullptr);
          EXPECT_EQ(state->finalizers, 1);
          ++state->legacy_calls;
        },
        &state);
  }
  ASSERT_EQ(v8::HandleScope::NumberOfHandles(runtime->isolate()), 0);
  runtime->Detach();
  EXPECT_EQ(v8::Isolate::TryGetCurrent(), nullptr);
  EXPECT_EQ(state.cleanup_calls, 1);
  EXPECT_EQ(state.finalizers, 1);
  EXPECT_EQ(state.reference, nullptr);
  EXPECT_EQ(state.legacy_calls, 0);
  EXPECT_EQ(v8::HandleScope::NumberOfHandles(runtime->isolate()), 0);
  runtime.reset();
  EXPECT_EQ(state.cleanup_calls, 1);
  EXPECT_EQ(state.legacy_calls, 1);
}

struct WeakFinalizerState {
  int calls = 0;
  napi_status reentry_status = napi_generic_failure;
  napi_ref reference = nullptr;
  bool delete_reference = false;
};

void FinalizeWeakReference(napi_env env, void* data, void* hint) {
  auto* state = static_cast<WeakFinalizerState*>(data);
  EXPECT_EQ(hint, state);
  ++state->calls;

  // Allocating is permitted in the second pass, after V8 has reset the weak
  // handle. This also checks that the callback retains its original state.
  napi_value value;
  state->reentry_status = env->napi_create_object(env, &value);
  if (state->delete_reference) {
    EXPECT_EQ(env->napi_delete_reference(env, state->reference), napi_ok);
    state->reference = nullptr;
  }
}

TEST(NAPIV8LifecycleTest, WeakFinalizerReentersAndDeletesItsReferenceOnce) {
  WeakFinalizerState state;
  test::NAPIRuntimeV8SingleMode runtime;
  napi_env env = runtime.Env();
  state.delete_reference = true;
  {
    Napi::HandleScope scope(runtime.Env());
    napi_value object;
    ASSERT_EQ(env->napi_create_object(env, &object), napi_ok);
    ASSERT_EQ(
        env->napi_add_finalizer(env, object, &state, FinalizeWeakReference,
                                &state, &state.reference),
        napi_ok);
  }

  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  isolate->LowMemoryNotification();
  EXPECT_EQ(state.calls, 1);
  EXPECT_EQ(state.reentry_status, napi_ok);
  EXPECT_EQ(state.reference, nullptr);

  isolate->LowMemoryNotification();
  EXPECT_EQ(state.calls, 1);
}

TEST(NAPIV8LifecycleTest, StrongReferenceBecomesWeakAndReleasesItsValue) {
  WeakFinalizerState state;
  test::NAPIRuntimeV8SingleMode runtime;
  napi_env env = runtime.Env();
  {
    Napi::HandleScope scope(runtime.Env());
    napi_value object;
    ASSERT_EQ(env->napi_create_object(env, &object), napi_ok);
    ASSERT_EQ(
        env->napi_add_finalizer(env, object, &state, FinalizeWeakReference,
                                &state, &state.reference),
        napi_ok);
    uint32_t count = 0;
    ASSERT_EQ(env->napi_reference_ref(env, state.reference, &count), napi_ok);
    ASSERT_EQ(count, 1u);
  }

  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  isolate->LowMemoryNotification();
  EXPECT_EQ(state.calls, 0);

  uint32_t count = 1;
  ASSERT_EQ(env->napi_reference_unref(env, state.reference, &count), napi_ok);
  ASSERT_EQ(count, 0u);
  isolate->LowMemoryNotification();
  EXPECT_EQ(state.calls, 1);
  EXPECT_EQ(state.reentry_status, napi_ok);
  napi_value value = nullptr;
  EXPECT_EQ(env->napi_get_reference_value(env, state.reference, &value),
            napi_ok);
  EXPECT_EQ(value, nullptr);
  EXPECT_EQ(env->napi_delete_reference(env, state.reference), napi_ok);
  state.reference = nullptr;

  isolate->LowMemoryNotification();
  EXPECT_EQ(state.calls, 1);
}

TEST(NAPIV8LifecycleTest, DeletingWeakReferenceDefersUntilFinalization) {
  WeakFinalizerState state;
  {
    test::NAPIRuntimeV8SingleMode runtime;
    napi_env env = runtime.Env();
    {
      Napi::HandleScope scope(runtime.Env());
      napi_value object;
      ASSERT_EQ(env->napi_create_object(env, &object), napi_ok);
      ASSERT_EQ(
          env->napi_add_finalizer(env, object, &state, FinalizeWeakReference,
                                  &state, &state.reference),
          napi_ok);
      ASSERT_EQ(env->napi_delete_reference(env, state.reference), napi_ok);
      state.reference = nullptr;
      EXPECT_EQ(state.calls, 0);
    }

    v8::Isolate::GetCurrent()->LowMemoryNotification();
    EXPECT_EQ(state.calls, 1);
    EXPECT_EQ(state.reentry_status, napi_ok);
  }
  EXPECT_EQ(state.calls, 1);
}

TEST(NAPIV8LifecycleTest, DeletingStrongReferenceCancelsItsCallback) {
  WeakFinalizerState state;
  {
    test::NAPIRuntimeV8SingleMode runtime;
    napi_env env = runtime.Env();
    {
      Napi::HandleScope scope(runtime.Env());
      napi_value object;
      ASSERT_EQ(env->napi_create_object(env, &object), napi_ok);
      ASSERT_EQ(
          env->napi_add_finalizer(env, object, &state, FinalizeWeakReference,
                                  &state, &state.reference),
          napi_ok);
      uint32_t count = 0;
      ASSERT_EQ(env->napi_reference_ref(env, state.reference, &count), napi_ok);
      ASSERT_EQ(count, 1u);
      ASSERT_EQ(env->napi_delete_reference(env, state.reference), napi_ok);
      state.reference = nullptr;
    }

    v8::Isolate::GetCurrent()->LowMemoryNotification();
    EXPECT_EQ(state.calls, 0);
  }
  EXPECT_EQ(state.calls, 0);
}

TEST(NAPIV8LifecycleTest, NativeCallbackIsIgnoredAfterContextDetach) {
  V8RuntimeWithoutOuterHandleScope runtime;
  Napi::Env env = runtime.Env();
  int callback_count = 0;
  auto callback = [](const Napi::CallbackInfo& info) -> Napi::Value {
    ++*static_cast<int*>(info.Data());
    return info.Env().Undefined();
  };
  v8::Isolate* isolate = runtime.isolate();
  {
    v8::HandleScope scope(isolate);
    env.Global().Set(
        "nativeCallback",
        Napi::Function::New(env, callback, "nativeCallback", &callback_count));
    // Collected before the detach, which must then skip its callback data.
    Napi::Function::New(env, callback, "collected", &callback_count);
  }
  isolate->LowMemoryNotification();
  // Request incremental marking so clearing the callback can hit the barrier.
  isolate->MemoryPressureNotification(v8::MemoryPressureLevel::kModerate);
  runtime.Detach();
  EXPECT_EQ(v8::Isolate::TryGetCurrent(), nullptr);

  // Like a shared context, the V8 context outlives the N-API context.
  v8::Isolate::Scope isolate_scope(isolate);
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> value =
      context->Global()
          ->Get(context,
                v8::String::NewFromUtf8Literal(isolate, "nativeCallback"))
          .ToLocalChecked();
  ASSERT_TRUE(value->IsFunction());
  v8::MaybeLocal<v8::Value> result =
      value.As<v8::Function>()->Call(context, context->Global(), 0, nullptr);
  ASSERT_FALSE(result.IsEmpty());
  EXPECT_TRUE(result.ToLocalChecked()->IsUndefined());
  EXPECT_EQ(callback_count, 0);
}

}  // namespace

#endif  // JS_ENGINE_V8
