// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <cstring>
#include <memory>

#include "gtest/gtest.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "quickjs/include/quickjs-libc.h"
#include "quickjs/include/quickjs.h"
#ifdef __cplusplus
}
#endif
#include "quickjs/include/quickjs-inner.h"

namespace {

int CountOpcode(LEPUSValueConst function, uint8_t opcode) {
  const LEPUSFunctionBytecode *b =
      LEPUS_VALUE_GET_OBJ(function)->u.func.function_bytecode;
  int count = 0;
  for (int pos = 0; pos < b->byte_code_len;) {
    const uint8_t op = b->byte_code_buf[pos];
    if (op == opcode) count++;
    pos += short_opcode_info(op).size;
  }
  return count;
}

}  // namespace

TEST(QjsCompiler, Parse) {
  std::string src = R"(let arr = [1, 2, 3];
    arr.length = 10;
    console.log(arr.splice(1, 1));
    console.log(arr);
  )";

  auto *rt = LEPUS_NewRuntime();
  auto *ctx = LEPUS_NewContext(rt);

  LEPUSValue ret = LEPUS_Eval(ctx, src.c_str(), src.length(), "",
                              LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_TRUE(LEPUS_VALUE_GET_TAG(ret) != LEPUS_TAG_EXCEPTION);

  if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, ret);
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

TEST(QjsCompiler, DebuggerStatementParse) {
  auto *rt = LEPUS_NewRuntime();
  auto *ctx = LEPUS_NewContext(rt);

  {
    const char *src = "debugger;";
    LEPUSValue ret =
        LEPUS_Eval(ctx, src, strlen(src), "", LEPUS_EVAL_FLAG_COMPILE_ONLY);
    ASSERT_FALSE(LEPUS_IsException(ret));
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, ret);
  }

  {
    const char *src = "debugger\nlet x = 1;";
    LEPUSValue ret =
        LEPUS_Eval(ctx, src, strlen(src), "", LEPUS_EVAL_FLAG_COMPILE_ONLY);
    ASSERT_FALSE(LEPUS_IsException(ret));
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, ret);
  }

  {
    const char *src = "debugger 1;";
    LEPUSValue ret =
        LEPUS_Eval(ctx, src, strlen(src), "", LEPUS_EVAL_FLAG_COMPILE_ONLY);
    ASSERT_TRUE(LEPUS_IsException(ret));
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, ret);
  }

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}

// A reference object per binding makes destructured parameters several times
// slower, so only bindings inside a 'with' statement may create one.
TEST(QjsCompiler, DestructuredVarNeedsReferenceOnlyInsideWith) {
  auto *rt = LEPUS_NewRuntime();
  auto *ctx = LEPUS_NewContext(rt);

  struct {
    const char *source;
    bool has_reference;
  } cases[] = {
      {"(function({a, b = 1}) { return a + b; })", false},
      {"(function(o) { var {a, b = 1} = o; return a + b; })", false},
      {"(function(o) { for (var {a} of o) ; return a; })", false},
      {"(function(o) { with (o) { var {a} = o; } return a; })", true},
  };
  for (const auto &item : cases) {
    SCOPED_TRACE(item.source);
    LEPUSValue function = LEPUS_Eval(ctx, item.source, strlen(item.source), "",
                                     LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_TRUE(LEPUS_IsFunction(ctx, function));
    EXPECT_EQ(CountOpcode(function, OP_put_ref_value) > 0, item.has_reference);
    EXPECT_EQ(CountOpcode(function, OP_make_loc_ref), item.has_reference);
    if (!rt->gc_enable) LEPUS_FreeValue(ctx, function);
  }

  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
}
