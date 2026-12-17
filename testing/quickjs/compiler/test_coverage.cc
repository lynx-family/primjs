// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <cstring>
#include <string>

#include "gtest/gtest.h"

extern "C" {
#include "quickjs/include/quickjs.h"
}

#include "gc/trace-gc.h"
#if defined(ENABLE_QUICKJS_DEBUGGER) && !defined(NO_QUICKJS_COMPILER)
#include "quickjs/include/quickjs-inner.h"
#endif

namespace {

std::string CoverageFunctionRecord(const std::string& dump,
                                   const char* function_name) {
  std::string prefix = "\"functionName\":\"";
  prefix += function_name;
  prefix += "\"";
  size_t start = dump.find(prefix);
  if (start == std::string::npos) return "";
  size_t end = dump.find("],\"isBlockCoverage\":true}", start);
  if (end == std::string::npos) return "";
  return dump.substr(start, end - start);
}

std::string CoverageDump(LEPUSContext* ctx, int32_t runtime_id = -1) {
  size_t dump_length = 0;
  const char* dump_string =
      JS_GetCoverageDumpString(ctx, runtime_id, &dump_length);
  EXPECT_NE(dump_string, nullptr);
  if (!dump_string) return "";

  std::string dump(dump_string, dump_length);
  JS_FreeCoverageDumpString(dump_string);
  return dump;
}

size_t CoverageRangeCountStartingAt(const std::string& function_record,
                                    size_t start_offset) {
  const std::string prefix = "[" + std::to_string(start_offset) + ",";
  size_t count = 0;
  size_t position = 0;
  while ((position = function_record.find(prefix, position)) !=
         std::string::npos) {
    ++count;
    position += prefix.size();
  }
  return count;
}

int CoverageCountStartingAt(const std::string& function_record,
                            size_t start_offset) {
  const std::string prefix = "[" + std::to_string(start_offset) + ",";
  size_t position = function_record.find(prefix);
  if (position == std::string::npos) return -1;

  const size_t end_offset_end =
      function_record.find(',', position + prefix.size());
  if (end_offset_end == std::string::npos) return -1;
  const size_t count_end = function_record.find(']', end_offset_end + 1);
  if (count_end == std::string::npos) return -1;
  return std::stoi(function_record.substr(end_offset_end + 1,
                                          count_end - end_offset_end - 1));
}

bool CoverageRecordHasCount(const std::string& function_record, int count) {
  return function_record.find("," + std::to_string(count) + "]") !=
         std::string::npos;
}

#if defined(ENABLE_QUICKJS_DEBUGGER) && !defined(NO_QUICKJS_COMPILER)
// The fixture contains straight-line code and "if (x) return A; return B;".
// Read instruction boundaries from separately compiled bytecode without
// running a callback. The arguments determine the counts. The instruction
// after the first return is the false target, independent of the jump decoder.
void ExpectInstructions(const std::string& dump, const std::string& path,
                        LEPUSValue compiled, int calls, int false_calls = -1) {
  SCOPED_TRACE(path);
  ASSERT_EQ(LEPUS_TAG_FUNCTION_BYTECODE, LEPUS_VALUE_GET_TAG(compiled));
  const auto* code =
      static_cast<LEPUSFunctionBytecode*>(LEPUS_VALUE_GET_PTR(compiled));
  auto pair = [](int pc, int count) {
    return "[" + std::to_string(pc) + "," + std::to_string(count) + "]";
  };
  std::string blocks = pair(0, calls);
  std::string branches;
  std::string hits;
  int count = calls;
  int jump = -1;
  for (int pc = 0; pc < code->byte_code_len;) {
    const auto op = code->byte_code_buf[pc];
    const int next = pc + short_opcode_info(op).size;
    ASSERT_GT(next, pc);
    ASSERT_LE(next, code->byte_code_len);
    if (count > 0) {
      if (!hits.empty()) hits += ",";
      hits += pair(pc, count);
    }
    if (op == OP_if_false
#if SHORT_OPCODES
        || op == OP_if_false8
#endif
    ) {
      ASSERT_GE(false_calls, 0);
      ASSERT_EQ(-1, jump);
      jump = pc;
      count = calls - false_calls;
      blocks += "," + pair(next, count);
    } else if (op == OP_return && next < code->byte_code_len) {
      ASSERT_NE(-1, jump);
      branches = "[" + std::to_string(jump) + "," + std::to_string(next) + "," +
                 std::to_string(false_calls) + "," + std::to_string(count) +
                 "]";
      count = false_calls;
      blocks += "," + pair(next, count);
    }
    pc = next;
  }
  EXPECT_EQ(false_calls >= 0, !branches.empty());

  const auto start = dump.find("\"path\":\"" + path + "\"");
  ASSERT_NE(std::string::npos, start);
  const auto end = dump.find('}', start);
  ASSERT_NE(std::string::npos, end);
  EXPECT_EQ("\"path\":\"" + path + "\",\"blocks\":[" + blocks +
                "],\"branches\":[" + branches + "],\"hits\":[" + hits + "]",
            dump.substr(start, end - start));
}

TEST(QjsCoverage, LoadedBytecodeCountsEveryDynamicInstruction) {
  constexpr char kSource[] =
      "var f = new Function('x', 'if (x) return 5; return 1;');"
      "var g = eval('(function(x) { if (x) return 7; return 3; })');"
      "var h = (0, eval)('(function() { return 8; })');"
      "f(true) + f(false) + f(true) + g(false) + g(false);";
  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);
  auto compiled = LEPUS_Eval(ctx, kSource, strlen(kSource), "precompiled.js",
                             LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(compiled));
  size_t length = 0;
  auto* bytes =
      LEPUS_WriteObject(ctx, &length, compiled, LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(bytes, nullptr);
  auto root = LEPUS_EvalBinary(ctx, bytes, length, LEPUS_EVAL_BINARY_LOAD_ONLY);
  ASSERT_EQ(LEPUS_TAG_FUNCTION_BYTECODE, LEPUS_VALUE_GET_TAG(root));
  const auto runtime_id =
      static_cast<LEPUSFunctionBytecode*>(LEPUS_VALUE_GET_PTR(root))
          ->runtime_id;
  ASSERT_EQ(1, LEPUS_TrackBytecodeCoverage(ctx, root, 100));
  auto value = LEPUS_EvalFunction(ctx, root, LEPUS_UNDEFINED);
  ASSERT_FALSE(LEPUS_IsException(value));
  EXPECT_EQ(17, LEPUS_VALUE_GET_INT(value));

  // An unrelated script must not inherit the last tracked caller.
  constexpr char kOther[] = "new Function('return 42;')();";
  auto other = LEPUS_Eval(ctx, kOther, strlen(kOther), "other.js", 0);
  ASSERT_FALSE(LEPUS_IsException(other));
  EXPECT_EQ(42, LEPUS_VALUE_GET_INT(other));
  if (!LEPUS_IsGCMode(ctx)) {
    LEPUS_FreeValue(ctx, other);
    LEPUS_FreeValue(ctx, value);
    LEPUS_FreeValue(ctx, compiled);
    lepus_free(ctx, bytes);
  }
  LEPUS_RunGC(rt);
  const char* json = LEPUS_TakeBytecodeCoverage(ctx, 100, &length);
  ASSERT_NE(nullptr, json);
  std::string dump(json, length);
  JS_FreeCoverageDumpString(json);
  EXPECT_EQ(std::string::npos, dump.find("dynamicRegistrationFailures"));
  size_t functions = 0;
  for (size_t pos = 0; (pos = dump.find("\"path\":", pos)) != std::string::npos;
       ++pos) {
    ++functions;
  }
  EXPECT_EQ(7u, functions);

  // Compile references after taking the snapshot. Only direct eval inherits
  // the caller's runtime ID, which can affect the emitted instruction stream.
  auto reference = LEPUS_Eval(ctx, kSource, strlen(kSource), "precompiled.js",
                              LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ExpectInstructions(dump, "root", reference, 1);
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, reference);
  struct Reference {
    const char* source;
    int32_t runtime_id;
    int calls;
    int false_calls;
  };
  const Reference references[] = {
      {"(function anonymous(x) { if (x) return 5; return 1; })", -1, 3, 1},
      {"(function(x) { if (x) return 7; return 3; })", runtime_id, 2, 2},
      {"(function() { return 8; })", -1, 0, -1},
  };
  int index = 0;
  for (const auto& ref : references) {
    auto wrapper = LEPUS_Eval_WITH_COVERAGE(
        ctx, ref.source, strlen(ref.source), "<input>",
        LEPUS_EVAL_FLAG_COMPILE_ONLY, 0, ref.runtime_id);
    ASSERT_EQ(LEPUS_TAG_FUNCTION_BYTECODE, LEPUS_VALUE_GET_TAG(wrapper));
    const auto path = "root/dynamic/" + std::to_string(index++);
    ExpectInstructions(dump, path, wrapper, 1);
    const auto* code =
        static_cast<LEPUSFunctionBytecode*>(LEPUS_VALUE_GET_PTR(wrapper));
    ASSERT_GT(code->cpool_count, 0);
    ExpectInstructions(dump, path + "/0", code->cpool[0], ref.calls,
                       ref.false_calls);
    if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, wrapper);
  }
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

#endif

#ifdef ENABLE_QUICKJS_DEBUGGER
TEST(QjsCoverage, LoadedBytecodeCountsBothEdgesAndStopsOnTake) {
  constexpr char kSource[] =
      "function choose(x) { if(x) return 5; return 1; }"
      "choose(false) + choose(true) + choose(true);";
  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  auto compiled = LEPUS_Eval(ctx, kSource, strlen(kSource), "precompiled.js",
                             LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(compiled));
  size_t length = 0;
  auto* bytes =
      LEPUS_WriteObject(ctx, &length, compiled, LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(bytes, nullptr);
  auto root = LEPUS_EvalBinary(ctx, bytes, length, LEPUS_EVAL_BINARY_LOAD_ONLY);
  ASSERT_FALSE(LEPUS_IsException(root));
  ASSERT_EQ(1, LEPUS_TrackBytecodeCoverage(ctx, root, 100));
  EXPECT_EQ(0, LEPUS_TrackBytecodeCoverage(ctx, root, 101));
  EXPECT_EQ(0, LEPUS_TrackBytecodeCoverage(ctx, LEPUS_NULL, 102));
  // Attaching and detaching a debugger must not remove the counter hook.
  JS_AttachDebugger(ctx);
  JS_DetachDebugger(ctx);
  auto value = LEPUS_EvalFunction(ctx, root, LEPUS_UNDEFINED);
  ASSERT_FALSE(LEPUS_IsException(value));
  EXPECT_EQ(11, LEPUS_VALUE_GET_INT(value));
  if (!LEPUS_IsGCMode(ctx)) {
    LEPUS_FreeValue(ctx, value);
    LEPUS_FreeValue(ctx, compiled);
    lepus_free(ctx, bytes);
  }
  LEPUS_RunGC(rt);

  EXPECT_EQ(nullptr, LEPUS_TakeBytecodeCoverage(ctx, 101, &length));
  EXPECT_EQ(0u, length);
  const char* json = LEPUS_TakeBytecodeCoverage(ctx, 100, &length);
  ASSERT_NE(nullptr, json);
  std::string dump(json, length);
  JS_FreeCoverageDumpString(json);
  EXPECT_NE(std::string::npos, dump.find("\"path\":\"root\""));
  EXPECT_NE(std::string::npos, dump.find("\"path\":\"root/0\""));
  EXPECT_NE(std::string::npos, dump.find("\"hits\":[[0,3]"));
  EXPECT_NE(std::string::npos, dump.find(",1,2]],\"hits\""));
  EXPECT_EQ(nullptr, LEPUS_TakeBytecodeCoverage(ctx, 100, &length));
  EXPECT_EQ(0u, length);
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, TakingOneRootLeavesOtherRootsLiveUntilTeardown) {
  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);
  constexpr char kSource[] = "(function unused() {return 0;});";
  for (int i = 0; i < 3; ++i) {
    auto root = LEPUS_Eval(ctx, kSource, strlen(kSource), "same.js",
                           LEPUS_EVAL_FLAG_COMPILE_ONLY);
    ASSERT_FALSE(LEPUS_IsException(root));
    ASSERT_EQ(1, LEPUS_TrackBytecodeCoverage(ctx, root, i));
    if (i == 1) {
      const char* dump = LEPUS_TakeBytecodeCoverage(ctx, 0, nullptr);
      ASSERT_NE(nullptr, dump);
      EXPECT_NE(nullptr, strstr(dump, "\"blocks\":[[0,0]]"));
      JS_FreeCoverageDumpString(dump);
      auto result = LEPUS_EvalFunction(ctx, root, LEPUS_UNDEFINED);
      ASSERT_FALSE(LEPUS_IsException(result));
      if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);
    } else if (!LEPUS_IsGCMode(ctx)) {
      LEPUS_FreeValue(ctx, root);
    }
  }
  const char* dump = LEPUS_TakeBytecodeCoverage(ctx, 1, nullptr);
  ASSERT_NE(nullptr, dump);
  EXPECT_NE(nullptr, strstr(dump, "\"blocks\":[[0,1]]"));
  EXPECT_NE(nullptr, strstr(dump, "\"blocks\":[[0,0]]"));
  JS_FreeCoverageDumpString(dump);
  // ID 2 is deliberately abandoned. Freeing the context releases its root.
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}
#endif  // ENABLE_QUICKJS_DEBUGGER

TEST(QjsCoverage, CoverageCompileOnlyCannotGenerateCodeCache) {
  constexpr int32_t kRuntimeId = 101;
  constexpr char kSource[] = "function covered() { return 1; }";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue compiled = LEPUS_Eval_WITH_COVERAGE(
      ctx, kSource, strlen(kSource), "coverage_codecache.js",
      LEPUS_EVAL_FLAG_COMPILE_ONLY | LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(compiled));

  size_t bytecode_length = 1;
  uint8_t* bytecode = LEPUS_WriteObject(ctx, &bytecode_length, compiled,
                                        LEPUS_WRITE_OBJ_BYTECODE);
  EXPECT_EQ(bytecode, nullptr);
  EXPECT_EQ(bytecode_length, 0u);

  LEPUSValue exception = LEPUS_GetException(ctx);
  const char* exception_string = LEPUS_ToCString(ctx, exception);
  ASSERT_NE(exception_string, nullptr);
  EXPECT_NE(std::string(exception_string)
                .find("cannot serialize coverage-instrumented bytecode"),
            std::string::npos);

  if (!LEPUS_IsGCMode(ctx)) {
    LEPUS_FreeCString(ctx, exception_string);
    LEPUS_FreeValue(ctx, exception);
    LEPUS_FreeValue(ctx, compiled);
    lepus_free(ctx, bytecode);
  }
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, DumpFiltersByRuntimeId) {
  constexpr int32_t kFirstRuntimeId = 101;
  constexpr int32_t kSecondRuntimeId = 202;
  constexpr char kFirstSource[] = R"(
    (function first() {
      return 1;
    })();
  )";
  constexpr char kSecondSource[] = R"(
    (function second() {
      return 2;
    })();
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kFirstSource, strlen(kFirstSource), "coverage_first.js",
      LEPUS_EVAL_TYPE_GLOBAL, 0, kFirstRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);
  result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kSecondSource, strlen(kSecondSource), "coverage_second.js",
      LEPUS_EVAL_TYPE_GLOBAL, 0, kSecondRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  std::string dump = CoverageDump(ctx, kFirstRuntimeId);
  EXPECT_NE(dump.find("\"scriptId\":\"1\""), std::string::npos);
  EXPECT_NE(dump.find("\"url\":\"coverage_first.js\""), std::string::npos);
  EXPECT_EQ(dump.find("coverage_second.js"), std::string::npos);
  EXPECT_NE(dump.find("\"ranges\":[["), std::string::npos);
  EXPECT_EQ(dump.find("\"startOffset\""), std::string::npos);
  EXPECT_EQ(dump.find("\"endOffset\""), std::string::npos);
  EXPECT_EQ(dump.find("\"count\""), std::string::npos);
  EXPECT_FALSE(CoverageFunctionRecord(dump, "first").empty());
  EXPECT_TRUE(CoverageFunctionRecord(dump, "second").empty());

  dump = CoverageDump(ctx, kSecondRuntimeId);
  EXPECT_NE(dump.find("\"scriptId\":\"1\""), std::string::npos);
  EXPECT_EQ(dump.find("coverage_first.js"), std::string::npos);
  EXPECT_NE(dump.find("\"url\":\"coverage_second.js\""), std::string::npos);
  EXPECT_TRUE(CoverageFunctionRecord(dump, "first").empty());
  EXPECT_FALSE(CoverageFunctionRecord(dump, "second").empty());

  EXPECT_EQ(CoverageDump(ctx, 12345), "{\"result\":[]}");

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, DumpBufferSurvivesGC) {
  constexpr int32_t kRuntimeId = 103;
  constexpr char kSource[] = R"(
    function survivesGC() {
      return 1;
    }
    survivesGC();
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kSource, strlen(kSource), "coverage_dump_buffer.js",
      LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  size_t dump_length = 0;
  const char* dump = JS_GetCoverageDumpString(ctx, kRuntimeId, &dump_length);
  ASSERT_NE(dump, nullptr);

  LEPUS_RunGC(rt);

  const std::string dump_copy(dump, dump_length);
  EXPECT_NE(dump_copy.find("\"scriptId\":\"1\""), std::string::npos);
  EXPECT_FALSE(CoverageFunctionRecord(dump_copy, "survivesGC").empty());
  JS_FreeCoverageDumpString(dump);

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, DumpSeparatesScriptsWithTheSameRuntimeId) {
  constexpr int32_t kRuntimeId = 104;
  constexpr char kFirstSource[] =
      "function fromFirstScript() {} fromFirstScript();";
  constexpr char kSecondSource[] =
      "function fromSecondScript() {} fromSecondScript();";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kFirstSource, strlen(kFirstSource), "coverage_same_runtime_first.js",
      LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  result = LEPUS_Eval_WITH_COVERAGE(ctx, kSecondSource, strlen(kSecondSource),
                                    "coverage_same_runtime_second.js",
                                    LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  const std::string dump = CoverageDump(ctx, kRuntimeId);
  EXPECT_NE(dump.find("\"scriptId\":\"1\",\"url\":"
                      "\"coverage_same_runtime_first.js\""),
            std::string::npos);
  EXPECT_NE(dump.find("\"scriptId\":\"2\",\"url\":"
                      "\"coverage_same_runtime_second.js\""),
            std::string::npos);

  const size_t first_url = dump.find("coverage_same_runtime_first.js");
  const size_t first_function = dump.find("fromFirstScript");
  const size_t second_url = dump.find("coverage_same_runtime_second.js");
  const size_t second_function = dump.find("fromSecondScript");
  ASSERT_NE(first_url, std::string::npos);
  ASSERT_NE(first_function, std::string::npos);
  ASSERT_NE(second_url, std::string::npos);
  ASSERT_NE(second_function, std::string::npos);
  EXPECT_LT(first_url, first_function);
  EXPECT_LT(first_function, second_url);
  EXPECT_LT(second_url, second_function);

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, NonPositiveRuntimeIdDoesNotEnableCoverage) {
  constexpr char kZeroRuntimeSource[] = R"(
    (function zeroRuntime() {
      return 1;
    })();
  )";
  constexpr char kNegativeRuntimeSource[] = R"(
    (function negativeRuntime() {
      return 2;
    })();
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kZeroRuntimeSource, strlen(kZeroRuntimeSource),
      "coverage_zero_runtime.js", LEPUS_EVAL_TYPE_GLOBAL, 0, 0);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);
  result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kNegativeRuntimeSource, strlen(kNegativeRuntimeSource),
      "coverage_negative_runtime.js", LEPUS_EVAL_TYPE_GLOBAL, 0, -1);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  EXPECT_EQ(CoverageDump(ctx, -1), "{\"result\":[]}");

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, PositiveRuntimeIdAutomaticallyCollectsCoverage) {
  constexpr int32_t kRuntimeId = 101;
  constexpr char kSkippedSource[] = R"(
    function skipped() {
      return 1;
    }
    skipped();
  )";
  constexpr char kTrackedSource[] = R"(
    function tracked() {
      return 2;
    }
    tracked();
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result =
      LEPUS_Eval(ctx, kSkippedSource, strlen(kSkippedSource),
                 "coverage_without_runtime_id.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);
  EXPECT_EQ(CoverageDump(ctx, kRuntimeId), "{\"result\":[]}");

  result = LEPUS_Eval_WITH_COVERAGE(ctx, kTrackedSource, strlen(kTrackedSource),
                                    "coverage_positive_runtime.js",
                                    LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  std::string dump = CoverageDump(ctx, kRuntimeId);
  EXPECT_TRUE(CoverageFunctionRecord(dump, "skipped").empty());
  std::string tracked = CoverageFunctionRecord(dump, "tracked");
  EXPECT_FALSE(tracked.empty());
  EXPECT_TRUE(CoverageRecordHasCount(tracked, 1));

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, CoverageCountersContinueAfterEval) {
  constexpr int32_t kRuntimeId = 102;
  constexpr char kSource[] = R"(
    function hit() {
      return 1;
    }
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kSource, strlen(kSource), "coverage_continues_after_eval.js",
      LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  std::string hit =
      CoverageFunctionRecord(CoverageDump(ctx, kRuntimeId), "hit");
  ASSERT_FALSE(hit.empty());
  EXPECT_FALSE(CoverageRecordHasCount(hit, 1));

  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  LEPUSValue hit_function = LEPUS_GetPropertyStr(ctx, global, "hit");
  ASSERT_TRUE(LEPUS_IsFunction(ctx, hit_function));
  LEPUSValue call_result =
      LEPUS_Call(ctx, hit_function, LEPUS_UNDEFINED, 0, nullptr);
  ASSERT_FALSE(LEPUS_IsException(call_result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, call_result);

  std::string hit_after_first_call =
      CoverageFunctionRecord(CoverageDump(ctx, kRuntimeId), "hit");
  EXPECT_TRUE(CoverageRecordHasCount(hit_after_first_call, 1));

  call_result = LEPUS_Call(ctx, hit_function, LEPUS_UNDEFINED, 0, nullptr);
  ASSERT_FALSE(LEPUS_IsException(call_result));

  hit = CoverageFunctionRecord(CoverageDump(ctx, kRuntimeId), "hit");
  EXPECT_TRUE(CoverageRecordHasCount(hit, 2));

  if (!LEPUS_IsGCMode(ctx)) {
    LEPUS_FreeValue(ctx, call_result);
    LEPUS_FreeValue(ctx, hit_function);
    LEPUS_FreeValue(ctx, global);
  }
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, PrimjsCountersSurviveGC) {
  constexpr int32_t kRuntimeId = 103;
  constexpr char kSource[] = R"(
    (function hit(value) {
      if (value) {
        return 1;
      } else {
        return 2;
      }
    })(true);
    (function neverCalled() {
      return 3;
    });
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kSource, strlen(kSource), "coverage_test.js", LEPUS_EVAL_TYPE_GLOBAL,
      0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  LEPUS_RunGC(rt);

  std::string dump = CoverageDump(ctx, kRuntimeId);

  std::string hit = CoverageFunctionRecord(dump, "hit");
  std::string never_called = CoverageFunctionRecord(dump, "neverCalled");
  EXPECT_FALSE(hit.empty());
  EXPECT_TRUE(CoverageRecordHasCount(hit, 1));
  EXPECT_FALSE(never_called.empty());
  EXPECT_TRUE(CoverageRecordHasCount(never_called, 0));
  EXPECT_FALSE(CoverageRecordHasCount(never_called, 1));

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCoverage, ContinuationsOnlyMarkDistinctReachability) {
  constexpr int32_t kRuntimeId = 104;
  constexpr char kSource[] = R"(
    var sink = 0;
    function terminal() {
      return 1;
    }
    function afterIf(value) {
      if (value) {
        sink++;
      }
      sink++;
    }
    function expressionContinuation(flag) {
      return (flag ? fail() : 0) + tail();
    }
    function fail() {
      throw new Error("boom");
    }
    function tail() {
      return 7;
    }
    function* stalledGenerator() {
      return (yield 1) + tail();
    }
    function* resumedGenerator() {
      return (yield 1) + tail();
    }

    terminal();
    afterIf(true);
    afterIf(false);
    try {
      expressionContinuation(true);
    } catch (_) {}
    expressionContinuation(false);

    var stalled = stalledGenerator();
    stalled.next();
    var resumed = resumedGenerator();
    resumed.next();
    resumed.next(2);
  )";

  LEPUSRuntime* rt = LEPUS_NewRuntime();
  ASSERT_NE(rt, nullptr);
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);

  LEPUSValue result = LEPUS_Eval_WITH_COVERAGE(
      ctx, kSource, strlen(kSource), "coverage_continuations.js",
      LEPUS_EVAL_TYPE_GLOBAL, 0, kRuntimeId);
  ASSERT_FALSE(LEPUS_IsException(result));
  if (!LEPUS_IsGCMode(ctx)) LEPUS_FreeValue(ctx, result);

  const std::string dump = CoverageDump(ctx, kRuntimeId);

  const char* terminal_return = strstr(kSource, "return 1;");
  ASSERT_NE(terminal_return, nullptr);
  const char* terminal_end = strchr(terminal_return, '}');
  ASSERT_NE(terminal_end, nullptr);
  const std::string terminal = CoverageFunctionRecord(dump, "terminal");
  ASSERT_FALSE(terminal.empty());
  EXPECT_EQ(CoverageRangeCountStartingAt(
                terminal, static_cast<size_t>(terminal_end - kSource)),
            0u);

  const char* after_if_function = strstr(kSource, "function afterIf");
  ASSERT_NE(after_if_function, nullptr);
  const char* first_sink = strstr(after_if_function, "sink++;");
  ASSERT_NE(first_sink, nullptr);
  const char* after_if_sink = strstr(first_sink + 1, "sink++;");
  ASSERT_NE(after_if_sink, nullptr);
  const size_t after_if_sink_offset =
      static_cast<size_t>(after_if_sink - kSource);
  const std::string after_if = CoverageFunctionRecord(dump, "afterIf");
  ASSERT_FALSE(after_if.empty());
  EXPECT_EQ(CoverageRangeCountStartingAt(after_if, after_if_sink_offset), 1u);
  EXPECT_EQ(CoverageCountStartingAt(after_if, after_if_sink_offset), 2);

  const char* expression_function =
      strstr(kSource, "function expressionContinuation");
  ASSERT_NE(expression_function, nullptr);
  const char* expression_merge = strstr(expression_function, ") + tail();");
  ASSERT_NE(expression_merge, nullptr);
  const std::string expression =
      CoverageFunctionRecord(dump, "expressionContinuation");
  ASSERT_FALSE(expression.empty());
  EXPECT_EQ(CoverageCountStartingAt(
                expression, static_cast<size_t>(expression_merge - kSource)),
            1);

  const char* stalled_function = strstr(kSource, "function* stalledGenerator");
  ASSERT_NE(stalled_function, nullptr);
  const char* stalled_resume = strstr(stalled_function, ") + tail();");
  ASSERT_NE(stalled_resume, nullptr);
  const std::string stalled = CoverageFunctionRecord(dump, "stalledGenerator");
  ASSERT_FALSE(stalled.empty());
  EXPECT_EQ(CoverageCountStartingAt(
                stalled, static_cast<size_t>(stalled_resume - kSource)),
            0);

  const char* resumed_function = strstr(kSource, "function* resumedGenerator");
  ASSERT_NE(resumed_function, nullptr);
  const char* resumed_resume = strstr(resumed_function, ") + tail();");
  ASSERT_NE(resumed_resume, nullptr);
  const std::string resumed = CoverageFunctionRecord(dump, "resumedGenerator");
  ASSERT_FALSE(resumed.empty());
  EXPECT_EQ(CoverageCountStartingAt(
                resumed, static_cast<size_t>(resumed_resume - kSource)),
            1);

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

}  // namespace
