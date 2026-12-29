// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License, Version 2.0, in the LICENSE file.

#include <cstring>
#include <string>

#include "gtest/gtest.h"
extern "C" {
#include "quickjs/include/quickjs.h"
}
#include "gc/trace-gc.h"
#include "quickjs/include/quickjs-inner.h"
#ifdef ENABLE_QUICKJS_DEBUGGER
#include "inspector/interface.h"
#endif

// The functions of a script share one copy of the source text they cover
// when that is smaller than a copy for each of them. Either way, everything
// that reads the text must see what it saw with a copy per function.
class FunctionSourceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    runtime_ = LEPUS_NewRuntime();
    ASSERT_NE(runtime_, nullptr);
    context_ = LEPUS_NewContext(runtime_);
    ASSERT_NE(context_, nullptr);
    RecordProperty("memory_mode", runtime_->gc_enable ? "gc" : "rc");
  }
  void TearDown() override {
    if (context_) LEPUS_FreeContext(context_);
    if (runtime_) LEPUS_FreeRuntime(runtime_);
  }
  void Release(LEPUSValue value) {
    if (!runtime_->gc_enable) LEPUS_FreeValue(context_, value);
  }
  std::string ToString(LEPUSValueConst value) {
    size_t len = 0;
    const char* text = LEPUS_ToCStringLen(context_, &len, value);
    std::string result = text ? std::string(text, len) : "<null>";
    if (text && !runtime_->gc_enable) LEPUS_FreeCString(context_, text);
    return result;
  }
  std::string ExceptionText() {
    LEPUSValue exception = LEPUS_GetException(context_);
    HandleScope scope(context_, &exception, HANDLE_TYPE_LEPUS_VALUE);
    std::string text = ToString(exception);
    Release(exception);
    return text;
  }
  // Runs a script and discards its completion value.
  void Run(const std::string& source, int flags = LEPUS_EVAL_TYPE_GLOBAL) {
    LEPUSValue result = LEPUS_Eval(context_, source.c_str(), source.size(),
                                   "function-source.js", flags);
    if (LEPUS_IsException(result)) {
      ADD_FAILURE() << ExceptionText();
      return;
    }
    Release(result);
  }
  // Returns the string value of an expression.
  std::string EvalString(const std::string& expression) {
    LEPUSValue result =
        LEPUS_Eval(context_, expression.c_str(), expression.size(),
                   "<expression>", LEPUS_EVAL_TYPE_GLOBAL);
    if (LEPUS_IsException(result)) return "exception: " + ExceptionText();
    HandleScope scope(context_, &result, HANDLE_TYPE_LEPUS_VALUE);
    std::string text = ToString(result);
    Release(result);
    return text;
  }
  // Runs body inside a function with an assertion helper; fails the test if
  // it throws.
  void Check(const char* body) {
    Run(std::string(R"JS((function() {
      'use strict';
      function same(value, expected) {
        if (value !== expected) {
          throw new Error('got ' + JSON.stringify(value) + ', expected ' +
                          JSON.stringify(expected));
        }
      }
      function message(operation) {
        try { operation(); } catch (error) { return error.message; }
        return 'no error';
      }
    )JS") +
        body + "\n})()");
  }
  // The bytecode of a global function, which the global keeps alive.
  LEPUSFunctionBytecode* GlobalBytecode(const char* name) {
    LEPUSValue global = LEPUS_GetGlobalObject(context_);
    LEPUSValue value = LEPUS_GetPropertyStr(context_, global, name);
    Release(global);
    if (!LEPUS_IsFunction(context_, value)) {
      ADD_FAILURE() << name << " is not a function";
      Release(value);
      return nullptr;
    }
    auto* bytecode = LEPUS_VALUE_GET_OBJ(value)->u.func.function_bytecode;
    Release(value);
    return bytecode;
  }

  LEPUSRuntime* runtime_ = nullptr;
  LEPUSContext* context_ = nullptr;
};

TEST_F(FunctionSourceTest, NestedFunctionsShareOneCopy) {
  const std::string script =
      "globalThis.outer = function outer(a) {\n"
      "  function inner(b) { return (c) => a + b + c; }\n"
      "  return inner;\n"
      "};\n"
      "globalThis.inner = outer(1);\n"
      "globalThis.arrow = inner(2);\n";
  Run(script);
  auto* outer = GlobalBytecode("outer");
  auto* inner = GlobalBytecode("inner");
  auto* arrow = GlobalBytecode("arrow");
  ASSERT_TRUE(outer && inner && arrow);
  for (auto* b : {outer, inner, arrow}) {
    ASSERT_TRUE(b->has_debug);
    EXPECT_TRUE(b->source_in_shared);
    EXPECT_EQ(b->debug.shared_source, outer->debug.shared_source);
  }
  ASSERT_NE(outer->debug.shared_source, nullptr);
  EXPECT_LT(static_cast<size_t>(outer->debug.shared_source->len),
            script.size());
  EXPECT_EQ(EvalString("outer.toString()"),
            "function outer(a) {\n"
            "  function inner(b) { return (c) => a + b + c; }\n"
            "  return inner;\n"
            "}");
  EXPECT_EQ(EvalString("inner.toString()"),
            "function inner(b) { return (c) => a + b + c; }");
  EXPECT_EQ(EvalString("arrow.toString()"), "(c) => a + b + c");
}

TEST_F(FunctionSourceTest, ToStringReturnsEachFunctionsText) {
  Check(R"JS(
    class Base {
      constructor(v) { this.v = v; } m() { return 1; } static s() { return 2; }
      get g() { return 3; }
    }
    class Derived extends Base {}
    same(Base.toString(), `class Base {
      constructor(v) { this.v = v; } m() { return 1; } static s() { return 2; }
      get g() { return 3; }
    }`);
    same(Derived.toString(), 'class Derived extends Base {}');
    same(Base.prototype.m.toString(), 'm() { return 1; }');
    same(Base.s.toString(), 's() { return 2; }');
    same(Object.getOwnPropertyDescriptor(Base.prototype, 'g').get.toString(),
         'get g() { return 3; }');
    async function af() { await 1; }
    function* gf() { yield 1; }
    same(af.toString(), 'async function af() { await 1; }');
    same(gf.toString(), 'function* gf() { yield 1; }');
    same((function () { return (z) => z; })().toString(), '(z) => z');
    same(new Function('a', 'b', 'return a + b').toString(),
         'function anonymous(a,b\n) {\nreturn a + b\n}');
    same(eval('(function evf(q) { return q; })').toString(),
         'function evf(q) { return q; }');
  )JS");
}

TEST_F(FunctionSourceTest, CallerNamesResolveInEveryFunction) {
  Check(R"JS(
    const o = { a: {} };
    same(message(() => o.a.b()), 'o.a.b is not a function');
    same(message(function () { return (function () { return o.a.c(1); })(); }),
         'o.a.c is not a function');
    same(message(() => o.a['d'](1, 2)), "o.a['d'] is not a function");
    same(message(() => new o.a.n()), 'o.a.n is not a function');
    class K { constructor() { o.a.k(); } }
    same(message(() => new K()), 'o.a.k is not a function');
    same(message(() => (function () {})()()),
         '(function () {})() is not a function');
    same(message(() => new Function('o', 'return o.a.f()')(o)),
         'o.a.f is not a function');
    same(message(() => eval('o.a.e()')), 'o.a.e is not a function');
  )JS");
}

TEST_F(FunctionSourceTest, CallerNamesResolveInTheScript) {
  Run(R"JS(
    var o = { a: {} };
    var messages = [];
    try { o.a.t(); } catch (e) { messages.push(e.message); }
    try { (function () {})()(); } catch (e) { messages.push(e.message); }
    try { (o.a.p)(); } catch (e) { messages.push(e.message); }
    function unused() { return 1; }
  )JS");
  EXPECT_EQ(EvalString("messages.join('|')"),
            "o.a.t is not a function|(function () {})() is not a function|"
            "(o.a.p) is not a function");
}

TEST_F(FunctionSourceTest, FunctionsOutliveTheirScript) {
  Run("globalThis.kept = (function () {\n"
      "  return function kept(a) { return a + 1; };\n"
      "})();\n");
  LEPUS_RunGC(runtime_);
  auto* kept = GlobalBytecode("kept");
  ASSERT_NE(kept, nullptr);
  EXPECT_TRUE(kept->source_in_shared);
  EXPECT_EQ(EvalString("kept.toString()"),
            "function kept(a) { return a + 1; }");
  Run("kept = null;");
  LEPUS_RunGC(runtime_);
}

TEST_F(FunctionSourceTest, OneFunctionKeepsItsOwnCopy) {
  Run("globalThis.single = new Function('a', 'return a');");
  auto* single = GlobalBytecode("single");
  ASSERT_NE(single, nullptr);
  ASSERT_TRUE(single->has_debug);
  EXPECT_FALSE(single->source_in_shared);
  EXPECT_EQ(single->debug.shared_source, nullptr);
  EXPECT_NE(single->debug.source, nullptr);
  EXPECT_EQ(EvalString("single.toString()"),
            "function anonymous(a\n) {\nreturn a\n}");
}

TEST_F(FunctionSourceTest, SharedCopyLeavesOutTextNoFunctionNeeds) {
  const std::string padding(10000, 'x');
  const std::string functions =
      "function f() { return function g() { return 1; }; }";
  Run("var head = '" + padding + "';\n" + "globalThis.f = " + functions +
      ";\nglobalThis.g = f();\n// " + padding + "\n");
  auto* f = GlobalBytecode("f");
  ASSERT_NE(f, nullptr);
  ASSERT_TRUE(f->source_in_shared);
  // From the first function to the last caller name, `f` in `f()`.
  const JSSharedSource* shared = f->debug.shared_source;
  EXPECT_EQ(std::string(shared->data, shared->len),
            functions + ";\nglobalThis.g = f");
  EXPECT_EQ(EvalString("g.toString()"), "function g() { return 1; }");
}

TEST_F(FunctionSourceTest, StripKeepsNoSource) {
  Run("globalThis.s = function s() { return function t() {}; };",
      LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_STRIP);
  auto* s = GlobalBytecode("s");
  ASSERT_NE(s, nullptr);
  EXPECT_FALSE(s->has_debug);
  EXPECT_FALSE(s->source_in_shared);
}

TEST_F(FunctionSourceTest, MemoryUsageCountsTheSharedCopy) {
  Run("globalThis.f = function f() { return function g() { return 1; }; };"
      "globalThis.g = f();");
  LEPUSMemoryUsage usage;
  LEPUS_ComputeMemoryUsage(runtime_, &usage);
  if (!runtime_->gc_enable) EXPECT_GT(usage.lepus_func_size, 0);
}

#ifdef ENABLE_QUICKJS_DEBUGGER
TEST_F(FunctionSourceTest, DebugSourceIsTheFunctionTextOnly) {
  Run("globalThis.f = function f() { return function g() { return 1; }; };"
      "globalThis.g = f();");
  auto* g = GlobalBytecode("g");
  ASSERT_NE(g, nullptr);
  ASSERT_TRUE(g->source_in_shared);
  // Callers read the result as a NUL-terminated string.
  const char* text = GetFunctionDebugSource(context_, g);
  ASSERT_NE(text, nullptr);
  EXPECT_STREQ(text, "function g() { return 1; }");
  EXPECT_EQ(GetFunctionDebugSourceLen(context_, g),
            static_cast<int32_t>(strlen(text)));
  EXPECT_FALSE(g->source_in_shared);
  EXPECT_EQ(EvalString("g.toString()"), "function g() { return 1; }");
}

// A function with its own copy of its source keeps the shared source only to
// read its caller names.
TEST_F(FunctionSourceTest, OwnSourceKeepsSharedSourceOnlyForCallerNames) {
  Run("globalThis.f = function f() { return function g() { return 1; }; };"
      "globalThis.g = f();"
      "globalThis.h = function h(o) { return o.a.b(); };");
  auto* f = GlobalBytecode("f");
  auto* g = GlobalBytecode("g");
  auto* h = GlobalBytecode("h");
  ASSERT_TRUE(f && g && h);
  const JSSharedSource* shared = h->debug.shared_source;
  ASSERT_NE(shared, nullptr);
  for (auto* b : {f, g, h}) {
    ASSERT_TRUE(b->source_in_shared);
    ASSERT_EQ(b->debug.shared_source, shared);
  }
  ASSERT_EQ(f->debug.caller_size, 0u);
  ASSERT_EQ(g->debug.caller_size, 0u);
  ASSERT_GT(h->debug.caller_size, 0u);
  const int32_t holders = shared->ref_count;

  EXPECT_STREQ(GetFunctionDebugSource(context_, g),
               "function g() { return 1; }");
  EXPECT_FALSE(g->source_in_shared);
  EXPECT_EQ(g->debug.shared_source, nullptr);
  if (!runtime_->gc_enable) EXPECT_EQ(shared->ref_count, holders - 1);

  EXPECT_STREQ(GetFunctionDebugSource(context_, h),
               "function h(o) { return o.a.b(); }");
  EXPECT_FALSE(h->source_in_shared);
  EXPECT_EQ(h->debug.shared_source, shared);
  EXPECT_EQ(EvalString("try { h({ a: {} }); } catch (e) { e.message }"),
            "o.a.b is not a function");

  const char replaced[] = "function f() { return 2; }";
  SetFunctionDebugSource(context_, f, replaced,
                         static_cast<int32_t>(strlen(replaced)));
  EXPECT_FALSE(f->source_in_shared);
  EXPECT_EQ(f->debug.shared_source, nullptr);
  EXPECT_EQ(GetFunctionDebugSourceLen(context_, f),
            static_cast<int32_t>(strlen(replaced)));
  EXPECT_EQ(EvalString("f.toString()"), replaced);
  if (!runtime_->gc_enable) EXPECT_EQ(shared->ref_count, holders - 2);
  EXPECT_EQ(EvalString("g().toString() + '|' + g.toString()"),
            "1|function g() { return 1; }");
}

TEST_F(FunctionSourceTest, CallerStringsOfTheScriptResolve) {
  const char source[] =
      "var o = { a: {} }; o.a.b(); o['c'].d(1);\n"
      "function h() { return o.a.e(); }\n";
  LEPUSValue script =
      LEPUS_Eval(context_, source, strlen(source), "callers.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(script)) << ExceptionText();
  HandleScope scope(context_, &script, HANDLE_TYPE_LEPUS_VALUE);
  auto* b = static_cast<LEPUSFunctionBytecode*>(LEPUS_VALUE_GET_PTR(script));
  ASSERT_TRUE(b->has_debug);
  EXPECT_NE(b->debug.shared_source, nullptr);
  LEPUSValue global = LEPUS_GetGlobalObject(context_);
  LEPUS_SetPropertyStr(context_, global, "callers",
                       GetFunctionCallerString(context_, b));
  Release(global);
  EXPECT_EQ(EvalString("Object.values(callers).join('|')"), "o.a.b|o['c'].d");
  Release(script);
}
#endif
