// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License, Version 2.0, in the LICENSE file.

#include <cstring>
#include <string>
#include <vector>

#include "gtest/gtest.h"
extern "C" {
#include "quickjs/include/quickjs.h"
}
#include "gc/trace-gc.h"
#include "inspector/interface.h"
#include "quickjs/include/quickjs-inner.h"

namespace {

class BacktraceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    runtime_ = LEPUS_NewRuntime();
    ASSERT_NE(runtime_, nullptr);
    context_ = LEPUS_NewContext(runtime_);
    ASSERT_NE(context_, nullptr);
  }
  void TearDown() override {
    LEPUS_FreeContext(context_);
    LEPUS_FreeRuntime(runtime_);
  }
  void Release(LEPUSValue value) {
    if (!context_->gc_enable) LEPUS_FreeValue(context_, value);
  }
  // Runs a script and returns its completion value as a string.
  std::string Eval(const std::string& source) {
    LEPUSValue value = LEPUS_Eval(context_, source.c_str(), source.size(),
                                  "test.js", LEPUS_EVAL_TYPE_GLOBAL);
    if (LEPUS_IsException(value)) {
      ADD_FAILURE() << "unexpected exception";
      value = LEPUS_GetException(context_);
    }
    HandleScope scope(context_, &value, HANDLE_TYPE_LEPUS_VALUE);
    const char* chars = LEPUS_ToCString(context_, value);
    std::string result = chars ? chars : "";
    if (!context_->gc_enable) LEPUS_FreeCString(context_, chars);
    Release(value);
    return result;
  }

  LEPUSRuntime* runtime_ = nullptr;
  LEPUSContext* context_ = nullptr;
};

TEST_F(BacktraceTest, FormatsEveryKindOfFrame) {
  EXPECT_EQ(Eval("function thrower() {\n"
                 "  return null.missing;\n"
                 "}\n"
                 "var result;\n"
                 "try {\n"
                 "  [1].map(function() {\n"
                 "    thrower();\n"
                 "  });\n"
                 "} catch (e) {\n"
                 "  result = e.stack;\n"
                 "}\n"
                 "result;\n"),
            "    at thrower (test.js:2:15)\n"
            "    at <anonymous> (test.js:7:14)\n"
            "    at map (native)\n"
            "    at <eval> (test.js:8:5)\n");
}

TEST_F(BacktraceTest, RepeatedThrowsKeepTheSameStack) {
  EXPECT_EQ(Eval("function at(depth) {\n"
                 "  if (depth === 0) return null.missing;\n"
                 "  return at(depth - 1);\n"
                 "}\n"
                 "function stack(depth) {\n"
                 "  try { at(depth); } catch (e) { return e.stack; }\n"
                 "}\n"
                 "var first, changed = 0;\n"
                 "for (var i = 0; i < 50; i++) {\n"
                 "  var current = stack(40);\n"
                 "  if (i === 0) first = current;\n"
                 "  if (current !== first) changed++;\n"
                 "}\n"
                 "first.split('\\n').length + ',' + changed;\n"),
            "44,0");
}

// More call sites than the line cache has entries, so they evict each other.
TEST_F(BacktraceTest, ManyCallSitesReportTheirOwnLines) {
  std::string source = "var sites = [];\n";
  const int kSites = 3000;
  for (int i = 0; i < kSites; ++i) {
    source += "sites.push(function() { null.missing; });\n";
  }
  source +=
      "var wrong = 0;\n"
      "for (var round = 0; round < 2; round++) {\n"
      "  for (var i = 0; i < sites.length; i++) {\n"
      "    try { sites[i](); } catch (e) {\n"
      "      if (e.stack.split(':')[1] !== String(i + 2)) wrong++;\n"
      "    }\n"
      "  }\n"
      "}\n"
      "sites.length + ',' + wrong;\n";
  EXPECT_EQ(Eval(source), "3000,0");
}

// Each function dies before the next is compiled, which then tends to get the
// same address. A remembered line of the dead one must not be reported.
TEST_F(BacktraceTest, ReusedBytecodeAddressReportsItsOwnLine) {
  for (int i = 0; i < 200; ++i) {
    std::string source = std::string(i, '\n') +
                         "(function() {\n"
                         "  try { null.missing; } catch (e) {\n"
                         "    return e.stack.split(':')[1];\n"
                         "  }\n"
                         "})();\n";
    ASSERT_EQ(Eval(source), std::to_string(i + 2));
    if (context_->gc_enable) LEPUS_RunGC(runtime_);
  }
}

TEST_F(BacktraceTest, FunctionIdFramesPrintIdAndPc) {
  SetDebugInfoOutside(context_, true);
  std::string stack = Eval(
      "function thrower() { return null.missing; }\n"
      "var result;\n"
      "try { thrower(); } catch (e) { result = e.stack; }\n"
      "/^    at thrower \\(test\\.js:\\d+:\\d+\\)\\n"
      "    at <eval> \\(test\\.js:\\d+:\\d+\\)\\n$/.test(result) &&\n"
      "    !/:1:/.test(result.split('\\n')[0]) ? 'ok' : result;\n");
  EXPECT_EQ(stack, "ok");
}

TEST_F(BacktraceTest, StrippedFramesHaveNoLocation) {
  const char source[] =
      "function thrower() { return null.missing; }\n"
      "var result;\n"
      "try { thrower(); } catch (e) { result = e.stack; }\n"
      "result;\n";
  LEPUSValue value =
      LEPUS_Eval(context_, source, std::strlen(source), "test.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_STRIP);
  HandleScope scope(context_, &value, HANDLE_TYPE_LEPUS_VALUE);
  ASSERT_TRUE(LEPUS_IsString(value));
  const char* chars = LEPUS_ToCString(context_, value);
  EXPECT_STREQ(chars, "    at thrower\n    at <eval>\n");
  if (!context_->gc_enable) LEPUS_FreeCString(context_, chars);
  Release(value);
}

#ifdef ENABLE_QUICKJS_DEBUGGER
TEST_F(BacktraceTest, ReplacedLineTableIsUsed) {
  const std::string throw_line =
      "try { thrower(); } catch (e) { e.stack.split(':')[1]; }\n";
  EXPECT_EQ(
      Eval("function thrower() {\n  return null.missing;\n}\n" + throw_line),
      "2");
  LEPUSValue global = LEPUS_GetGlobalObject(context_);
  LEPUSValue thrower = LEPUS_GetPropertyStr(context_, global, "thrower");
  ASSERT_TRUE(LEPUS_IsFunction(context_, thrower));
  LEPUSFunctionBytecode* b =
      LEPUS_VALUE_GET_OBJ(thrower)->u.func.function_bytecode;
  // An empty table leaves only the line of the function itself.
  std::vector<uint8_t> table(b->debug.pc2line_buf,
                             b->debug.pc2line_buf + b->debug.pc2line_len);
  uint8_t* old_table = b->debug.pc2line_buf;
  SetFunctionDebugLineNum(b, 100 + b->debug.line_num);
  SetFunctionDebugPC2LineBufLen(context_, b, table.data(),
                                static_cast<int>(table.size()));
  if (!context_->gc_enable) lepus_free(context_, old_table);
  EXPECT_EQ(Eval(throw_line), "102");
  Release(thrower);
  Release(global);
}
#endif

}  // namespace
