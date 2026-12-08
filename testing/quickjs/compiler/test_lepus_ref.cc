// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <cstring>
#include <map>
#include <string>

#include "gtest/gtest.h"
extern "C" {
#include "quickjs/include/quickjs.h"
}

#ifdef ENABLE_LEPUSNG
namespace lepus_ref_test {

constexpr int kArrayTag = 1;
constexpr int kTableTag = 2;

// Keys of an array host are its indices. The fixture owns the host objects,
// so wrappers need no free_value callback.
using HostObject = std::map<std::string, double>;

HostObject& HostOf(LEPUSValue v) {
  return *static_cast<HostObject*>(LEPUS_GetLepusRefPoint(v));
}

std::string AtomName(LEPUSContext* ctx, JSAtom atom) {
  const char* str = LEPUS_AtomToCString(ctx, atom);
  std::string name(str);
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeCString(ctx, str);
  return name;
}

LEPUSValue GetProperty(LEPUSContext* ctx, LEPUSValue obj, JSAtom prop, int) {
  auto it = HostOf(obj).find(AtomName(ctx, prop));
  if (it == HostOf(obj).end()) return LEPUS_UNINITIALIZED;
  return LEPUS_NewFloat64(ctx, it->second);
}

int32_t HasProperty(LEPUSContext* ctx, LEPUSValue obj, JSAtom prop, int32_t) {
  std::string name = AtomName(ctx, prop);
  if (name != "boom") return static_cast<int32_t>(HostOf(obj).count(name));
  LEPUS_ThrowTypeError(ctx, "boom");
  return -1;
}

int32_t DeleteProperty(LEPUSContext* ctx, LEPUSValue obj, JSAtom prop,
                       int32_t) {
  HostOf(obj).erase(AtomName(ctx, prop));
  return 1;
}

class LepusRefTest : public ::testing::Test {
 protected:
  void SetUp() override {
    rt_ = LEPUS_NewRuntime();
    void* primjs_callbacks[] = {nullptr, reinterpret_cast<void*>(HasProperty),
                                reinterpret_cast<void*>(DeleteProperty)};
    RegisterPrimJSCallbacks(rt_, primjs_callbacks, 3);
    ctx_ = LEPUS_NewContext(rt_);
    LEPUSLepusRefCallbacks callbacks = {};
    callbacks.get_property = GetProperty;
    callbacks.get_length = [](LEPUSContext*, LEPUSValue obj) {
      return HostOf(obj).size();
    };
    // An empty copy makes any operation that converts fail the test.
    callbacks.convert_to_object = [](LEPUSContext* ctx, LEPUSValue) {
      return LEPUS_NewObject(ctx);
    };
    callbacks.lepus_ref_tostring = [](LEPUSContext* ctx, LEPUSValue) {
      return LEPUS_NewString(ctx, "host");
    };
    RegisterLepusRefCallbacks(rt_, &callbacks);
    RegisterLepusType(rt_, kArrayTag, kTableTag);

    LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
    LEPUS_SetPropertyStr(ctx_, global, "a",
                         LEPUS_NewLepusWrap(ctx_, &array_, kArrayTag));
    LEPUS_SetPropertyStr(ctx_, global, "t",
                         LEPUS_NewLepusWrap(ctx_, &table_, kTableTag));
    if (!LEPUS_IsGCMode(ctx_)) LEPUS_FreeValue(ctx_, global);
  }

  void TearDown() override {
    LEPUS_FreeContext(ctx_);
    LEPUS_FreeRuntime(rt_);
  }

  bool EvalTrue(const char* script) {
    LEPUSValue ret = LEPUS_Eval(ctx_, script, strlen(script), "lepus_ref.js",
                                LEPUS_EVAL_TYPE_GLOBAL);
    bool passed = LEPUS_IsBool(ret) && LEPUS_VALUE_GET_BOOL(ret);
    if (!LEPUS_IsGCMode(ctx_)) LEPUS_FreeValue(ctx_, ret);
    return passed;
  }

  LEPUSRuntime* rt_;
  LEPUSContext* ctx_;
  HostObject array_;  // global `a`
  HostObject table_;  // global `t`
};

TEST_F(LepusRefTest, OperationsReachHost) {
  array_ = {{"0", 3}, {"1", 1}, {"2", 2}};
  table_ = {{"x", 1}};
  EXPECT_TRUE(EvalTrue("[...a].join() === '3,1,2'"));
  EXPECT_TRUE(EvalTrue("String(a) === 'host' && `${t}` === 'host'"));
  EXPECT_TRUE(EvalTrue("delete t.x && t.x === undefined"));
  EXPECT_TRUE(table_.empty());
}

TEST_F(LepusRefTest, InThrowsHostException) {
  EXPECT_TRUE(EvalTrue(
      "try { 'boom' in t; false } catch (e) { e.message === 'boom' }"));
}

}  // namespace lepus_ref_test
#endif  // ENABLE_LEPUSNG
