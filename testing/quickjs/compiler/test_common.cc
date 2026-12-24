// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include <pthread.h>

#include <cstring>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "quickjs/include/libregexp.h"
#include "quickjs/include/quickjs-libc.h"
#include "quickjs/include/quickjs.h"
#ifdef __cplusplus
}
#endif
#include "gc/trace-gc.h"
#ifdef ROS_FORCE_GC
#include "gc/ros_allocator.h"
#endif
#include "quickjs/include/bignum.h"
#include "quickjs/include/quickjs-inner.h"

#ifndef countof
#define countof(x) (sizeof(x) / sizeof((x)[0]))
#endif

int32_t typed_array_is_detached(LEPUSContext*, LEPUSObject*);
double set_date_fields(double[], int, int);

namespace common_qjs_test {
LEPUSValue js_deep_copy(LEPUSContext* ctx, LEPUSValueConst this_val, int argc,
                        LEPUSValueConst* argv) {
  size_t psize;
  uint8_t* buf;
  if (argc == 0) return LEPUS_UNDEFINED;
  if (argc > 1) {
    LEPUS_ThrowSyntaxError(ctx, "transfer is not supported!");
    return LEPUS_EXCEPTION;
  }
  buf = LEPUS_WriteObject(ctx, &psize, argv[0], LEPUS_WRITE_OBJ_BYTECODE);
  LEPUSValue val = LEPUS_ReadObject(ctx, buf, psize, LEPUS_READ_OBJ_BYTECODE);
  if (!ctx->rt->gc_enable) lepus_free(ctx, buf);
  return val;
}

// Runs queued jobs the way a host does once its call into JS returns.
static LEPUSValue js_drain_jobs(LEPUSContext* ctx, LEPUSValueConst this_val,
                                int argc, LEPUSValueConst* argv) {
  LEPUSContext* job_ctx;
  int ret = 1;
  while (ret > 0) ret = LEPUS_ExecutePendingJob(ctx->rt, &job_ctx);
  return ret < 0 ? LEPUS_EXCEPTION : LEPUS_UNDEFINED;
}

static const LEPUSCFunctionListEntry func_list[] = {
    LEPUS_CFUNC_DEF("structuredClone", 1, js_deep_copy),
    LEPUS_CFUNC_DEF("drainJobs", 0, js_drain_jobs)};

static void RegisterAssert(LEPUSContext* ctx);

class CommonQjsTest : public ::testing::Test {
 protected:
  CommonQjsTest() = default;
  ~CommonQjsTest() override = default;

  void SetUp() override {
    rt_ = LEPUS_NewRuntime();
    ctx_ = LEPUS_NewContext(rt_);
    LEPUSValue global = LEPUS_GetGlobalObject(ctx_);

    LEPUS_SetPropertyFunctionList(ctx_, global, func_list, countof(func_list));
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, global);
    RegisterAssert(ctx_);
    lepus_std_add_helpers(ctx_, 0, NULL);
  }

  void TearDown() override {
    lepus_std_free_handlers(rt_);
    LEPUS_FreeContext(ctx_);
    LEPUS_FreeRuntime(rt_);
  }

  LEPUSContext* ctx_;
  LEPUSRuntime* rt_;
};

TEST_F(CommonQjsTest, RCCycleGCReportsAfterSweepWithoutReentrantNotifications) {
  if (rt_->gc_enable) GTEST_SKIP() << "RC cycle collection only";
  LEPUS_SetGCThreshold(rt_, SIZE_MAX);
  ASSERT_EQ(rt_->gc_info_threshold, 0u);

  const char* source = R"(
    (() => {
      const object = { payload: new ArrayBuffer(64 * 1024) };
      object.self = object;
    })();
  )";
  auto result = LEPUS_Eval(ctx_, source, strlen(source), "gc-info.js",
                           LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  LEPUS_FreeValue(ctx_, result);
  const size_t before = LEPUS_GetHeapSize(rt_);

  class Observer final : public GCObserver {
   public:
    explicit Observer(LEPUSRuntime* rt) : rt_(rt) {
      LEPUS_SetGCObserver(rt_, this);
    }
    ~Observer() override { LEPUS_SetGCObserver(rt_, nullptr); }
    void OnGC(std::string info) override {
      ++calls;
      message = std::move(info);
      heap_size = LEPUS_GetHeapSize(rt_);
      in_sweep = LEPUS_IsInGCSweep(rt_);
      if (reenter) {
        reenter = false;
        LEPUS_RunGC(rt_);
      }
    }

    int calls = 0;
    std::string message;
    size_t heap_size = 0;
    bool in_sweep = false;
    bool reenter = false;

   private:
    LEPUSRuntime* rt_;
  } observer(rt_);

  EXPECT_EQ(LEPUS_GetGCObserver(rt_), &observer);
  LEPUS_RunGC(rt_);
  ASSERT_EQ(observer.calls, 1);
  EXPECT_FALSE(observer.in_sweep);
  const size_t after = LEPUS_GetHeapSize(rt_);
  EXPECT_EQ(observer.heap_size, after);
  ASSERT_LT(after, before);
  EXPECT_GE(before - after, 64u * 1024);
  EXPECT_NE(observer.message.find("\"is_full_gc\": true"), std::string::npos);
  EXPECT_NE(observer.message.find(
                "\"heapsize_after\": " + std::to_string(after / 1024) + ","),
            std::string::npos);

  // An empty collection still reports, independently of allocation thresholds.
  LEPUS_SetGCInfoThreshold(rt_, SIZE_MAX);
  observer.reenter = true;
  LEPUS_RunGC(rt_);
  EXPECT_EQ(observer.calls, 2);
  EXPECT_FALSE(observer.in_sweep);
  EXPECT_EQ(observer.heap_size, after);
  EXPECT_EQ(rt_->gc_depth, 0);

  LEPUS_SetGCObserver(rt_, nullptr);
  EXPECT_EQ(LEPUS_GetGCObserver(rt_), nullptr);
  LEPUS_RunGC(rt_);
  EXPECT_EQ(observer.calls, 2);
}

static void js_print(LEPUSContext* ctx, LEPUSValueConst this_val, int argc,
                     LEPUSValueConst* argv, std::string& result) {
  int i;
  const char* str;
  for (i = 0; i < argc; i++) {
    if (i != 0) result += ' ';
    str = LEPUS_ToCString(ctx, argv[i]);
    result += str;
    if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, str);
  }
  result += "\n";
}

static std::string js_get_exception_string(LEPUSContext* ctx) {
  std::string result = "";
  LEPUSValue exception_val, val;
  const char* stack;
  uint8_t is_error;

  exception_val = LEPUS_GetException(ctx);
  HandleScope func_scope(ctx, &exception_val, HANDLE_TYPE_LEPUS_VALUE);
  is_error = LEPUS_IsError(ctx, exception_val);
  if (!is_error) result += "Throw: ";

  js_print(ctx, LEPUS_NULL, 1, (LEPUSValueConst*)&exception_val, result);
  if (is_error) {
    val = LEPUS_GetPropertyStr(ctx, exception_val, "stack");
    if (!LEPUS_IsUndefined(val)) {
      stack = LEPUS_ToCString(ctx, val);
      result += stack;
      // result += "\n";
      if (!ctx->rt->gc_enable) LEPUS_FreeCString(ctx, stack);
    }
    if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, val);
  }
  if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, exception_val);
  return result;
}

static std::string js_dump_unhandled_rejection(LEPUSContext* ctx) {
  std::string result = "";
  int count = 0;
  while (LEPUS_MoveUnhandledRejectionToException(ctx)) {
    result += js_get_exception_string(ctx);
    count++;
  }
  // if (count == 0) return result;
  return result;
}

static bool js_run(LEPUSContext* ctx, const char* filename, LEPUSValue& ret) {
  uint8_t* buf;
  int eval_flags;
  size_t buf_len;
  buf = lepus_load_file(ctx, &buf_len, filename);
  if (!buf) {
    ret = LEPUS_UNDEFINED;
    return false;
  }
  eval_flags = LEPUS_EVAL_TYPE_GLOBAL;
  ret = LEPUS_Eval(ctx, (const char*)buf, buf_len, filename, eval_flags);
  free(buf);
  return true;
}
TEST_F(CommonQjsTest, NullishCoalescingValues) {
  std::string src = R"(
    if ((null ?? 3) !== 3) throw new Error("null must use the fallback");
    if ((undefined ?? 3) !== 3)
      throw new Error("undefined must use the fallback");
    if ((null ?? undefined ?? 3) !== 3)
      throw new Error("nullish chain must use the fallback");
    if ((null ?? 0 ?? 3) !== 0)
      throw new Error("nullish chain must preserve zero");

    function coalesce(value) { return value ?? 3; }
    for (const value of [null, undefined]) {
      if (coalesce(value) !== 3) throw new Error("dynamic nullish value");
    }
    for (const value of [0, -0, false, "", NaN, 42, true, "value",
                         {}, [], Symbol("value"), 0n]) {
      if (!Object.is(coalesce(value), value))
        throw new Error("non-nullish value must be preserved");
    }
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, NullishCoalescingEvaluationOrder) {
  std::string src = R"(
    let reads = 0;
    let calls = 0;
    let current;
    const object = { get value() { reads++; return current; } };
    function fallback() { calls++; return 3; }
    for (const value of [null, undefined, 0, false, "", {}]) {
      current = value;
      reads = calls = 0;
      const result = object.value ?? fallback();
      const nullish = value === null || value === undefined;
      if (reads !== 1 || calls !== (nullish ? 1 : 0) ||
          !Object.is(result, nullish ? 3 : value))
        throw new Error("incorrect evaluation order or short circuit");
    }

    const sentinel = {};
    function poison() { throw sentinel; }
    for (const value of [null, undefined]) {
      let caught = false;
      calls = 0;
      try { value ?? poison() ?? fallback(); }
      catch (error) { caught = error === sentinel; }
      if (!caught || calls !== 0)
        throw new Error("RHS exception must stop the chain");
    }
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, OptionalChainKeepsReferenceForDeleteAndCall) {
  std::string src = R"js(
    function check(condition, message) {
      if (!condition) throw new Error(message);
    }

    let getterCalls = 0;
    const o = {
      get p() { getterCalls++; return 1; },
      a: 1, b: { c: 2, d: 3 }, e: 4, f: 5,
    };
    check(delete o?.p === true && !("p" in o), "delete o?.p");
    check(getterCalls === 0, "delete must not read the property");
    check(delete o?.["a"] === true && !("a" in o), "delete o?.[k]");
    check(delete o?.b.c === true && !("c" in o.b), "delete o?.b.c");
    check(delete o?.b["d"] === true && !("d" in o.b), "delete o?.b[k]");
    check(delete (o?.e) === true && !("e" in o), "delete (o?.e)");
    check(delete o.b?.missing === true, "delete of a missing property");

    // A short-circuited chain deletes nothing and yields true.
    let keyEvaluated = false;
    const key = () => { keyEvaluated = true; return "f"; };
    for (const base of [null, undefined]) {
      check(delete base?.f === true, "delete base?.f");
      check(delete base?.[key()] === true, "delete base?.[k]");
      check(delete base?.f.g === true, "delete base?.f.g");
      check(delete base?.f[key()] === true, "delete base?.f[k]");
    }
    check(!keyEvaluated, "short circuit must skip the key expression");
    check(o.f === 5, "short circuit must not delete");

    (function () {
      "use strict";
      const frozen = Object.freeze({ x: 1, y: 2 });
      let threw = 0;
      try { delete frozen?.x; } catch (e) { threw += e instanceof TypeError; }
      try { delete frozen?.["y"]; } catch (e) { threw += e instanceof TypeError; }
      check(threw === 2, "strict delete of a non-configurable property");
    })();

    // A parenthesized optional chain still passes its base as `this`.
    const receiver = {
      method() { return this; },
      tag(strings) { return this; },
      ctor: function () {},
    };
    check((receiver?.method)() === receiver, "(a?.b)()");
    check((receiver?.["method"])() === receiver, "(a?.[k])()");
    check((receiver?.tag)`x` === receiver, "(a?.b)`x`");
    check(receiver?.method() === receiver, "a?.b()");
    check(receiver?.["method"]() === receiver, "a?.[k]()");
    check(receiver.method?.() === receiver, "a.b?.()");
    const none = null;
    check(none?.method() === undefined, "null?.b()");
    let threw = false;
    try { (none?.method)(); } catch (e) { threw = e instanceof TypeError; }
    check(threw, "(null?.b)() must throw");
    threw = false;
    try { (none?.["method"])(); } catch (e) { threw = e instanceof TypeError; }
    check(threw, "(null?.[k])() must throw");

    // The chain result is still an ordinary value everywhere else.
    check(receiver?.method === receiver.method, "a?.b value");
    check(typeof none?.method === "undefined", "typeof null?.b");
    check(new (receiver?.ctor)() instanceof receiver.ctor, "new (a?.b)()");
    for (const code of ["o?.e = 1", "o?.e++", "[o?.e] = [1]"]) {
      threw = false;
      try { new Function("o", code); } catch (e) { threw = e instanceof SyntaxError; }
      check(threw, code + " must be a syntax error");
    }
  )js";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ForAwaitOverSyncIterableAwaitsValues) {
  std::string src = R"js(
    var forAwaitLog = [];
    var forAwaitFailure;
    var forAwaitFinished = false;
    (async () => {
      function* gen() { yield Promise.resolve(1); yield 2; }
      for await (const v of gen()) forAwaitLog.push(v);
      for await (const v of [Promise.resolve(3), 4]) forAwaitLog.push(v);
      for await (const v of [{ then(resolve) { resolve(5); } }])
        forAwaitLog.push(v);
      async function* delegate() { yield* [Promise.resolve(6)]; }
      for await (const v of delegate()) forAwaitLog.push(v);
      try {
        for await (const v of [Promise.reject(new Error("rejected"))])
          forAwaitLog.push("unreachable");
      } catch (e) {
        forAwaitLog.push(e.message);
      }

      // The async-from-sync iterator settles with the awaited value.
      const iter = (async function* () {
        yield* [Promise.resolve(7)];
      })();
      const first = await iter.next();
      forAwaitLog.push(first.value, first.done);
      forAwaitLog.push((await iter.next()).done);
    })().then(() => { forAwaitFinished = true; },
              error => { forAwaitFailure = error; });
  )js";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  LEPUSContext* job_ctx;
  int result;
  while ((result = LEPUS_ExecutePendingJob(rt_, &job_ctx)) > 0) {
    LEPUS_RunGC(rt_);
  }
  ASSERT_EQ(result, 0);
  std::string verify = R"js(
    if (forAwaitFailure !== undefined) throw forAwaitFailure;
    if (!forAwaitFinished) throw new Error("for await did not finish");
    const expected = [1, 2, 3, 4, 5, 6, "rejected", 7, false, true];
    if (JSON.stringify(forAwaitLog) !== JSON.stringify(expected))
      throw new Error("unexpected values: " + JSON.stringify(forAwaitLog));
  )js";
  ret = LEPUS_Eval(ctx_, verify.c_str(), verify.size(), "verify.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, AsyncGeneratorDrainsQueuedRequests) {
  std::string src = R"js(
    var drainResults = {};
    function track(name, promises) {
      const log = drainResults[name] = [];
      for (const promise of promises) {
        promise.then(r => log.push(`${r.value}:${r.done}`),
                     e => log.push(`throw ${e}`));
      }
    }
    async function* empty() {}
    async function* awaits() { await 0; }

    // Requests queued behind a return() that awaits its argument.
    let g = empty();
    track("return", [g.return(Promise.resolve(1)), g.next(), g.return(2),
                     g.throw("a"), g.next()]);
    g = empty();
    track("rejected return", [g.return(Promise.reject("b")), g.next()]);
    // Several requests left when the generator function completes.
    g = awaits();
    track("next", [g.next(), g.next(), g.next()]);
    g = awaits();
    track("throw", [g.next(), g.throw("c"), g.throw("d"), g.next()]);
    g = awaits();
    track("mixed", [g.next(), g.return(3), g.return(4), g.next()]);
  )js";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  LEPUSContext* job_ctx;
  int result;
  while ((result = LEPUS_ExecutePendingJob(rt_, &job_ctx)) > 0) {
    LEPUS_RunGC(rt_);
  }
  ASSERT_EQ(result, 0);
  std::string verify = R"js(
    const expectedDrain = {
      "return": ["1:true", "undefined:true", "2:true", "throw a",
                 "undefined:true"],
      "rejected return": ["throw b", "undefined:true"],
      "next": ["undefined:true", "undefined:true", "undefined:true"],
      "throw": ["undefined:true", "throw c", "throw d", "undefined:true"],
      "mixed": ["undefined:true", "3:true", "4:true", "undefined:true"],
    };
    const actual = JSON.stringify(drainResults);
    if (actual !== JSON.stringify(expectedDrain)) throw new Error(actual);
  )js";
  ret = LEPUS_Eval(ctx_, verify.c_str(), verify.size(), "verify.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, WStringTest) {
  const char* buf = "testWstring";
  uint16_t* wbuf = (uint16_t*)malloc(24);
  for (int i = 0; i < 12; ++i) {
    wbuf[i] = buf[i];
  }
  LEPUSValue wstr = LEPUS_NewWString(ctx_, wbuf, 12);
  HandleScope func_scope(ctx_, &wstr, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue str = LEPUS_NewString(ctx_, buf);
  func_scope.PushHandle(&str, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue str1 = LEPUS_ToWString(ctx_, str);
  func_scope.PushHandle(&str1, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue str2 = LEPUS_ToWString(ctx_, wstr);
  func_scope.PushHandle(&str2, HANDLE_TYPE_LEPUS_VALUE);
  const char* str1_s = LEPUS_ToCString(ctx_, str1);
  func_scope.PushHandle(&str1_s, HANDLE_TYPE_CSTRING);
  const char* str2_s = LEPUS_ToCString(ctx_, str2);
  ASSERT_TRUE(!strcmp(str1_s, str2_s));
  if (!ctx_->rt->gc_enable) LEPUS_FreeCString(ctx_, str1_s);
  if (!ctx_->rt->gc_enable) LEPUS_FreeCString(ctx_, str2_s);
  const uint16_t* tmp = LEPUS_GetStringChars(ctx_, str1);
  for (int i = 0; i < 11; ++i) {
    ASSERT_TRUE(tmp[i] == buf[i]);
  }
  ASSERT_TRUE(LEPUS_GetStringLength(ctx_, str2) == 12);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, wstr);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, str);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, str1);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, str2);

  free(wbuf);
}

TEST_F(CommonQjsTest, WStringRejection) {
  const char* filename = TEST_CASE_DIR "common_test/wchar_rejection.js";
  LEPUSValue val;
  bool res = js_run(ctx_, filename, val);
  if (res) {
    std::string result = "";
    if (LEPUS_IsException(val)) {
      result += js_get_exception_string(ctx_);
    }
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);

    lepus_std_loop(ctx_);
    result += js_dump_unhandled_rejection(ctx_);
    std::string excepted = R"(Error: 测试©å˙ç˙√π˜∂
    at <eval> ()" TEST_CASE_DIR R"(common_test/wchar_rejection.js:4:30))";
    ASSERT_TRUE(result.find(excepted) != std::wstring::npos);
  } else {
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);
    ASSERT_TRUE(false);
  }
}

TEST_F(CommonQjsTest, ShortStringCachePreservesWideStringBufferContents) {
  std::string src = R"(
    "\u0130".toUpperCase() === "\u0130" &&
    String.fromCodePoint(0x3037, 0x30FB) === "\u3037\u30FB";
  )";

  LEPUSValue ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                              LEPUS_EVAL_TYPE_GLOBAL);

  ASSERT_FALSE(LEPUS_IsException(ret));
  EXPECT_TRUE(LEPUS_ToBool(ctx_, ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

// Long valid UTF-8 is counted and then decoded in place, other long input is
// copied; both must decode like short UTF-8.
TEST_F(CommonQjsTest, LongUtf8DecodesLikeShortUtf8) {
  const std::string valid = "a\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80z";
  const std::string invalid = valid + "\xFF\x80z\xE4\xB8z\xED\xA0\x80z";
  // 6 UTF-16 units per valid chunk, so the result passes the in-place minimum.
  const int chunks = 16384;
  for (const std::string& chunk : {valid, invalid}) {
    std::string text;
    for (int i = 0; i < chunks; i++) text += chunk;
    LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
    HandleScope func_scope(ctx_, &global, HANDLE_TYPE_LEPUS_VALUE);
    LEPUSValue small = LEPUS_NewStringLen(ctx_, chunk.data(), chunk.size());
    func_scope.PushHandle(&small, HANDLE_TYPE_LEPUS_VALUE);
    LEPUSValue big = LEPUS_NewStringLen(ctx_, text.data(), text.size());
    func_scope.PushHandle(&big, HANDLE_TYPE_LEPUS_VALUE);
    LEPUS_SetPropertyStr(ctx_, global, "small", small);
    LEPUS_SetPropertyStr(ctx_, global, "big", big);
    // Compare slice by slice: repeat() would also build the expected string in
    // place.
    std::string src =
        "(() => {"
        "  if (big.length !== small.length * " +
        std::to_string(chunks) +
        ") return false;"
        "  for (let i = 0; i < big.length; i += small.length)"
        "    if (big.slice(i, i + small.length) !== small)"
        "      return false;"
        "  return true;"
        "})()";
    LEPUSValue ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                                LEPUS_EVAL_TYPE_GLOBAL);

    ASSERT_FALSE(LEPUS_IsException(ret));
    EXPECT_TRUE(LEPUS_ToBool(ctx_, ret)) << chunk.size();
    if (!ctx_->rt->gc_enable) {
      LEPUS_FreeValue(ctx_, ret);
      LEPUS_FreeValue(ctx_, global);
    }
  }
}

// A closure that stores a fresh object into a captured variable and returns
// while concurrent marking runs owns no var refs in its own frame. The
// captured variable must still be re-barriered on return, otherwise the
// object is swept while the closure keeps referencing it.
TEST_F(CommonQjsTest, ClosureVarWriteSurvivesConcurrentMarking) {
  std::string src = R"(
    function makeCell() {
      var v = null;
      return { set: function (x) { v = x; }, get: function () { return v; } };
    }
    var cells = [];
    for (var i = 0; i < 300; i++) cells.push(makeCell());
    var ok = true;
    for (var r = 0; r < 3000 && ok; r++) {
      for (var i = 0; i < cells.length; i++)
        cells[i].set({n: r, payload: [r, 'p' + r], nested: {r: r}});
      var junk = [];
      for (var k = 0; k < 50; k++) junk.push({k: k, s: 'j' + k});
      for (var i = 0; i < cells.length; i += 7) {
        var got = cells[i].get();
        if (got.n !== r || got.payload[0] !== r || got.nested.r !== r)
          ok = false;
      }
    }
    ok;
  )";

  LEPUSValue ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                              LEPUS_EVAL_TYPE_GLOBAL);

  ASSERT_FALSE(LEPUS_IsException(ret));
  EXPECT_TRUE(LEPUS_ToBool(ctx_, ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, DISABLED_libcTest) {
  const char* str =
      "import * as std from 'std';\n"
      "import * as os from 'os';\n"
      "globalThis.std = std;\n"
      "globalThis.os = os;\n";
  lepus_init_module_os(ctx_, "os");
  LEPUSValue init_compile =
      LEPUS_Eval(ctx_, str, strlen(str), "<input>",
                 LEPUS_EVAL_TYPE_MODULE | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(init_compile));
  LEPUSValue global_object = LEPUS_GetGlobalObject(ctx_);
  LEPUSValue init_run = LEPUS_EvalFunction(ctx_, init_compile, global_object);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, global_object);
  ASSERT_FALSE(LEPUS_IsException(init_run));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, init_run);

  std::string hello_world = "Hello World";
  std::string test_val = "globalThis.std.printf('" + hello_world + "');";
  LEPUSValue result =
      LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  int32_t len;
  int to_int_32;
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }
  ASSERT_EQ(hello_world.length(), len);

  test_val =
      R"(globalThis.std.printf("%.f %3d %c%% %*s end\n",3.2,1024,'s',10,"test");)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(globalThis.std.loadScript(")" TEST_CASE_DIR
             R"(unit_test/async_stack_trace_test.js");)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(globalThis.std.evalScript("console.log('testeval');");)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(globalThis.std.loadScript(")" TEST_CASE_DIR
             R"(unit_test/json_parse.js");)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);

  // test_val = R"(globalThis.std.exit(0);)";
  // result =
  //     LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  // if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
  //   lepus_std_dump_error(ctx_);
  //   ASSERT_EQ(1, LEPUS_ToInt32(ctx_, &len, result));
  // }

  test_val = R"(console.log(globalThis.std.getenv("PATH"));)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(globalThis.std.gc();)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(std.puts(new globalThis.std.Error(1).toString());)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(file=std.open(")" TEST_CASE_DIR R"(unit_test/demo_test.js","r");
                file.getline();
                buf=file.getline();
                file.flush();
                file.close();
                eval(buf);)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(file=os.open(")" TEST_CASE_DIR R"(unit_test/demo_test.js","r");
                buf= new ArrayBuffer(100);
                len=os.read(file,buf,0,100);)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val =
      R"(os.signal(os.SIGABRT,()=>{console.log("sigabrt");});
                )";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(file=std.open(")" TEST_CASE_DIR R"(unit_test/demo_test.js","r");
                buf=file.readAsString();
                file.close();
                eval(buf);)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(file=std.tmpfile();
             file.puts("console.log(1);");
             file.seek(0);
             buf=file.getline();
             eval(buf);
             Assert(file.tell()==15);)";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(0, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(console.log(std.urlGet("127.0.0.1").toString()))";
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if ((to_int_32 = LEPUS_ToInt32(ctx_, &len, result)) != 0) {
    lepus_std_dump_error(ctx_);
    ASSERT_EQ(-1, LEPUS_ToInt32(ctx_, &len, result));
  }

  test_val = R"(os.setTimeout(
    ()=>{console.log("timeout for 2sec");},2000);)";
  time_t clk = time(NULL);
  result = LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, result);
  lepus_std_loop(ctx_);
  ASSERT_EQ(true, (time(NULL) - clk) > 1);

  test_val = R"(handler=os.setTimeout(
    ()=>{console.log("timeout for 2sec");},2000);
  os.clearTimeout(handler);)";
  clk = time(NULL);
  LEPUS_Eval(ctx_, test_val.c_str(), test_val.length(), "test", 0);
  lepus_std_loop(ctx_);
  ASSERT_EQ(true, (time(NULL) - clk) < 1);
}

TEST_F(CommonQjsTest, LocalVariablesTest) {
  const char* filename = TEST_CASE_DIR "unit_test/local_variables.js";
  LEPUSValue val;
  bool res = js_run(ctx_, filename, val);
  if (res) {
    std::string result = "";
    if (LEPUS_IsException(val)) {
      result += js_get_exception_string(ctx_);
    }
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);

    lepus_std_loop(ctx_);
    result += js_dump_unhandled_rejection(ctx_);
    ASSERT_TRUE(result == "InternalError: too many local variables\n");
  } else {
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);
    ASSERT_TRUE(false);
  }
}

TEST_F(CommonQjsTest, TypeArraySetValue) {
  std::string src = R"(
   "use strict"
    let obj = new Uint8Array(10);
    obj[11] = 100;
  )";

  LEPUSValue ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  ASSERT_TRUE(!LEPUS_IsException(ret));

  src = R"(
    obj.set([1, 2, 3, 4], 10);
  )";
  ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  ASSERT_TRUE(LEPUS_IsException(ret));
}

static LEPUSValue StructuredClone(LEPUSContext* ctx, LEPUSValue this_obj,
                                  int32_t argc, LEPUSValue* argv) {
  assert(argc >= 1);
  return LEPUS_DeepCopy(ctx, argv[0]);
}

static void JS_AddStructuredClone(LEPUSContext* ctx) {
  LEPUSValue structuredClone =
      LEPUS_NewCFunction(ctx, StructuredClone, "structuredClone", 1);
  JSAtom prop = LEPUS_NewAtom(ctx, "structuredClone");
  LEPUS_SetGlobalVar(ctx, prop, structuredClone, 0);
  if (!ctx->rt->gc_enable) LEPUS_FreeAtom(ctx, prop);
}

TEST_F(CommonQjsTest, StructuredClone) {
  JS_AddStructuredClone(ctx_);
  const std::string_view filename =
      TEST_CASE_DIR "structuredClone/structuredClone.js";

  LEPUSValue val;
  bool res = js_run(ctx_, filename.data(), val);
  ASSERT_TRUE(res);
  ASSERT_TRUE(!LEPUS_IsException(val));
}

TEST_F(CommonQjsTest, MapIteratorAfterTableRebuild) {
  const char* filename = TEST_CASE_DIR "unit_test/map_iterator_rebuild.js";
  LEPUSValue val;
  ASSERT_TRUE(js_run(ctx_, filename, val));
  if (LEPUS_IsException(val)) {
    ADD_FAILURE() << js_get_exception_string(ctx_);
  }
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);
}

TEST_F(CommonQjsTest, MapAndSetForEachSurviveGCOnTableRebuild) {
  auto collect = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "collect", collect),
            0);
  const char* source = R"(
    for (const isSet of [false, true]) {
      for (const mode of ['clear', 'grow', 'shrink']) {
        const collection = isSet ? new Set() : new Map();
        const add = key => isSet ? collection.add(key) : collection.set(key, key);
        const initialSize = mode === 'shrink' ? 256 : 3;
        for (let i = 0; i < initialSize; ++i) add(i);
        const visited = [];
        collection.forEach((value, key) => {
          if (value !== key) throw new Error('unexpected value');
          visited.push(key);
          if (visited.length > 300) throw new Error('revisited entries');
          if (key !== 0) return;
          if (mode === 'shrink') {
            for (let i = 1; i < 240; ++i) collection.delete(i);
          } else {
            if (mode === 'clear') collection.clear();
            const start = mode === 'clear' ? 100 : 3;
            for (let i = start; i < 200; ++i) add(i);
          }
          collect();
          // Reuse reclaimed storage before forEach resumes its saved cursor.
          const garbage = [];
          for (let i = 0; i < 10000; ++i) garbage.push({x: i, y: 'x' + i});
          collect();
        });
        const expected = mode === 'clear' ? [0] : [];
        collection.forEach((value, key) => expected.push(key));
        if (visited.join(',') !== expected.join(',')) {
          throw new Error(mode + ': ' + visited.join(','));
        }
      }
    }
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "map-foreach-gc.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

// rqsort() moves the sort slots, which must stay rooted while the comparator,
// toString() and element getters run garbage collections.
TEST_F(CommonQjsTest, ArraySortKeepsSlotsAliveAcrossGC) {
  auto collect = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "collect", collect),
            0);
  const char* source = R"(
    const n = 600;
    const objects = [];
    for (let i = 0; i < n; ++i) objects.push({id: (i * 7919) % n, tag: 'o' + i});
    let calls = 0;
    objects.sort((a, b) => {
      if (calls++ % 50 === 0) {
        collect();
        const garbage = [];
        for (let i = 0; i < 2000; ++i) garbage.push({x: i, y: 'g' + i});
      }
      return a.id - b.id;
    });
    for (let i = 0; i < n; ++i) {
      if (objects[i].id !== i) throw new Error('comparator order at ' + i);
    }

    let conversions = 0;
    const boxed = [];
    for (let i = 0; i < 300; ++i) {
      boxed.push({v: i, toString() {
        if (conversions++ % 40 === 0) collect();
        return 'k' + (1000 + this.v);
      }});
    }
    boxed.sort();
    for (let i = 0; i < 300; ++i) {
      if (boxed[i].v !== i) throw new Error('string order at ' + i);
    }

    const arrayLike = {length: 120};
    for (let i = 0; i < 120; ++i) {
      if (i % 5 === 0) continue;
      Object.defineProperty(arrayLike, i, {
        get() { collect(); return {key: 120 - i}; },
        set(value) {
          Object.defineProperty(arrayLike, i, {value, writable: true,
                                               enumerable: true,
                                               configurable: true});
        },
        configurable: true,
        enumerable: true,
      });
    }
    Array.prototype.sort.call(arrayLike, (a, b) => a.key - b.key);
    for (let i = 1; i < 96; ++i) {
      if (arrayLike[i - 1].key > arrayLike[i].key) {
        throw new Error('getter order at ' + i);
      }
    }
    for (let i = 96; i < 120; ++i) {
      if (i in arrayLike) throw new Error('hole at ' + i);
    }
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "array-sort-gc.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

extern LEPUSValue js_dtoa(LEPUSContext* ctx, double d, int radix, int n_digits,
                          int flags);

static LEPUSValue Assert(LEPUSContext* ctx, LEPUSValue thisobj, int32_t argc,
                         LEPUSValue* argv) {
  if (LEPUS_ToBool(ctx, argv[0])) {
    return LEPUS_UNDEFINED;
  }
  assert(false);
  return LEPUS_EXCEPTION;
}

static void RegisterAssert(LEPUSContext* ctx) {
  LEPUSValue func = LEPUS_NewCFunction(ctx, Assert, "Assert", 1);
  LEPUSValue global_obj = LEPUS_GetGlobalObject(ctx);

  LEPUS_SetPropertyStr(ctx, global_obj, "Assert", func);
  if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, global_obj);
}

TEST_F(CommonQjsTest, js_dtoa) {
  std::string src = R"(

    function f(x, f) {
        return x.toExponential(f);
    }

    class TestCase {
        constructor(input, digit, expected) {
            this.input = input;
            this.digit = digit;
            this.expected = expected;
        }
    };

    let testcases = [
        new TestCase(123456, 2, "1.23e+5"),
        new TestCase(123456, undefined, "1.23456e+5"),
    ];

    for (let i = 0; i < testcases.length; ++i) {
        Assert(f(testcases[i].input, testcases[i].digit) == testcases[i].expected);
    }


  )";
  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, js_dtoa_pow2_shortest) {
  std::string src = R"(
    const cases = [
      [-24, "5.960464477539063e-8"],
      [-44, "5.684341886080802e-14"],
      [-569, "5.17526350329881e-172"],
      [-645, "6.84940421565126e-195"],
      [-778, "6.290184345309701e-235"],
      [-791, "7.678447687145631e-239"],
      [-1017, "7.120236347223045e-307"],
      [-1022, "2.2250738585072014e-308"],
      [-1074, "5e-324"],
    ];
    for (const [e, expected] of cases) {
      const v = 2 ** e;
      Assert(String(v) === expected);
      Assert(String(-v) === "-" + expected);
      Assert(v.toExponential() === expected);
      Assert(Number(expected) === v);
    }
  )";
  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, js_move_array_buffer) {
  std::string src = R"(
    let buffer = new ArrayBuffer(1024);
    let typedarray = new Uint32Array(buffer);
    for (let i = 0; i < 1024 / 4; i++) {
      typedarray[i] = i;
    }
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js", 0);
  ASSERT_FALSE(LEPUS_IsException(ret));

  JSAtom prop = LEPUS_NewAtom(ctx_, "buffer");
  auto buffer = LEPUS_GetGlobalVar(ctx_, prop, 0);
  if (!ctx_->rt->gc_enable) LEPUS_FreeAtom(ctx_, prop);
  size_t size = 0;
  uint8_t* buffer_data = LEPUS_MoveArrayBuffer(ctx_, &size, buffer);

  ASSERT_TRUE(size == 1024);
  ASSERT_TRUE(buffer_data);

  auto* data_32 = reinterpret_cast<int32_t*>(buffer_data);

  for (uint32_t i = 0; i < size / sizeof(uint32_t); ++i) {
    ASSERT_EQ(data_32[i], i);
  }

  prop = LEPUS_NewAtom(ctx_, "typedarray");
  auto typedarray = LEPUS_GetGlobalVar(ctx_, prop, 0);
  if (!ctx_->rt->gc_enable) LEPUS_FreeAtom(ctx_, prop);

  ASSERT_TRUE(typed_array_is_detached(ctx_, LEPUS_VALUE_GET_OBJ(typedarray)));

  ASSERT_EQ(LEPUS_GetArrayBuffer(ctx_, &size, buffer), nullptr);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, buffer);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, typedarray);

  src = R"(
      buffer = undefined;
      typearray = undefined;
    )";

  ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js", 0);

  for (uint32_t i = 0; i < size / sizeof(uint32_t); ++i) {
    ASSERT_EQ(data_32[i], i);

    data_32[i] = 2 * i;
    ASSERT_EQ(data_32[i], 2 * i);
  }
  if (!ctx_->rt->gc_enable) lepus_free_rt(rt_, data_32);
}

TEST_F(CommonQjsTest, Regexp$Test) {
  std::string src = R"(
    var re = /(\w+)\s(\w+)/;
    var str = 'John Smith';
    str.replace(re, '$2, $1'); // "Smith, John"
    Assert(RegExp.$1 == 'John'); // "John"
    Assert(RegExp.$2 == 'Smith'); // "Smith"

    Assert(RegExp['$&'] == 'John Smith')

    // Match "quick brown" followed by "jumps", ignoring characters in between
    // Remember "brown" and "jumps"
    // Ignore case
    re = /quick\s(?<color>brown)/gi;
    const result = re.exec('The Quick Brown Fox Jumps Over The Lazy Dog');
    // Assert(result)
    Assert(RegExp['$&'] == 'Quick Brown')
    Assert(RegExp.$1 == 'Brown')
    Assert(RegExp.$2 == '')
    Assert(RegExp.$3 == "")
    Assert(RegExp.$4 === '')
    Assert(RegExp.$5 == '')
    Assert(RegExp.$6 == '')
    Assert(RegExp.$9 == '')


    re = /([abc]hi)/g;
    str = 'chi there bhi';

    Assert(re.exec(str) != null);
    Assert(RegExp['$&'] == 'chi');     // "hi"re = /hi/g;
    Assert(RegExp.$1 == 'chi')
    Assert(re.exec(str) != null);
    Assert(RegExp['$&'] == 'bhi');     // "hi"re = /hi/g;
    Assert(RegExp.$1 == 'bhi')

    re = /[abc]hi/g;

    re.exec(str)
    Assert(RegExp["$&"] == 'chi')
    Assert(RegExp.$1 == '')
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js", 0);
  ASSERT_TRUE(!LEPUS_IsException(ret));

  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ArrayPrototypeUnshift) {
  std::string src = R"(
    var foo = function (v) {
      for (let r = 0; r < 10000; r++) {
          v.unshift(1);
      }
    };
    var t = [];
    var res = foo(t);
    Assert(t.length == 10000);
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);

  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, UnConsistentStackSize) {
  std::string src = R"(
    function* f() {
        try {
          this.foo = yield 123;
            console.log(this.foo)
        } finally {
            console.log(1);
        }
    };


    var gen_obj=f();
    console.log(gen_obj.next(5).value);
    console.log(gen_obj.next(5));
    console.log(gen_obj.next());
    console.log(gen_obj.next());
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, YieldInForOfHeadDoesNotUnderflowStack) {
  std::string src = R"(
    function* test() {
      let t = new Map();
      for (let [key, value] of Object.entries(yield t)) {
      }
      return t;
    }

    const iter = test();
    const first = iter.next();
    Assert(first.done === false);
    Assert(first.value.size === 0);

    const second = iter.next({ foo: 1, bar: 2 });
    Assert(second.done === true);
    Assert(second.value.size === 0);
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, YieldInForHeadUnderTryDoesNotUnderflowStack) {
  std::string src = R"(
    let log = [];

    // Runs to completion, then checks return() while suspended in the head.
    function check(makeGen, expected) {
      log = [];
      let iter = makeGen();
      Assert(iter.next().value === 1);
      Assert(iter.next().done === true);
      Assert(log.join() === expected);

      log = [];
      iter = makeGen();
      Assert(iter.next().value === 1);
      const result = iter.return(5);
      Assert(result.done === true);
      Assert(result.value === 5);
      return log.join();
    }

    Assert(check(function* () {
      try {
        for (const x of (yield 1, ["a"])) log.push(x);
      } catch (e) {
        log.push("catch");
      }
    }, "a") === "");

    Assert(check(function* () {
      try {
        for (const k in (yield 1, { a: 1 })) log.push(k);
      } catch (e) {
        log.push("catch");
      }
    }, "a") === "");

    Assert(check(function* () {
      try {
        for (var k = yield 1 in { a: 1 }) log.push(k);
      } catch (e) {
        log.push("catch");
      }
    }, "a") === "");

    Assert(check(function* () {
      try {
        for (const x of (yield 1, ["a"])) log.push(x);
      } finally {
        log.push("finally");
      }
    }, "a,finally") === "finally");

    Assert(check(function* () {
      try {
        for (const k in (yield 1, { a: 1 })) log.push(k);
      } finally {
        log.push("finally");
      }
    }, "a,finally") === "finally");

    // The yield is nested in a call with operands already on the stack.
    Assert(check(function* () {
      const pair = (a, b) => [a, b];
      try {
        for (const x of pair("a", yield 1)) log.push(x === undefined);
      } catch (e) {
        log.push("catch");
      }
    }, "false,true") === "");

    // A loop outside the try has to be closed once, after the try is left.
    function outer() {
      return {
        [Symbol.iterator]() { return this; },
        next() { return { value: 0, done: log.length !== 0 }; },
        return() { log.push("close"); return {}; },
      };
    }

    Assert(check(function* () {
      for (const y of outer()) {
        try {
          for (const x of (yield 1, ["a"])) log.push(x);
        } catch (e) {
          log.push("catch");
        }
      }
    }, "a") === "close");

    Assert(check(function* () {
      for (const y of outer()) {
        try {
          for (const x of (yield 1, ["a"])) log.push(x);
        } finally {
          log.push("finally");
        }
      }
    }, "a,finally") === "finally,close");

    // yield* and async generators emit their own returns.
    function* inner() { yield 1; return ["a"]; }
    Assert(check(function* () {
      try {
        for (const x of yield* inner()) log.push(x);
      } catch (e) {
        log.push("catch");
      }
    }, "a") === "");

    async function* asyncFor() {
      try {
        for await (const x of (yield 1, ["a"])) log.push(x);
      } catch (e) {
        log.push("catch");
      }
    }
    async function* asyncForIn() {
      try {
        for (const k in (yield 1, { a: 1 })) log.push(k);
      } finally {
        log.push("finally");
      }
    }
    Assert(typeof asyncFor === "function");
    Assert(typeof asyncForIn === "function");
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, PrivateSetterAssignmentKeepsStackBalanced) {
  std::string src = R"(
    class A {
      #v = 0;
      static #sv = 0;
      set #x(value) { this.#v = value; return "setter result"; }
      get #y() { return this.#v; }
      set #y(value) { this.#v = value; }
      static set #s(value) { A.#sv = value; return "setter result"; }

      // In statement position the setter result must not stay on the stack.
      inLoop(n) {
        for (let i = 0; i < n; i++) this.#x = i;
        return this.#v;
      }
      inFinally(v) {
        try {
        } finally {
          this.#x = v;
          this.#x = v + 1;
        }
        return this.#v;
      }
      inFinallyAfterReturn(v) {
        try {
          return "try";
        } finally {
          this.#x = v;
        }
      }
      inFinallyAfterThrow(v) {
        try {
          throw "thrown";
        } finally {
          this.#x = v;
        }
      }
      inFinallyOfLoop(n) {
        let count = 0;
        for (let i = 0; i < n; i++) {
          try {
            if (i & 1) continue;
          } finally {
            this.#x = i;
            count++;
          }
        }
        return count;
      }
      *inGeneratorFinally(v) {
        try {
          yield 1;
          yield 2;
        } finally {
          this.#x = v;
        }
      }

      // The assignment expression yields the assigned value.
      value(v) { return (this.#x = v); }
      chained(v) { return (this.#x = this.#y = v); }
      compound() {
        this.#y = 1;
        const a = (this.#y += 2);
        const b = this.#y++;
        const c = ++this.#y;
        return [a, b, c, this.#v].join();
      }
      destructured() {
        [this.#x] = [7];
        const first = this.#v;
        ({ k: this.#x } = { k: 8 });
        return first + "," + this.#v;
      }
      get v() { return this.#v; }

      static inFinally(v) {
        try {
        } finally {
          A.#s = v;
        }
        return A.#sv;
      }
      static value(v) { return (A.#s = v); }
    }

    const a = new A();
    Assert(a.inLoop(1000) === 999);
    Assert(a.inFinally(3) === 4);
    Assert(a.inFinallyAfterReturn(5) === "try");
    Assert(a.v === 5);
    let caught;
    try {
      a.inFinallyAfterThrow(6);
    } catch (e) {
      caught = e;
    }
    Assert(caught === "thrown");
    Assert(a.v === 6);
    Assert(a.inFinallyOfLoop(10) === 10);
    Assert(a.v === 9);

    const iter = a.inGeneratorFinally(11);
    Assert(iter.next().value === 1);
    const result = iter.return(12);
    Assert(result.done === true);
    Assert(result.value === 12);
    Assert(a.v === 11);
    let seen = 0;
    for (const x of a.inGeneratorFinally(13)) seen += x;
    Assert(seen === 3);
    Assert(a.v === 13);

    Assert(a.value(14) === 14);
    Assert(a.chained(15) === 15);
    Assert(a.v === 15);
    Assert(a.compound() === "3,3,5,5");
    Assert(a.destructured() === "7,8");

    Assert(A.inFinally(16) === 16);
    Assert(A.value(17) === 17);
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ReturnAtYieldInExpressionRunsFinallyWithExactStack) {
  std::string src = R"(
    const log = [];
    const f = (...a) => a.length;

    // return() at a yield inside an expression: the operands below the yield
    // must be removed before the finally block runs. A leftover operand was
    // taken as the return address of the outer finally block.
    function* breakInFinally() {
      try {
      } finally {
        L: try {
          1000 + (7 + (yield 1));
        } finally {
          break L;
        }
        log.push("afterL");
      }
      log.push("end");
    }
    let iter = breakInFinally();
    Assert(iter.next().value === 1);
    let result = iter.return(2);
    Assert(result.done === true && result.value === undefined);
    Assert(log.join() === "afterL,end");

    // A finally block that throws runs once, and the enclosing catch block
    // receives the exception.
    log.length = 0;
    function* throwInFinally() {
      try {
        try {
          f(1, 2, yield 1);
        } finally {
          log.push("finally");
          throw "boom";
        }
      } catch (e) {
        log.push("caught " + e);
      }
      log.push("after");
    }
    iter = throwInFinally();
    iter.next();
    result = iter.return(3);
    Assert(result.done === true && result.value === undefined);
    Assert(log.join() === "finally,caught boom,after");

    // continue in a finally block cancels the return.
    log.length = 0;
    function* continueInFinally() {
      for (let i = 0; i < 2; i++) {
        try {
          f(i, yield i);
        } finally {
          log.push(i);
          continue;
        }
      }
      return "done";
    }
    iter = continueInFinally();
    iter.next();
    result = iter.return(4);
    Assert(result.done === false && result.value === 1);
    result = iter.return(5);
    Assert(result.done === true && result.value === "done");
    Assert(log.join() === "0,1");

    // Repeated returns in a loop do not grow the stack.
    function* manyReturns() {
      for (let n = 0; n < 1000; n++) {
        L: try {
          1 + (2 + (3 + (yield n)));
        } finally {
          break L;
        }
      }
      return "complete";
    }
    iter = manyReturns();
    iter.next();
    for (let i = 1; i < 1000; i++) Assert(iter.return(0).value === i);
    result = iter.return(0);
    Assert(result.done === true && result.value === "complete");

    // An iterator around the try block is closed once.
    log.length = 0;
    const iterable = {
      [Symbol.iterator]() {
        let i = 0;
        return {
          next() { return { value: i, done: i++ > 2 }; },
          return() { log.push("close"); return {}; },
        };
      },
    };
    function* insideForOf() {
      try {
        for (const x of iterable) {
          try {
            f(x, yield x);
          } finally {
            log.push("finally" + x);
          }
        }
      } finally {
        log.push("outer");
      }
    }
    iter = insideForOf();
    iter.next();
    iter.next();
    result = iter.return(6);
    Assert(result.done === true && result.value === 6);
    Assert(log.join() === "finally0,finally1,close,outer");

    // A for-of loop between the yield and a finally block that continues.
    function* forOfThenContinue() {
      for (let n = 0; n < 2; n++) {
        try {
          for (const x of [1]) f(x, yield n);
        } finally {
          continue;
        }
      }
      return "end";
    }
    iter = forOfThenContinue();
    iter.next();
    result = iter.return(7);
    Assert(result.done === false && result.value === 1);
    result = iter.return(8);
    Assert(result.done === true && result.value === "end");

    // A yield in the default value of an array pattern.
    log.length = 0;
    function* patternDefault() {
      try {
        const [a = f(1, yield 1)] = [undefined];
      } finally {
        log.push("pattern");
      }
    }
    iter = patternDefault();
    iter.next();
    result = iter.return(9);
    Assert(result.done === true && result.value === 9);
    Assert(log.join() === "pattern");

    // A return in a finally block inside a for-of loop.
    log.length = 0;
    function* returnInFinallyInForOf() {
      for (const x of [1, 2]) {
        try {
        } finally {
          if (x === 2) return "r";
        }
        try {
          f(x, yield x);
        } finally {
          log.push("y" + x);
        }
      }
    }
    iter = returnInFinallyInForOf();
    Assert(iter.next().value === 1);
    result = iter.next();
    Assert(result.done === true && result.value === "r");
    Assert(log.join() === "y1");

    // Many operands below the yield: the removal is longer than a short jump
    // over the return path can reach.
    const zeros = Array(125).fill("0").join(",");
    const manyOperands = eval(
        '(function* () { try { f(' + zeros + ', yield 1); } ' +
        'finally { log.push("many"); } })');
    log.length = 0;
    iter = manyOperands();
    Assert(iter.next().value === 1);
    Assert(iter.next().done === true);
    iter = manyOperands();
    iter.next();
    result = iter.return(10);
    Assert(result.done === true && result.value === 10);
    Assert(log.join() === "many,many");

    // A yield in a catch block that has a finally block.
    log.length = 0;
    function* inCatchBlock() {
      try {
        throw "e";
      } catch (e) {
        f(e, yield 1);
      } finally {
        log.push("finally");
      }
    }
    iter = inCatchBlock();
    iter.next();
    result = iter.return(11);
    Assert(result.done === true && result.value === 11);
    Assert(log.join() === "finally");

    // yield* in an expression.
    log.length = 0;
    function* inner() {
      try {
        yield 1;
      } finally {
        log.push("inner");
      }
    }
    function* delegating() {
      try {
        f(1, yield* inner());
      } finally {
        log.push("outer");
      }
    }
    iter = delegating();
    iter.next();
    result = iter.return(12);
    Assert(result.done === true && result.value === 12);
    Assert(log.join() === "inner,outer");

    // Async generators, with yield and yield*.
    log.length = 0;
    async function* asyncYield() {
      try {
        f(1, await 2, yield 1);
      } finally {
        log.push("async");
      }
    }
    async function* asyncInner() {
      try {
        yield 1;
      } finally {
        log.push("asyncInner");
      }
    }
    async function* asyncDelegating() {
      try {
        f(1, yield* asyncInner());
      } finally {
        log.push("asyncOuter");
      }
    }
    const asyncResults = [];
    for (const gen of [asyncYield, asyncDelegating]) {
      const it = gen();
      it.next()
          .then(() => it.return(13))
          .then((r) => asyncResults.push(r));
    }
    drainJobs();
    Assert(asyncResults.length === 2);
    Assert(asyncResults.every((r) => r.done === true && r.value === 13));
    Assert(log.join() === "async,asyncInner,asyncOuter");
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FinallyLoopReachedAtDifferentStackDepths) {
  std::string src = R"(
    const log = [];
    const pair = (a, b) => [a, b];

    // Leaves through return() at each yield and by running to completion.
    function check(makeGen, yields, expected) {
      for (let stop = 1; stop <= yields; stop++) {
        log.length = 0;
        const iter = makeGen();
        for (let i = 0; i < stop; i++) Assert(iter.next().done === false);
        const result = iter.return(5);
        Assert(result.done === true);
        Assert(result.value === 5);
        Assert(log.join() === expected);
      }

      log.length = 0;
      const iter = makeGen();
      while (!iter.next().done) {}
      Assert(log.join() === expected);
    }

    // The later yield has more operands below it than the earlier one.
    check(function* () {
      try {
        yield 1;
        pair(1, yield 2);
      } finally {
        for (let i = 0; i < 2; i++) log.push(i);
      }
    }, 2, "0,1");

    check(function* () {
      try {
        yield 1;
        pair(1, yield 2);
      } finally {
        for (const x of [0, 1]) log.push(x);
      }
    }, 2, "0,1");

    check(function* () {
      try {
        yield 1;
        pair(1, yield 2);
      } finally {
        let i = 0;
        while (i < 2) log.push(i++);
      }
    }, 2, "0,1");

    check(function* () {
      try {
        pair(1, yield 1);
        pair(1, pair(2, pair(3, yield 2)));
      } finally {
        for (const x of [0, 1]) for (const y of [x]) log.push(y);
      }
    }, 2, "0,1");

    // The same depths in the opposite order.
    check(function* () {
      try {
        pair(1, pair(2, pair(3, yield 1)));
        yield 2;
      } finally {
        for (const x of [0, 1]) for (const y of [x]) log.push(y);
      }
    }, 2, "0,1");

    // A yield in a loop head leaves the stack shallower than a later operand.
    check(function* () {
      try {
        for (const x of (yield 1, [])) {}
        pair(1, pair(2, yield 2));
      } finally {
        for (let i = 0; i < 2; i++) log.push(i);
      }
    }, 2, "0,1");

    // Each finally is reached at its own set of depths.
    check(function* () {
      try {
        try {
          yield 1;
          pair(1, yield 2);
        } finally {
          for (let i = 0; i < 1; i++) log.push("inner");
        }
        pair(1, pair(2, yield 3));
      } finally {
        for (let i = 0; i < 1; i++) log.push("outer");
      }
    }, 1, "inner,outer");

    function* inner() { yield 1; }
    check(function* () {
      try {
        yield 1;
        pair(1, yield* inner());
      } finally {
        for (let i = 0; i < 2; i++) log.push(i);
      }
    }, 2, "0,1");

    async function* asyncGen() {
      try {
        yield 1;
        pair(1, yield 2);
      } finally {
        for (let i = 0; i < 2; i++) log.push(i);
      }
    }
    Assert(typeof asyncGen === "function");
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, SetIteratorSkipsDeletedPrefix) {
  std::string src = R"(
    const values = new Set();
    const count = 20000;
    for (let index = 0; index < count; index++) {
      values.add(index);
    }

    let checksum = 0;
    while (values.size > 0) {
      let value;
      [value] = values;
      checksum += value;
      values.delete(value);
    }
    Assert(checksum === count * (count - 1) / 2);

    const set = new Set(["a", "b"]);
    const oldIterator = set.values();
    Assert(oldIterator.next().value === "a");

    set.delete("a");
    Assert(set.values().next().value === "b");

    set.clear();
    set.add("c");
    Assert(oldIterator.next().value === "c");

    set.delete("c");
    set.add("c");
    Assert(set.values().next().value === "c");
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, js_op_dec_loc) {
  std::string src = R"(
    function test() {
      var i = true;
      i = false;
      var b = 1+1;
      --i;
      console.log("i: ", i);
      Assert(i == -1);
    }

    test();

  )";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, js_add_overflow) {
  std::string src = R"(
    function test() {
      const a = -1763627344;
      const b = -2068185088;
      const c = 2068185088;
      const d = a + b;
      const e = a - c;
      const f = 100000 * 100000;
      Assert(d == -3831812432);
      Assert(e == -3831812432);
      Assert(f === 10000000000);
      Assert(1 / (-1 * 0) === -Infinity);

      let local = 2147483647;
      local += 1;
      Assert(local === 2147483648);


      const a1 = 1256387435;
      const a2 = -1949564928;
      const a3 = 1949564928;
      Assert(a1 + a2 == -693177493)
      Assert(a1 - a3 == -693177493)
    }

    test();

  )";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, js_op_dec_loc_exception) {
  std::string src = R"(
    function test() {
      var i = 1;
      i = {
        valueOf() {
          return {};
        },
        toString() {
          return {};
        }
      };
      var b = 1+1;
      --i;
      console.log("i: ", i);
    }

    test();
  )";
  std::string error_msg =
      "TypeError: toPrimitive\n    at test (test:13:9)\n    at <eval> "
      "(test:17:11)\n";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(LEPUS_IsException(ret));
  ASSERT_TRUE(!strcmp(result.c_str(), error_msg.c_str()));
}

TEST_F(CommonQjsTest, js_op_inc_loc_exception) {
  std::string src = R"(
    function test() {
      var i = 1;
      i = {
        valueOf() {
          return {};
        },
        toString() {
          return {};
        }
      };
      var b = 1+1;
      ++i;
      console.log("i: ", i);
    }

    test();
  )";
  std::string error_msg =
      "TypeError: toPrimitive\n    at test (test:13:9)\n    at <eval> "
      "(test:17:11)\n";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(LEPUS_IsException(ret));
  ASSERT_TRUE(!strcmp(result.c_str(), error_msg.c_str()));
}

TEST_F(CommonQjsTest, js_op_put_loc_check) {
  std::string src = R"(
    function test() {
      x = 1;
      let x = 10;
    }

    test();
  )";
  std::string error_msg =
      "ReferenceError: lexical variable is not initialized\n    at test "
      "(test:3:12)\n    at <eval> (test:7:11)\n";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(LEPUS_IsException(ret));
  ASSERT_TRUE(!strcmp(result.c_str(), error_msg.c_str()));
}

TEST_F(CommonQjsTest, js_op_put_var_exception) {
  std::string src = R"(
    const obj = {};

    Object.defineProperty(this, 'obj', {
      value: 'initial value',
      writable: false
    });

    obj = 'new value';
  )";
  std::string error_msg =
      "TypeError: 'obj' is read-only\n    at <eval> (test:9:22)\n";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(LEPUS_IsException(ret));
  ASSERT_TRUE(!strcmp(result.c_str(), error_msg.c_str()));
}

TEST_F(CommonQjsTest, js_map_get) {
  std::string src = R"(
    var App = class {
      constructor() {
        this.map = /* @__PURE__ */ new Map();
        this.testMaps();
      }
      testMap(name) {
        let hash = 0;
        for (let i = 0; i < name.length; i++) {
          hash = name.charCodeAt(i) + (hash << 6) + (hash << 16) - hash;
        }
        hash = Math.abs(hash) % 4294967295;
        console.log(`hash number is ${hash}`);
        this.map.set(hash, name);
        const buffer = new Uint32Array(100);
        buffer[0] = hash;
        let hash2 = buffer[0];
        Assert(hash == hash2);
        console.log(`hash2 get ${this.map.get(hash2)} ${this.map.get(hash)}`);
        Assert(this.map.get(hash2) === this.map.get(hash));
      }
      testMaps() {
        this.testMap("black");
        this.testMap("black1");
        this.testMap("123123213");
        this.testMap("asdddafsaf");
        this.testMap("blafasaasck1");
        this.testMap("fasfafa");
        this.testMap("blacasdadak1");
        this.testMap("Wheel231");
        this.testMap("Wheel231123");
        this.testMap("Wheel2_sdadsa");
        this.testMap("Car12313_");
      }
    };
    let app = new App();
  )";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, get_date_string) {
  std::string src = R"(
    // The locale assertion describes local civil time, not a UTC+8 instant.
    var givenDate = new Date(2000, 1, 28, 23, 59, 59);
    var localString = givenDate.toLocaleString();
    Assert(localString === "02/28/2000, 11:59:59 PM");

    // Keep the original instant as a timezone-independent UTC control.
    var fixedDate = new Date(951753599000);
    Assert(fixedDate.toISOString() === "2000-02-28T15:59:59.000Z");
    Assert(fixedDate.getTime() === 951753599000);
  )";

  RegisterAssert(ctx_);

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test", 0);

  std::string result = "";

  if (LEPUS_IsException(ret)) {
    result += js_get_exception_string(ctx_);
  }

  std::cout << "result: " << result << std::endl;

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, object_async_key) {
  std::string src = R"(
    function test(async) {
      let obj = {
        async
      };
      console.log(JSON.stringify(obj));
    }
    test(2);
)";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js", 0);
  if (LEPUS_IsException(ret)) {
    std::string result;
    result += js_get_exception_string(ctx_);
    std::cout << "result: " << result << std::endl;
  }

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, object_async_key_failed) {
  std::string src = R"(
    function test(arg) {
      let obj = {
        async
      };
      console.log(JSON.stringify(obj));
    }
    test(2);
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js", 0);

  ASSERT_TRUE(LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, object_async_keys) {
  std::string src = R"(
    var obj = {};
    function test(async) {
       obj = { async, prop: "helloworld" };
      console.log(JSON.stringify(obj));
    }
    test(2);
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js", 0);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  auto global = LEPUS_GetGlobalObject(ctx_);
  auto obj = LEPUS_GetPropertyStr(ctx_, global, "obj");
  auto async = LEPUS_GetPropertyStr(ctx_, obj, "async");
  ASSERT_TRUE(LEPUS_VALUE_GET_INT(async) == 2);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, async);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, obj);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, global);
  return;
}

TEST_F(CommonQjsTest, NewObjectFastPath) {
  std::vector<const char*> keys = {"prop0", "prop1", "prop2",
                                   "prop3", "prop4", "prop5"};

  std::vector<LEPUSValue> args = {
      LEPUS_NewString(ctx_, "prop0"), LEPUS_NewString(ctx_, "prop1"),
      LEPUS_NewString(ctx_, "prop2"), LEPUS_NewString(ctx_, "prop3"),
      LEPUS_NewString(ctx_, "prop4"), LEPUS_NewString(ctx_, "prop5")};

  auto new_obj =
      LEPUS_NewObjectWithArgs(ctx_, keys.size(), keys.data(), args.data());

  ASSERT_TRUE(LEPUS_VALUE_IS_OBJECT(new_obj));
  ASSERT_EQ(static_cast<size_t>(LEPUS_GetLength(ctx_, new_obj)), keys.size());
  for (const auto& key : keys) {
    auto prop = LEPUS_GetPropertyStr(ctx_, new_obj, key);
    auto* str = LEPUS_ToCString(ctx_, prop);
    ASSERT_TRUE(!strcmp(key, str));
    if (!ctx_->rt->gc_enable) LEPUS_FreeCString(ctx_, str);
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, prop);
  }

  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, new_obj);
}

TEST_F(CommonQjsTest, NewArrayFastPath) {
  LEPUSValue val0 = LEPUS_NewString(ctx_, "prop0");
  HandleScope func_scope(ctx_, &val0, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue val1 = LEPUS_NewString(ctx_, "prop1");
  func_scope.PushHandle(&val1, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue val2 = LEPUS_NewString(ctx_, "prop2");
  func_scope.PushHandle(&val2, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue val3 = LEPUS_NewString(ctx_, "prop3");
  func_scope.PushHandle(&val3, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue val4 = LEPUS_NewString(ctx_, "prop4");
  func_scope.PushHandle(&val4, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue val5 = LEPUS_NewString(ctx_, "prop5");
  func_scope.PushHandle(&val5, HANDLE_TYPE_LEPUS_VALUE);
  std::vector<LEPUSValue> args = {val0, val1, val2, val3, val4, val5};

  auto new_arr = LEPUS_NewArrayWithArgs(ctx_, args.size(), args.data());
  func_scope.PushHandle(&new_arr, HANDLE_TYPE_LEPUS_VALUE);

  ASSERT_TRUE(LEPUS_VALUE_IS_OBJECT(new_arr));
  ASSERT_TRUE(LEPUS_IsArray(ctx_, new_arr));
  ASSERT_EQ(static_cast<size_t>(LEPUS_GetLength(ctx_, new_arr)), args.size());

  for (size_t i = 0; i < args.size(); ++i) {
    auto ele = LEPUS_GetPropertyUint32(ctx_, new_arr, i);
    ASSERT_TRUE(LEPUS_VALUE_GET_STRING(args[i]) == LEPUS_VALUE_GET_STRING(ele));
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ele);
  }

  LEPUSValue str = LEPUS_NewString(ctx_, "prop6");
  func_scope.PushHandle(&str, HANDLE_TYPE_LEPUS_VALUE);

  LEPUS_SetPropertyUint32(ctx_, new_arr, 6, str);
  ASSERT_TRUE(LEPUS_GetLength(ctx_, new_arr) == 7);

  for (size_t i = 0; i < args.size(); ++i) {
    auto ele = LEPUS_GetPropertyUint32(ctx_, new_arr, i);
    ASSERT_TRUE(LEPUS_VALUE_GET_STRING(args[i]) == LEPUS_VALUE_GET_STRING(ele));
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ele);
  }

  LEPUS_SetPropertyUint32(ctx_, new_arr, 100, LEPUS_NewString(ctx_, "prop7"));

  ASSERT_TRUE(LEPUS_GetLength(ctx_, new_arr) == 101);
  for (size_t i = 0; i < args.size(); ++i) {
    auto ele = LEPUS_GetPropertyUint32(ctx_, new_arr, i);
    ASSERT_TRUE(LEPUS_VALUE_GET_STRING(args[i]) == LEPUS_VALUE_GET_STRING(ele));
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ele);
  }

  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, new_arr);
}

TEST_F(CommonQjsTest, TestGetUtf8StrFast) {
  std::string str1 = "hello world";
  auto str1_js = LEPUS_NewString(ctx_, str1.c_str());
  ASSERT_TRUE(LEPUS_VALUE_IS_STRING(str1_js));
  auto* utf8_str = LEPUS_GetStringUtf8(ctx_, LEPUS_VALUE_GET_STRING(str1_js));
  ASSERT_TRUE(utf8_str);
  ASSERT_TRUE(!strcmp(utf8_str, str1.c_str()));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, str1_js);
}

TEST_F(CommonQjsTest, TestGetUtf16StrFast) {
  std::string str1 = "你好世界";
  auto str1_js = LEPUS_NewString(ctx_, str1.c_str());
  ASSERT_TRUE(LEPUS_VALUE_IS_STRING(str1_js));
  auto* utf8_str = LEPUS_GetStringUtf8(ctx_, LEPUS_VALUE_GET_STRING(str1_js));
  ASSERT_FALSE(utf8_str);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, str1_js);
}

TEST_F(CommonQjsTest, TestRegexpSplitStr) {
  std::string src = R"(
    let ret = (/\.|\[(\d+)\]/)[Symbol.split]("a.b.[1]")
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js", 0);
  HandleScope func_scope(ctx_, &ret, HANDLE_TYPE_LEPUS_VALUE);

  ASSERT_TRUE(!LEPUS_IsException(ret));
  auto atom = LEPUS_NewAtom(ctx_, "ret");
  func_scope.PushLEPUSAtom(atom);
  auto ret_value = LEPUS_GetGlobalVar(ctx_, atom, false);
  LEPUSObject* obj = LEPUS_VALUE_GET_OBJ(ret_value);
  void* prop = obj->prop;
  auto ret_array_1 = LEPUS_GetPropertyUint32(ctx_, ret_value, 1);
  ASSERT_TRUE(LEPUS_IsUndefined(ret_array_1));
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeAtom(ctx_, atom);
    LEPUS_FreeValue(ctx_, ret_value);
    LEPUS_FreeValue(ctx_, ret);
  }
}

TEST_F(CommonQjsTest, TestIsArrayStackOverflow) {
  std::string src = R"(// poc.js
    for (var r = new Proxy([], {}), y = 0; y < 1131072; y++) r = new Proxy(r, {});
    Array.isArray(r);
  )";
  LEPUS_SetMemoryLimit(rt_, 0x40000UL);
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, TestCopyMaxIntProps) {
  if (LEPUS_IsGCMode(ctx_)) {
    return;
  }
  std::string src = R"(function placeholder() {}
    function main() {
      function v1(v2, v3) {}
      const v5 = [v1, v1, v1];
      const v8 = new Int8Array(2147483647);
      v8[v5] = 834287175;
      const v13 = {
        ...v8,
      };
    }
    main();
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(LEPUS_IsException(ret));

  auto exception_str = js_get_exception_string(ctx_);
  ASSERT_EQ(exception_str, R"(RangeError: Too many properties to enumerate
    at main (test.js:8:12)
    at <eval> (test.js:11:11)
)");
}

TEST_F(CommonQjsTest, ForInIteratorNpe) {
  std::string src = R"(function foo() {
    
    function Bar() {
    }
    
    class Apple extends Bar {
        constructor(a) {
            (() => {
            	for (const i in this) {}
                eval(a);
                return 0;
            })();
        }
    }
    const y = new Apple();
    return y;
}

let x = new Promise(foo);)";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, DISABLED_TestStdUrl) {
  std::string src = R"(
    import * as std from "std";
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test_std_geturl.js",
                        LEPUS_EVAL_TYPE_MODULE);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, TypedArrayLastIndexofOOB) {
  std::string src = R"(
    a = new Int8Array(1);
    let idx = -2.22045e-17;
    Assert(a.lastIndexOf(1, idx) == -1);
  )";
  RegisterAssert(ctx_);
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FastStringAndArrayBuiltins) {
  const char* source = R"(
    const text = "A\u4e2d\ud83d\ude00Z";
    Assert(text[0] === "A");
    Assert(text[1] === "\u4e2d");
    Assert(text[2].charCodeAt(0) === 0xd83d);
    Assert(text[3].charCodeAt(0) === 0xde00);
    Assert(text[99] === undefined);

    const numericKeyObject = { 1: "number", "01": "string" };
    const numericKey = "1";
    const paddedKey = "01";
    Assert(numericKeyObject[numericKey] === "number");
    Assert(numericKeyObject[paddedKey] === "string");

    const wide = "plain\u4e2d\ud800\n\"\\tail";
    Assert(JSON.stringify(wide) ===
           "\"plain\u4e2d\\ud800\\n\\\"\\\\tail\"");
    Assert(JSON.stringify({ value: wide }, null, " ") ===
           "{\n \"value\": \"plain\u4e2d\\ud800\\n\\\"\\\\tail\"\n}");

    const values = [1, 2, 3];
    let seenInherited = false;
    Array.prototype[1] = 42;
    try {
      values.every((value, index, array) => {
        if (index === 0) delete array[1];
        if (index === 1) seenInherited = value === 42;
        return true;
      });
      Assert(seenInherited);
    } finally {
      delete Array.prototype[1];
    }

    Assert([1, 2, 3, 2].lastIndexOf(2) === 3);
    Assert([1, 2, 3].reduce((sum, value) => sum + value, 0) === 6);
    Assert([1, 2, 3].reduceRight((sum, value) => sum * 10 + value, 0) ===
           321);
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "fast-builtins.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JSONStringifyKeepsSmallNonZeroNumbers) {
  const char* source = R"(
    const small = [1e-15, -1e-16, 1e-20, 2.5e-16, -3e-300, 1e-320, 5e-324,
                   -5e-324, 2.2250738585072014e-308, 0.1 + 0.2 - 0.3];
    for (const value of small) {
      Assert(JSON.stringify(value) === String(value));
      Assert(JSON.parse(JSON.stringify(value)) === value);
    }
    Assert(JSON.stringify(1e-15) === "1e-15");
    Assert(JSON.stringify(5e-324) === "5e-324");
    Assert(JSON.stringify(1.5e-15) === "1.5e-15");
    Assert(JSON.stringify(0) === "0");
    Assert(JSON.stringify(-0) === "0");

    Assert(JSON.stringify([1e-320, -0, 1e-20]) === "[1e-320,0,1e-20]");
    Assert(JSON.stringify({ a: 1e-20, b: -0, c: [2.5e-16] }) ===
           "{\"a\":1e-20,\"b\":0,\"c\":[2.5e-16]}");
    Assert(JSON.stringify({ a: 1e-20 }, null, 1) === "{\n \"a\": 1e-20\n}");
    Assert(JSON.stringify({ a: 1e-20 }, (key, value) => value) ===
           "{\"a\":1e-20}");
    Assert(JSON.stringify({ a: 1e-20, b: 1 }, ["a"]) === "{\"a\":1e-20}");
    Assert(JSON.stringify(new Number(1e-20)) === "1e-20");
    Assert(JSON.stringify([Object(5e-324)]) === "[5e-324]");
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-small-numbers.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, DenseArraySliceFastPathSemantics) {
  const char* source = R"(
    const source = [0, 1, 2, 3, 4];
    const sliced = source.slice(1, 4);
    Assert(sliced.length === 3 && sliced.join(",") === "1,2,3");
    Assert(sliced !== source);
    sliced[0] = 99;
    Assert(source[1] === 1);

    let speciesCalls = 0;
    class CustomArray extends Array {}
    Object.defineProperty(source, "constructor", {
      configurable: true,
      value: {
        [Symbol.species]: function(length) {
          speciesCalls++;
          const value = { length: length, custom: true };
          return value;
        }
      }
    });
    const custom = source.slice(1, 3);
    Assert(speciesCalls === 1 && custom.custom && custom.length === 2);
    Assert(custom[0] === 1 && custom[1] === 2);

    delete source.constructor;
    const sparse = [0, , 2];
    Array.prototype[1] = 7;
    try {
      const inherited = sparse.slice(0, 3);
      Assert(inherited.length === 3 && inherited[1] === 7);
      Assert(Object.prototype.hasOwnProperty.call(inherited, 1));
    } finally {
      delete Array.prototype[1];
    }
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "array-slice.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, DynamicStringPropertyFastPathSemantics) {
  const char* source = R"(
    function read(object, key) {
      return object[key];
    }
    function readAndKeepObject(object, key) {
      return object[key] + (object.marker || 0);
    }
    function write(object, key, value) {
      object[key] = value;
      return object[key];
    }

    const object = { existing: 1, marker: 10 };
    Assert(read(object, "existing") === 1);
    Assert(readAndKeepObject(object, "existing") === 11);
    Assert(write(object, "existing", 2) === 2);
    Assert(write(object, "added", { payload: 3 }).payload === 3);
    Assert(object.added.payload === 3);

    const proto = { inherited: 4 };
    const child = Object.create(proto);
    Assert(write(child, "inherited", 5) === 5);
    Assert(child.inherited === 5 && proto.inherited === 4);
    Assert(Object.prototype.hasOwnProperty.call(child, "inherited"));

    let setterReceiver;
    let setterValue;
    Object.defineProperty(proto, "throughSetter", {
      set(value) {
        setterReceiver = this;
        setterValue = value;
      }
    });
    Assert(write(child, "throughSetter", 6) === undefined);
    Assert(setterReceiver === child && setterValue === 6);
    Assert(!Object.prototype.hasOwnProperty.call(child, "throughSetter"));

    let getterReceiver;
    Object.defineProperty(proto, "throughGetter", {
      get() {
        getterReceiver = this;
        return 7;
      }
    });
    Assert(read(child, "throughGetter") === 7);
    Assert(getterReceiver === child);

    const proxiedTarget = { proxied: 8 };
    let proxyGets = 0;
    let proxySets = 0;
    const proxy = new Proxy(proxiedTarget, {
      get(target, key, receiver) {
        proxyGets++;
        return Reflect.get(target, key, receiver);
      },
      set(target, key, value, receiver) {
        proxySets++;
        return Reflect.set(target, key, value, receiver);
      }
    });
    Assert(read(proxy, "proxied") === 8 && proxyGets === 1);
    Assert(write(proxy, "proxied", 9) === 9 && proxySets === 1);

    const numeric = { 1: "one", "01": "padded" };
    Assert(read(numeric, "1") === "one");
    Assert(read(numeric, "01") === "padded");
    Assert(write(numeric, "1", "ONE") === "ONE");
    Assert(write(numeric, "01", "PADDED") === "PADDED");

    const nonExtensible = Object.preventExtensions({ existing: 10 });
    Assert(write(nonExtensible, "existing", 11) === 11);
    Assert(write(nonExtensible, "newProperty", 12) === undefined);
    Assert(!Object.prototype.hasOwnProperty.call(nonExtensible, "newProperty"));

    const frozen = Object.freeze({ locked: 13 });
    Assert(write(frozen, "locked", 14) === 13);
    Assert(frozen.locked === 13);

    let strictFailed = false;
    try {
      (function(object, key) {
        "use strict";
        object[key] = 15;
      })(frozen, "locked");
    } catch (error) {
      strictFailed = error instanceof TypeError;
    }
    Assert(strictFailed);
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source),
                        "dynamic-string-property.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, DynamicStringReferenceFastPathSemantics) {
  const char* source = R"(
    function updateThroughReference(scope) {
      with (scope) {
        value += 2;
        return value;
      }
    }

    const direct = { value: 20 };
    Assert(updateThroughReference(direct) === 22);
    Assert(direct.value === 22);

    const proto = { value: 30 };
    const inherited = Object.create(proto);
    Assert(updateThroughReference(inherited) === 32);
    Assert(inherited.value === 32 && proto.value === 30);

    let getterCalls = 0;
    let setterCalls = 0;
    let stored = 40;
    const accessor = {};
    Object.defineProperty(accessor, "value", {
      get() {
        getterCalls++;
        return stored;
      },
      set(value) {
        setterCalls++;
        stored = value;
      }
    });
    Assert(updateThroughReference(accessor) === 42);
    Assert(stored === 42 && getterCalls === 2 && setterCalls === 1);

    let proxyGets = 0;
    let proxySets = 0;
    const proxy = new Proxy({ value: 50 }, {
      get(target, key, receiver) {
        proxyGets++;
        return Reflect.get(target, key, receiver);
      },
      set(target, key, value, receiver) {
        proxySets++;
        return Reflect.set(target, key, value, receiver);
      }
    });
    Assert(updateThroughReference(proxy) === 52);
    Assert(proxyGets >= 2 && proxySets === 1);

    let strictReferenceError = false;
    try {
      (function() {
        "use strict";
        missingReference += 1;
      })();
    } catch (error) {
      strictReferenceError = error instanceof ReferenceError;
    }
    Assert(strictReferenceError);
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source),
                        "dynamic-string-reference.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, TypedArraySliceMemOverlap) {
  std::string src = R"(
    var ab = new Int8Array(20).buffer;
    var ta = new Int8Array(ab, 0, 10);
    ta.constructor = {
      [Symbol.species]: function (len) {
        return new Int8Array(ab, 1, len);
      },
    };
    var tb = ta.slice();
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ArraySliceSpeciesCleanupRunsAfterCopy) {
  if (LEPUS_IsGCMode(ctx_)) {
    GTEST_SKIP() << "Requires synchronous reference-counted finalization";
  }
  std::string src = R"(
    var source = [10, 20, 30];
    var cleanupCount = 0;
    var getterCount = 0;
    var registry = new FinalizationRegistry(function() {
      cleanupCount++;
      Object.defineProperty(source, 1, {
        configurable: true,
        enumerable: true,
        get: function() {
          getterCount++;
          return 222;
        },
      });
    });
    function makeResult() {
      var target = {};
      registry.register(target, "slice");
      return [target, 0, 0];
    }

    source.constructor = {
      [Symbol.species]: function() {
        return makeResult();
      },
    };

    var result = source.slice();
    Assert(cleanupCount === 0);
    drainJobs();
    Assert(cleanupCount === 1);
    Assert(getterCount === 0);
    Assert(result[0] === 10);
    Assert(result[1] === 20);
    Assert(result[2] === 30);
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ArraySpliceSpeciesCleanupRunsAfterCopy) {
  if (LEPUS_IsGCMode(ctx_)) {
    GTEST_SKIP() << "Requires synchronous reference-counted finalization";
  }
  std::string src = R"(
    var source = [10, 20, 30];
    var cleanupCount = 0;
    var getterCount = 0;
    var registry = new FinalizationRegistry(function() {
      cleanupCount++;
      Object.defineProperty(source, 1, {
        configurable: true,
        enumerable: true,
        get: function() {
          getterCount++;
          return 222;
        },
      });
    });
    function makeResult() {
      var target = {};
      registry.register(target, "splice");
      return [target, 0, 0];
    }

    source.constructor = {
      [Symbol.species]: function() {
        return makeResult();
      },
    };

    var result = source.splice(0, 3);
    Assert(cleanupCount === 0);
    Assert(source.length === 0);
    drainJobs();
    Assert(cleanupCount === 1);
    Assert(getterCount === 0);
    Assert(result[0] === 10);
    Assert(result[1] === 20);
    Assert(result[2] === 30);
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ArraySliceSpliceSpeciesCopySemantics) {
  const char* src = R"(
    function check(condition, message) {
      if (!condition) throw new Error(message);
    }
    for (var method of ["slice", "splice"]) {
      for (var kind of ["default", "prefilled", "alias", "proxy"]) {
        var source = [10, 20, 30, 40];
        var destination;
        var writes = 0;
        if (kind !== "default") {
          source.constructor = {
            [Symbol.species]: function(length) {
              check(length === 3, "species length");
              if (kind === "alias") return source;
              destination = [100, 200, 300];
              if (kind === "proxy") {
                destination = new Proxy(destination, {
                  defineProperty: function(target, key, desc) {
                    if (key === "0") {
                      writes++;
                      Object.defineProperty(source, 2, {
                        configurable: true,
                        get: function() { return 222; },
                      });
                    }
                    return Reflect.defineProperty(target, key, desc);
                  },
                });
              }
              return destination;
            },
          };
        }
        var result = method === "slice" ? source.slice(1, 4)
                                         : source.splice(1, 3);
        check(result[0] === 20, kind + " first value");
        if (kind === "alias" && method === "splice") {
          check(result === source && result.length === 1, "splice alias");
        } else {
          check(result.length === 3 && result[2] === 40, kind + " bounds");
          check(result[1] === (kind === "proxy" ? 222 : 30), kind + " value");
          if (kind === "alias") check(result === source, "slice alias");
        }
        check(writes === (kind === "proxy" ? 1 : 0), kind + " writes");
        if (method === "splice" && kind !== "alias") {
          check(source.length === 1 && source[0] === 10, kind + " splice");
        }
      }
      var sparse = [10, , 30];
      var copied = method === "slice" ? sparse.slice(0, 3)
                                       : sparse.splice(0, 3);
      check(copied.length === 3 && !(1 in copied), "sparse hole");
      check(copied[0] === 10 && copied[2] === 30, "sparse values");
      var empty = method === "slice" ? [].slice() : [].splice();
      check(empty.length === 0, "empty");
    }
  )";
  auto ret =
      LEPUS_Eval(ctx_, src, strlen(src), "test.js", LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    FAIL() << js_get_exception_string(ctx_);
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, TestDateUtc) {
  double fields[] = {1970, 0, 213503982336, 0, 0, 0, -18446744073709552000.0};
  auto ret = set_date_fields(fields, 0, 0);
  ASSERT_EQ(ret, 34447360);
}

TEST_F(CommonQjsTest, TestOsSetTimeOut) {
  auto global = LEPUS_GetGlobalObject(ctx_);
  LEPUSValue val = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "__triger_gc__", 0);
  HandleScope func_scope(ctx_, &val, HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_SetPropertyStr(ctx_, global, "__triger_gc__", val);
  lepus_init_module_os(ctx_, "os");
  std::string src = R"(
    import * as os from "os";
    globalThis.os = os;
    globalThis.test = () => {
      const g = {
        a: null,
        b: null,
      };

      function fun1() {
        var obj1 = {
          timeout: null,
          ref: null,
        };

        obj1.timeout = os.setTimeout(function () {
          console.log("ok!");
        }, 3000);

        var obj2 = {
          str: "123",
          ref: null,
        };
        g.a = obj1;
        g.b = obj2;
      }

      function fun2() {
        g.a.ref = g.b;
        g.b.ref = g.a;
        g.a = null;
        g.b = null;
      }
      fun1();
      fun2();

      __triger_gc__();
    };
    globalThis.test();

  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_MODULE);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, global);
    LEPUS_FreeValue(ctx_, ret);
  }
}

TEST_F(CommonQjsTest, TestDefineFunctionProp) {
  std::string func_name = "test_func";
  auto func_obj = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext*, LEPUSValue, int32_t, LEPUSValue*) {
        return LEPUS_UNDEFINED;
      },
      func_name.c_str(), 2);
  ASSERT_TRUE(LEPUS_IsFunction(ctx_, func_obj));
  auto name = LEPUS_GetProperty(ctx_, func_obj, JS_ATOM_name);
  const char* name_str = LEPUS_ToCString(ctx_, name);
  ASSERT_EQ(std::string(name_str), func_name);
  auto length = LEPUS_GetProperty(ctx_, func_obj, JS_ATOM_length);
  ASSERT_EQ(LEPUS_VALUE_GET_INT(length), 2);
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, func_obj);
    LEPUS_FreeValue(ctx_, name);
    LEPUS_FreeCString(ctx_, name_str);
  }
}

TEST_F(CommonQjsTest, TestClosureProp) {
  std::string src = R"(
    var inner;
    function outter() {
      let t = 100;
      function* inner_closure(a, b, c) {
        console.log(t);
        yield a;
      }
      inner = inner_closure;
    }
    outter();
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  auto inner = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "inner");
  ASSERT_TRUE(LEPUS_IsFunction(ctx_, inner));
  auto name = LEPUS_GetProperty(ctx_, inner, JS_ATOM_name);
  const char* name_str = LEPUS_ToCString(ctx_, name);
  auto length = LEPUS_GetProperty(ctx_, inner, JS_ATOM_length);
  auto prototype = LEPUS_GetProperty(ctx_, inner, JS_ATOM_prototype);
  ASSERT_TRUE(LEPUS_VALUE_IS_OBJECT(prototype));
  auto prototype_proto = LEPUS_GetPrototype(ctx_, prototype);
  ASSERT_EQ(std::string(name_str), "inner_closure");
  ASSERT_EQ(LEPUS_VALUE_GET_INT(length), 3);
  ASSERT_EQ(LEPUS_VALUE_GET_OBJ(prototype_proto),
            LEPUS_VALUE_GET_OBJ(ctx_->class_proto[JS_CLASS_GENERATOR]));
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, ret);
    LEPUS_FreeCString(ctx_, name_str);
    LEPUS_FreeValue(ctx_, inner);
    LEPUS_FreeValue(ctx_, name);
    LEPUS_FreeValue(ctx_, length);
    LEPUS_FreeValue(ctx_, prototype);
  }
}

TEST_F(CommonQjsTest, ClosureExistingFrameCaptures) {
  const char* source = R"(
    function makeCaptures(first, second) {
      let left = { value: first };
      let right = { value: second };
      const readLeft = () => left.value;
      Assert(readLeft() === first);
      const readRight = () => right.value;
      const readFirst = () => first;
      const readSecond = () => second;
      const update = (value) => {
        left.value = value;
        right.value = value + 1;
        first = value + 2;
        second = value + 3;
      };
      const nested = () => () => right.value + first;
      return { readLeft, readRight, readFirst, readSecond, update, nested };
    }
    var captures = [makeCaptures(10, 20), makeCaptures(30, 40)];
    var nestedCapture = captures[0].nested();
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "closures.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  LEPUS_RunGC(rt_);

  const char* verify = R"(
    Assert(captures[0].readLeft() === 10);
    Assert(captures[0].readRight() === 20);
    Assert(captures[0].readFirst() === 10);
    Assert(captures[0].readSecond() === 20);
    captures[0].update(50);
    Assert(captures[0].readLeft() === 50);
    Assert(captures[0].readRight() === 51);
    Assert(captures[0].readFirst() === 52);
    Assert(captures[0].readSecond() === 53);
    Assert(nestedCapture() === 103);
    Assert(captures[1].readLeft() === 30);
    Assert(captures[1].readRight() === 40);
    Assert(captures[1].readFirst() === 30);
    Assert(captures[1].readSecond() === 40);
  )";
  ret = LEPUS_Eval(ctx_, verify, strlen(verify), "closures-verify.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ClosureSnapshotPropertiesAndScopes) {
  const char* source = R"(
    var scopedClosures = [];
    let globalFirst = 10;
    let globalSecond = 20;
    var readGlobalFirst = () => globalFirst;
    var readGlobalSecond = () => globalSecond;
    (function(first, second) {
      const args = arguments;
      const readFirst = () => first;
      const readSecond = () => second;
      args[0] = 7;
      args[1] = 8;
      Assert(readFirst() === 7 && readSecond() === 8);
      let captured = 9;
      const arrow = () => captured;
      const ctor = function Captured(value, optional = 1) {
        this.value = captured + value + optional;
      };
      Assert(ctor.name === 'Captured' && ctor.length === 1);
      Assert(Object.getOwnPropertyNames(ctor).join(',') === 'length,name,prototype');
      const name = Object.getOwnPropertyDescriptor(ctor, 'name');
      const length = Object.getOwnPropertyDescriptor(ctor, 'length');
      Assert(name.configurable && !name.enumerable && !name.writable);
      Assert(length.configurable && !length.enumerable && !length.writable);
      const prototype = Object.getOwnPropertyDescriptor(ctor, 'prototype');
      Assert(prototype.writable && !prototype.configurable && !prototype.enumerable);
      Assert(ctor.prototype.constructor === ctor);
      Assert(new ctor(2).value === 12);
      Assert(!Object.prototype.hasOwnProperty.call(arrow, 'prototype'));
      ctor.prototype.extra = 3;
      Assert(new ctor(0).extra === 3);
      for (let i = 0; i < 64; ++i) {
        let value = { n: i };
        scopedClosures.push(() => value.n + i);
      }
      let early = () => uninitialized;
      let threw = false;
      try { early(); } catch (e) { threw = e instanceof ReferenceError; }
      Assert(threw);
      let uninitialized = 42;
      Assert(early() === 42);
    })(1, 2);
    globalFirst = 11;
    globalSecond = 21;
    Assert(readGlobalFirst() === 11 && readGlobalSecond() === 21);
    for (let i = 0; i < scopedClosures.length; ++i) {
      Assert(scopedClosures[i]() === 2 * i);
    }
  )";
  auto bytecode =
      LEPUS_Eval(ctx_, source, strlen(source), "closures-snapshot.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(bytecode));
  HandleScope scope(ctx_, &bytecode, HANDLE_TYPE_LEPUS_VALUE);
  size_t size;
  auto* snapshot =
      LEPUS_WriteObject(ctx_, &size, bytecode, LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(snapshot, nullptr);
  scope.PushHandle(&snapshot, HANDLE_TYPE_HEAP_OBJ);
  auto loaded = LEPUS_ReadObject(ctx_, snapshot, size, LEPUS_READ_OBJ_BYTECODE);
  ASSERT_FALSE(LEPUS_IsException(loaded));
  scope.PushHandle(&loaded, HANDLE_TYPE_LEPUS_VALUE);
  auto ret = LEPUS_EvalFunction(ctx_, loaded, ctx_->global_obj);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, bytecode);
    LEPUS_FreeValue(ctx_, ret);
    lepus_free(ctx_, snapshot);
  }
}

#ifdef ENABLE_COMPATIBLE_MM
// Run with enable_ros_force_gc=true to collect during atom-array growth.
TEST_F(CommonQjsTest, SnapshotAtomsSurviveCrossRuntimeForcedGC) {
  LEPUSRuntime* target_rt = JS_NewRuntime_GC(0);
  ASSERT_NE(target_rt, nullptr);
  LEPUSContext* target_ctx = LEPUS_NewContext(target_rt);
  ASSERT_NE(target_ctx, nullptr);

  const uint32_t initial_hash_size = target_rt->atom_hash_size;
  const uint32_t initial_resize_count = target_rt->atom_count_resize;
  ASSERT_LT(target_rt->atom_count, initial_resize_count);
  const uint32_t property_count =
      initial_resize_count - target_rt->atom_count + 128;
  std::string source = "({";
  for (uint32_t i = 0; i < property_count; ++i) {
    source +=
        "snapshot_atom_" + std::to_string(i) + ":" + std::to_string(i) + ",";
  }
  source += "})";

  LEPUSValue bytecode =
      LEPUS_Eval(ctx_, source.c_str(), source.size(), "cross-runtime-atoms.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(bytecode)) << js_get_exception_string(ctx_);
  HandleScope source_scope(ctx_, &bytecode, HANDLE_TYPE_LEPUS_VALUE);
  size_t snapshot_size = 0;
  uint8_t* snapshot = LEPUS_WriteObject(ctx_, &snapshot_size, bytecode,
                                        LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(snapshot, nullptr);
  source_scope.PushHandle(&snapshot, HANDLE_TYPE_HEAP_OBJ);

  // Consume the remaining atom-array entries so the first snapshot atom
  // reallocates the array while its JSString is still being interned.
  uint32_t prefill_count = 0;
  while (target_rt->atom_free_index != 0) {
    std::string key = "prefill_atom_" + std::to_string(prefill_count++);
    ASSERT_NE(LEPUS_NewAtomLen(target_ctx, key.c_str(), key.size()),
              JS_ATOM_NULL);
    ASSERT_LT(prefill_count, initial_resize_count);
  }
  const uint32_t initial_atom_size = target_rt->atom_size;
#ifdef ROS_FORCE_GC
  const int gc_count_before_read = target_rt->ros_->gc_cnt;
#endif

  {
    LEPUSValue loaded = LEPUS_UNDEFINED;
    HandleScope target_scope(target_ctx, &loaded, HANDLE_TYPE_LEPUS_VALUE);
    loaded = LEPUS_ReadObject(target_ctx, snapshot, snapshot_size,
                              LEPUS_READ_OBJ_BYTECODE);
    ASSERT_FALSE(LEPUS_IsException(loaded));
    EXPECT_GT(target_rt->atom_size, initial_atom_size);
    EXPECT_GT(target_rt->atom_hash_size, initial_hash_size);
#ifdef ROS_FORCE_GC
    EXPECT_GT(target_rt->ros_->gc_cnt, gc_count_before_read);
#endif
    LEPUSValue result =
        LEPUS_EvalFunction(target_ctx, loaded, target_ctx->global_obj);
    ASSERT_FALSE(LEPUS_IsException(result));
    target_scope.PushHandle(&result, HANDLE_TYPE_LEPUS_VALUE);
    LEPUS_RunGC(target_rt);
    for (uint32_t i : {0u, property_count / 2, property_count - 1}) {
      std::string key = "snapshot_atom_" + std::to_string(i);
      LEPUSValue value = LEPUS_GetPropertyStr(target_ctx, result, key.c_str());
      int32_t number = -1;
      ASSERT_EQ(LEPUS_ToInt32(target_ctx, &number, value), 0);
      EXPECT_EQ(number, i);
    }
  }

  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, bytecode);
    lepus_free(ctx_, snapshot);
  }
  LEPUS_FreeContext(target_ctx);
  LEPUS_FreeRuntime(target_rt);
}
#endif

TEST_F(CommonQjsTest, GlobalBindingsPreservePropertySemantics) {
  const char* source = R"(
    globalThis.dynamicData = 1;
    function readDynamicData() { return dynamicData; }
    function writeDynamicData(value) { dynamicData = value; }
    Assert(readDynamicData() === 1);
    globalThis.dynamicData = 2;
    Assert(readDynamicData() === 2);
    writeDynamicData(3);
    Assert(globalThis.dynamicData === 3);

    Assert(delete globalThis.dynamicData);
    let deletedReadFailed = false;
    try { readDynamicData(); } catch (e) {
      deletedReadFailed = e instanceof ReferenceError;
    }
    Assert(deletedReadFailed);
    globalThis.dynamicData = 4;
    Assert(readDynamicData() === 4);

    let accessorValue = 10;
    Object.defineProperty(globalThis, "dynamicData", {
      configurable: true,
      enumerable: true,
      get() { return accessorValue; },
      set(value) { accessorValue = value + 1; },
    });
    Assert(readDynamicData() === 10);
    writeDynamicData(20);
    Assert(accessorValue === 21);
    Object.defineProperty(globalThis, "dynamicData", {
      configurable: true, enumerable: true, writable: true, value: 30,
    });
    Assert(readDynamicData() === 30);

    Object.defineProperty(globalThis, "readOnlyGlobal", {
      configurable: true, writable: true, value: 50,
    });
    function strictWriteReadOnly() {
      "use strict";
      readOnlyGlobal = 51;
    }
    Object.defineProperty(globalThis, "readOnlyGlobal", { writable: false });
    let readOnlyWriteFailed = false;
    try { strictWriteReadOnly(); } catch (e) {
      readOnlyWriteFailed = e instanceof TypeError;
    }
    Assert(readOnlyWriteFailed);
    Assert(readOnlyGlobal === 50);
    Object.defineProperty(globalThis, "readOnlyGlobal", { writable: true });
    strictWriteReadOnly();
    Assert(readOnlyGlobal === 51);

    let lexicalValue = 60;
    const lexicalConst = 61;
    function readLexicals() { return lexicalValue + lexicalConst; }
    Assert(readLexicals() === 121);
    [lexicalValue] = [62];
    Assert(readLexicals() === 123);
    let constWriteFailed = false;
    try { lexicalConst = 0; } catch (e) {
      constWriteFailed = e instanceof TypeError;
    }
    Assert(constWriteFailed);
    function directEval() {
      let local = 70;
      return eval("local + lexicalValue");
    }
    Assert(directEval() === 132);

    let proxyGets = 0;
    const proxyScope = new Proxy({ scopedValue: 90 }, {
      has(target, key) { return key === "scopedValue"; },
      get(target, key) { proxyGets++; return target[key]; },
    });
    function readThroughWith() {
      with (proxyScope) { return scopedValue; }
    }
    Assert(readThroughWith() === 90 && proxyGets > 0);

    (0, eval)("var evalVar = 80; function evalFn() { return evalVar; }");
    Assert(evalFn() === 80);
    Assert(delete globalThis.evalVar);
    let evalReadFailed = false;
    try { evalFn(); } catch (e) { evalReadFailed = e instanceof ReferenceError; }
    Assert(evalReadFailed);

    Object.defineProperty(globalThis, "evalFunctionTarget", {
      configurable: true, get() { return 0; },
    });
    (0, eval)("function evalFunctionTarget() { return 91; }");
    Assert(evalFunctionTarget() === 91);

    globalThis.shadowedGlobal = 100;
    function readPropertyBinding() { return shadowedGlobal; }
    (0, eval)(
        "let shadowedGlobal = 200; " +
        "globalThis.readLexicalBinding = () => shadowedGlobal;");
    Assert(readPropertyBinding() === 100);
    Assert(readLexicalBinding() === 200);
    globalThis.shadowedGlobal = 101;
    Assert(readPropertyBinding() === 101);
    Assert(readLexicalBinding() === 200);
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "global-refs.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
  LEPUS_RunGC(rt_);
  constexpr char kVerify[] = R"(
    Assert(readDynamicData() === 30);
    Assert(readLexicals() === 123);
    Assert(evalFunctionTarget() === 91);
    Assert(readPropertyBinding() === 101);
    Assert(readLexicalBinding() === 200);
  )";
  ret = LEPUS_Eval(ctx_, kVerify, strlen(kVerify), "global-refs-after-gc.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, StrippedGlobalBindingsPreserveLegacySemantics) {
  constexpr char kSource[] = R"(
    function StrippedGlobal(value) { this.value = value; }
    StrippedGlobal.prototype.read = function() { return this.value; };
    Assert(new StrippedGlobal(42).read() === 42);

    let strictAssignmentFailed = false;
    try {
      (function() {
        "use strict";
        StrippedCreatedDuringRhs =
            (globalThis.StrippedCreatedDuringRhs = 1);
      })();
    } catch (error) {
      strictAssignmentFailed = error instanceof ReferenceError;
    }
    Assert(strictAssignmentFailed);
    delete globalThis.StrippedCreatedDuringRhs;

    Object.defineProperty(globalThis, "StrippedDeletedBeforePut", {
      configurable: true,
      get() {
        delete globalThis.StrippedDeletedBeforePut;
        return 2;
      },
    });
    let strictCompoundAssignmentFailed = false;
    try {
      (function() {
        "use strict";
        StrippedDeletedBeforePut ^= 3;
      })();
    } catch (error) {
      strictCompoundAssignmentFailed = error instanceof ReferenceError;
    }
    Assert(!strictCompoundAssignmentFailed);
    Assert(StrippedDeletedBeforePut === 1);

    function directEvalKeepsDynamicScope() {
      let directEvalLexical;
      try {
        eval("var directEvalLexical;");
      } catch (error) {
        return error instanceof SyntaxError;
      }
      return false;
    }
    Assert(directEvalKeepsDynamicScope());

    let indirectEvalLexical;
    let indirectEvalFailed = false;
    try {
      (0, eval)("var indirectEvalLexical;");
    } catch (error) {
      indirectEvalFailed = error instanceof SyntaxError;
    }
    Assert(indirectEvalFailed);
  )";
  auto ret = LEPUS_Eval(ctx_, kSource, strlen(kSource), "stripped-global.js",
                        LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_STRIP);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);

  constexpr char kLexicalDeclaration[] = "let StrippedLexical;";
  ret = LEPUS_Eval(ctx_, kLexicalDeclaration, strlen(kLexicalDeclaration),
                   "stripped-global-lexical.js",
                   LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_STRIP);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, ret);
  ret = LEPUS_Eval(ctx_, kLexicalDeclaration, strlen(kLexicalDeclaration),
                   "stripped-global-lexical-redeclaration.js",
                   LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_STRIP);
  ASSERT_TRUE(LEPUS_IsException(ret));
  EXPECT_EQ(js_get_exception_string(ctx_).find("SyntaxError: redeclaration"),
            0);
}

TEST_F(CommonQjsTest, GlobalBindingsRoundTripThroughSnapshots) {
  HandleScope scope(ctx_);
  const char* snapshot_source = R"(
    let snapshotGlobal = 41;
    function snapshotRead() { return snapshotGlobal + 1; }
    Assert(snapshotRead() === 42);
  )";
  auto bytecode = LEPUS_Eval(
      ctx_, snapshot_source, strlen(snapshot_source), "snapshot-global.js",
      LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(bytecode));
  scope.PushHandle(&bytecode, HANDLE_TYPE_LEPUS_VALUE);
  size_t snapshot_size = 0;
  auto* snapshot = LEPUS_WriteObject(ctx_, &snapshot_size, bytecode,
                                     LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(snapshot, nullptr);
  scope.PushHandle(&snapshot, HANDLE_TYPE_HEAP_OBJ);
  auto loaded =
      LEPUS_ReadObject(ctx_, snapshot, snapshot_size, LEPUS_READ_OBJ_BYTECODE);
  ASSERT_FALSE(LEPUS_IsException(loaded));
  scope.PushHandle(&loaded, HANDLE_TYPE_LEPUS_VALUE);
  auto ret = LEPUS_EvalFunction(ctx_, loaded, ctx_->global_obj);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, bytecode);
    LEPUS_FreeValue(ctx_, ret);
    lepus_free(ctx_, snapshot);
  }
}

// JS_WriteBigInt encodes 0n with a zero byte length. Both a serialized
// BigInt value (structuredClone) and a BigInt literal in a serialized
// function's constant pool must read back as 0n.
TEST_F(CommonQjsTest, ZeroBigIntRoundTripsThroughSnapshots) {
  HandleScope scope(ctx_);
  const char* source = R"(
    const values = [0n, -0n, 1n, -1n, 42n, -42n, 2n ** 64n, -(2n ** 64n)];
    for (const value of values) {
      const copy = structuredClone(value);
      Assert(typeof copy === 'bigint' && copy === value);
    }
    Assert([1n, 0n, 2n].join() === '1,0,2');
  )";
  auto bytecode =
      LEPUS_Eval(ctx_, source, strlen(source), "zero-bigint-snapshot.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(bytecode));
  scope.PushHandle(&bytecode, HANDLE_TYPE_LEPUS_VALUE);
  size_t snapshot_size = 0;
  auto* snapshot = LEPUS_WriteObject(ctx_, &snapshot_size, bytecode,
                                     LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(snapshot, nullptr);
  scope.PushHandle(&snapshot, HANDLE_TYPE_HEAP_OBJ);
  auto loaded =
      LEPUS_ReadObject(ctx_, snapshot, snapshot_size, LEPUS_READ_OBJ_BYTECODE);
  ASSERT_FALSE(LEPUS_IsException(loaded)) << js_get_exception_string(ctx_);
  scope.PushHandle(&loaded, HANDLE_TYPE_LEPUS_VALUE);
  auto ret = LEPUS_EvalFunction(ctx_, loaded, ctx_->global_obj);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, bytecode);
    LEPUS_FreeValue(ctx_, ret);
    lepus_free(ctx_, snapshot);
  }
}

// A BigInt which fits in a short BigInt must never be allocated: the strict
// equality bytecode handlers do not compare a short BigInt with a heap one.
TEST_F(CommonQjsTest, ShortBigIntRepresentation) {
  const int64_t values[] = {0,
                            1,
                            -1,
                            INT32_MAX,
                            INT32_MIN,
                            static_cast<int64_t>(INT32_MAX) + 1,
                            static_cast<int64_t>(INT32_MIN) - 1,
                            INT64_MAX,
                            INT64_MIN};
  auto check = [&](LEPUSValue val, int64_t expected) {
    HandleScope scope(ctx_, &val, HANDLE_TYPE_LEPUS_VALUE);
    const bool is_short =
        expected >= JS_SHORT_BIG_INT_MIN && expected <= JS_SHORT_BIG_INT_MAX;
    EXPECT_EQ(LEPUS_VALUE_GET_TAG(val),
              is_short ? LEPUS_TAG_SHORT_BIG_INT : LEPUS_TAG_BIG_INT);
    EXPECT_EQ(LEPUS_VALUE_IS_SHORT_BIG_INT(val), is_short);
    EXPECT_EQ(LEPUS_VALUE_HAS_REF_COUNT(val), !is_short);
    EXPECT_TRUE(LEPUS_VALUE_IS_BIG_INT(val));
    EXPECT_TRUE(LEPUS_IsBigInt(val));
    if (is_short) EXPECT_EQ(LEPUS_VALUE_GET_SHORT_BIG_INT(val), expected);

    EXPECT_FALSE(LEPUS_IsNumber(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_INT(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_FLOAT64(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_OBJECT(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_STRING(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_BOOL(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_NULL(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_UNDEFINED(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_EXCEPTION(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_UNINITIALIZED(val));
    EXPECT_FALSE(LEPUS_VALUE_IS_CATCH_OFFSET(val));

    int64_t result = 0;
    EXPECT_EQ(LEPUS_ToBigInt64(ctx_, &result, val), 0);
    EXPECT_EQ(result, expected);
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);
  };

  JSBigIntBuf buf1, buf2;
  for (int64_t v : values) {
    check(LEPUS_NewBigInt64(ctx_, v), v);
    if (v >= 0) check(LEPUS_NewBigUint64(ctx_, v), v);
    // results computed from heap operands
    JSBigInt* p = js_bigint_new_si64(ctx_, v);
    ASSERT_NE(p, nullptr);
    check(JS_CompactBigInt(ctx_, p), v);
    p = js_bigint_add(ctx_, js_bigint_set_si64(&buf1, v / 2),
                      js_bigint_set_si64(&buf2, v - v / 2), 0);
    ASSERT_NE(p, nullptr);
    check(JS_CompactBigInt(ctx_, p), v);
  }

  LEPUSValue max_uint64 = LEPUS_NewBigUint64(ctx_, UINT64_MAX);
  EXPECT_EQ(LEPUS_VALUE_GET_TAG(max_uint64), LEPUS_TAG_BIG_INT);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, max_uint64);
}

// A function read from a snapshot has no source text, so toString must return
// the NativeFunction syntax: 'function', an optional accessor and name, then
// '() { [native code] }'. It has no async or generator form, and a name that
// isn't an IdentifierName or a computed key is left out.
TEST_F(CommonQjsTest, FunctionToStringWithoutSourceIsNativeFunction) {
  HandleScope scope(ctx_);
  const char* source = R"(
    const native = name => 'function ' + name + '() {\n    [native code]\n}';
    async function asyncFn() {}
    function* gen() {}
    async function* asyncGen() {}
    const obj = {
      async method() {},
      *genMethod() {},
      [Symbol.iterator]() {},
      get value() { return 1; },
      'a b'() {},
    };
    class Private {
      static #hidden() {}
      static hidden() { return Private.#hidden; }
    }
    function renamed() {}
    Object.defineProperty(renamed, 'name', { value: 42 });
    Assert(String(asyncFn) === native('asyncFn'));
    Assert(String(gen) === native('gen'));
    Assert(String(asyncGen) === native('asyncGen'));
    Assert(String(obj.method) === native('method'));
    Assert(String(obj.genMethod) === native('genMethod'));
    Assert(String(obj[Symbol.iterator]) === native('[Symbol.iterator]'));
    Assert(String(Object.getOwnPropertyDescriptor(obj, 'value').get) ===
           native('get value'));
    Assert(String(obj['a b']) === native(''));
    Assert(String(Private.hidden()) === native(''));
    Assert(String(renamed) === native(''));
    Assert(String(() => {}) === native(''));
  )";
  auto bytecode =
      LEPUS_Eval(ctx_, source, strlen(source), "native-function-snapshot.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(bytecode));
  scope.PushHandle(&bytecode, HANDLE_TYPE_LEPUS_VALUE);
  size_t snapshot_size = 0;
  auto* snapshot = LEPUS_WriteObject(ctx_, &snapshot_size, bytecode,
                                     LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(snapshot, nullptr);
  scope.PushHandle(&snapshot, HANDLE_TYPE_HEAP_OBJ);
  auto loaded =
      LEPUS_ReadObject(ctx_, snapshot, snapshot_size, LEPUS_READ_OBJ_BYTECODE);
  ASSERT_FALSE(LEPUS_IsException(loaded)) << js_get_exception_string(ctx_);
  scope.PushHandle(&loaded, HANDLE_TYPE_LEPUS_VALUE);
  auto ret = LEPUS_EvalFunction(ctx_, loaded, ctx_->global_obj);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, bytecode);
    LEPUS_FreeValue(ctx_, ret);
    lepus_free(ctx_, snapshot);
  }
}

TEST_F(CommonQjsTest, GlobalWriteFlagTwoCreatesMissingBinding) {
  LEPUSAtom atom = LEPUS_NewAtom(ctx_, "legacyGlobalWrite");
  HandleScope scope(ctx_);
  scope.PushLEPUSAtom(atom);
  ASSERT_GE(LEPUS_SetGlobalVar(ctx_, atom, LEPUS_NewInt32(ctx_, 42), 2), 0);
  LEPUSValue stored = LEPUS_GetGlobalVar(ctx_, atom, 0);
  scope.PushHandle(&stored, HANDLE_TYPE_LEPUS_VALUE);
  ASSERT_TRUE(LEPUS_IsNumber(stored));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(stored), 42);
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, stored);
    LEPUS_FreeAtom(ctx_, atom);
  }
}

TEST_F(CommonQjsTest, ClosureExistingFrameSurvivesGC) {
  auto collect = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "collect", collect),
            0);
  const char* source = R"(
    var retainedClosures = [];
    function captureAcrossGC(first, second) {
      let left = { value: first };
      let right = { value: second };
      const readLeft = () => left.value;
      if (first % 16 === 0) collect();
      const readRight = () => right.value;
      const readSecond = () => second;
      retainedClosures.push([readLeft, readRight, readSecond]);
      if (first % 16 === 0) collect();
      Assert(readLeft() === first && readRight() === second);
      Assert(readSecond() === second);
    }
    for (let i = 0; i < 512; ++i) captureAcrossGC(i, i + 1);
    collect();
    for (let i = 0; i < retainedClosures.length; ++i) {
      Assert(retainedClosures[i][0]() === i);
      Assert(retainedClosures[i][1]() === i + 1);
      Assert(retainedClosures[i][2]() === i + 1);
    }
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "closures-gc.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ClosurePrototypeDescriptorSharing) {
  const char* source = R"(
    function makeConstructor(value) {
      return function Constructor() { this.value = value; };
    }
    var firstConstructor = makeConstructor(1);
    var secondConstructor = makeConstructor(2);
    var replacedConstructor = makeConstructor(3);
    var frozenConstructor = makeConstructor(4);
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "prototype-sharing.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  if (ctx_->gc_enable) {
    auto first =
        LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "firstConstructor");
    HandleScope scope(ctx_, &first, HANDLE_TYPE_LEPUS_VALUE);
    auto second =
        LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "secondConstructor");
    auto* first_obj = LEPUS_VALUE_GET_OBJ(first);
    auto* second_obj = LEPUS_VALUE_GET_OBJ(second);
    ASSERT_EQ(get_shape_prop(first_obj->shape)[2].flags & LEPUS_PROP_TMASK,
              LEPUS_PROP_AUTOINIT);
    ASSERT_EQ(get_shape_prop(second_obj->shape)[2].flags & LEPUS_PROP_TMASK,
              LEPUS_PROP_AUTOINIT);
    EXPECT_EQ(js_property_gc_get_autoinit(&first_obj->gc_prop[2]),
              ctx_->function_proto_autoinit);
    EXPECT_EQ(js_property_gc_get_autoinit(&second_obj->gc_prop[2]),
              ctx_->function_proto_autoinit);
  }
  LEPUS_RunGC(rt_);
  const char* verify = R"(
    Assert(firstConstructor !== secondConstructor);
    Assert(firstConstructor.prototype !== secondConstructor.prototype);
    Assert(firstConstructor.prototype.constructor === firstConstructor);
    Assert(secondConstructor.prototype.constructor === secondConstructor);
    firstConstructor.prototype.onlyFirst = 9;
    Assert(secondConstructor.prototype.onlyFirst === undefined);
    Assert(new firstConstructor().value === 1);
    Assert(new secondConstructor().value === 2);
    const replacement = { replacement: true };
    replacedConstructor.prototype = replacement;
    Assert(Object.getPrototypeOf(new replacedConstructor()) === replacement);
    Assert(secondConstructor.prototype.replacement === undefined);
    Object.freeze(frozenConstructor);
    Assert(new frozenConstructor().value === 4);
    Assert(frozenConstructor.prototype.constructor === frozenConstructor);
    Assert(!Object.getOwnPropertyDescriptor(frozenConstructor, 'prototype').writable);
    const descriptor = Object.getOwnPropertyDescriptor(secondConstructor, 'prototype');
    Assert(descriptor.writable && !descriptor.configurable && !descriptor.enumerable);
  )";
  ret = LEPUS_Eval(ctx_, verify, strlen(verify), "prototype-sharing-verify.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, ClosurePrototypeDescriptorSlowPath) {
#ifdef ENABLE_COMPATIBLE_MM
  if (!ctx_->gc_enable) GTEST_SKIP();
  const char* source = "(function SlowConstructor() {})";
  auto original = LEPUS_Eval(ctx_, source, strlen(source), "slow-prototype.js",
                             LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(original));
  HandleScope scope(ctx_, &original, HANDLE_TYPE_LEPUS_VALUE);
  auto* bytecode = LEPUS_VALUE_GET_OBJ(original)->u.func.function_bytecode;
  auto function = js_closure_gc_slowpath(ctx_, bytecode, nullptr, nullptr);
  ASSERT_FALSE(LEPUS_IsException(function));
  scope.PushHandle(&function, HANDLE_TYPE_LEPUS_VALUE);
  EXPECT_EQ(
      js_property_gc_get_autoinit(&LEPUS_VALUE_GET_OBJ(function)->gc_prop[2]),
      ctx_->function_proto_autoinit);
  LEPUS_RunGC(rt_);
  auto prototype = LEPUS_GetProperty(ctx_, function, JS_ATOM_prototype);
  ASSERT_FALSE(LEPUS_IsException(prototype));
  scope.PushHandle(&prototype, HANDLE_TYPE_LEPUS_VALUE);
  auto constructor = LEPUS_GetProperty(ctx_, prototype, JS_ATOM_constructor);
  ASSERT_FALSE(LEPUS_IsException(constructor));
  EXPECT_EQ(LEPUS_VALUE_GET_OBJ(constructor), LEPUS_VALUE_GET_OBJ(function));
#endif
}

TEST_F(CommonQjsTest, ClosurePrototypeDescriptorRootedAcrossContexts) {
  for (int i = 0; i < 3; ++i) {
    SCOPED_TRACE(i);
    LEPUS_RunGC(rt_);
    const char* source = R"(
      (function() {
        const first = function First() {};
        const second = function Second() {};
        if (first.prototype === second.prototype) throw new Error('shared prototype');
        if (first.prototype.constructor !== first) throw new Error('first constructor');
        if (second.prototype.constructor !== second) throw new Error('second constructor');
        return true;
      })()
    )";
    auto ret = LEPUS_Eval(ctx_, source, strlen(source), "prototype-gc.js",
                          LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_FALSE(LEPUS_IsException(ret));
    ASSERT_EQ(LEPUS_ToBool(ctx_, ret), 1);
    if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);

    auto* other = LEPUS_NewContext(rt_);
    ASSERT_NE(other, nullptr);
    if (ctx_->gc_enable) {
      EXPECT_NE(ctx_->function_proto_autoinit, other->function_proto_autoinit);
    }
    LEPUS_RunGC(rt_);
    ret = LEPUS_Eval(other, source, strlen(source), "other-prototype-gc.js",
                     LEPUS_EVAL_TYPE_GLOBAL);
    EXPECT_FALSE(LEPUS_IsException(ret));
    if (!LEPUS_IsException(ret)) EXPECT_EQ(LEPUS_ToBool(other, ret), 1);
    if (!other->gc_enable) LEPUS_FreeValue(other, ret);
    LEPUS_FreeContext(other);
  }
}

TEST_F(CommonQjsTest, ClosureAsyncFrameCaptures) {
  const char* source = R"(
    var asyncCaptures;
    var asyncFinished = false;
    var asyncFailure;
    async function makeAsyncCaptures(first, second) {
      let left = { value: first };
      let right = { value: second };
      const readLeft = () => left.value;
      const readRight = () => right.value;
      const readSecond = () => second;
      await Promise.resolve();
      const write = (value) => { right.value = value; second = value + 1; };
      return { readLeft, readRight, readSecond, write };
    }
    makeAsyncCaptures(10, 20).then(value => {
      asyncCaptures = value;
      asyncFinished = true;
    }, error => { asyncFailure = error; });
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "closures-async.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  LEPUS_RunGC(rt_);
  LEPUSContext* job_ctx;
  int result;
  while ((result = LEPUS_ExecutePendingJob(rt_, &job_ctx)) > 0) {
    LEPUS_RunGC(rt_);
  }
  ASSERT_EQ(result, 0);
  LEPUS_RunGC(rt_);
  const char* verify = R"(
    Assert(asyncFinished && asyncFailure === undefined);
    Assert(asyncCaptures.readLeft() === 10);
    Assert(asyncCaptures.readRight() === 20);
    Assert(asyncCaptures.readSecond() === 20);
    asyncCaptures.write(30);
    Assert(asyncCaptures.readRight() === 30);
    Assert(asyncCaptures.readSecond() === 31);
  )";
  ret = LEPUS_Eval(ctx_, verify, strlen(verify), "closures-async-verify.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, TestSetFunctionFilename) {
  if (ctx_->gc_enable) {
    return;
  }
  std::string test_filename = TEST_CASE_DIR "unit_test/demo_test.js";
  std::string new_filename = "newfilename_test.js";
  JSAtom filename_atom = LEPUS_NewAtom(ctx_, new_filename.c_str());
  size_t buf_len;
  uint8_t* buf = lepus_load_file(ctx_, &buf_len, test_filename.c_str());
  ASSERT_TRUE(buf);
  auto func = LEPUS_Eval(ctx_, reinterpret_cast<const char*>(buf), buf_len,
                         test_filename.c_str(), LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_TRUE(LEPUS_VALUE_IS_FUNCTION_BYTECODE(func));
  LEPUS_SetFuncFileName(ctx_, func, new_filename.c_str());
  auto ret = LEPUS_EvalFunction(ctx_, func, LEPUS_UNDEFINED);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  list_head* el;
  list_for_each(el, &ctx_->rt->obj_list) {
    LEPUSObject* p = list_entry(el, LEPUSObject, link);
    if (lepus_class_has_bytecode(p->class_id)) {
      ASSERT_TRUE(p->u.func.function_bytecode->has_debug);
      ASSERT_EQ(p->u.func.function_bytecode->debug.filename, filename_atom);
    }
  }
  LEPUS_FreeAtom(ctx_, filename_atom);
  lepus_free(ctx_, buf);
}

TEST_F(CommonQjsTest, StringToNumber) {
  std::string src = R"(
    Assert(Number("") == 0);
    Assert(Number("0") == 0);
    Assert(isNaN(Number("0x")));
    Assert(isNaN(Number("a")));
    Assert(isNaN(Number("+")));
    Assert(isNaN(Number("-")));
    
    Assert(isNaN(parseInt("")));
    Assert(parseInt("0") == 0);
    Assert(isNaN(parseInt("0x")));
    Assert(isNaN(parseInt("+")));
    Assert(isNaN(parseInt("-")));
    Assert(isNaN(parseInt("a")));
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);

  ASSERT_TRUE(!LEPUS_IsException(ret));
}

TEST_F(CommonQjsTest, FinalizationRegistryTest) {
  std::string src = R"(
   globalThis.obj = { data: "example" };

    globalThis.finalizationRegistry = new FinalizationRegistry((heldValue) => {
      console.log("Object has been garbage collected:", heldValue);
    });

    finalizationRegistry.register(obj, "some value");
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.length(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!LEPUS_IsGCMode(ctx_)) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, WeakRefTest) {
  std::string src = R"(
    globalThis.obj = { data: "example" };
    globalThis.wearef = new WeakRef(obj);
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_TRUE(!LEPUS_IsException(ret));
  if (!LEPUS_IsGCMode(ctx_)) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, NewclassID) {
  auto lama = [&](LEPUSRuntime* rt) {
    LEPUSClassID last_id = 0;
    for (int32_t i = 0; i < 100; ++i) {
      LEPUSClassID id = 0;
      id = LEPUS_NewClassID(&id);
      ASSERT_TRUE(id > last_id);
      last_id = id;
    }
  };
  std::thread t1(lama, rt_);
  std::thread t2(lama, rt_);
  t1.join();
  t2.join();
}

TEST_F(CommonQjsTest, NotAFunctionException) {
  struct TestCase {
    std::string src;
    std::string expected;
  } cases[] = {{"results(arr)", "results is not a function"},
               {"arr.findFirst(function (kvalue) {results.push(kvalue)})",
                "arr.findFirst is not a function"},
               {"arr.length(results)", "arr.length is not a function"},
               {"arr[2](results)", "arr[2] is not a function"},
               {"const Car = 1; new Car()", "Car is not a function"},
               {"String.notAFunction`primjs{results}`",
                "String.notAFunction is not a function"},
               {R"(class TestCase {
                    constructor(input, digit, expected) {
                      this.input = input;
                      this.digit = digit;
                      this.expected = expected;
                      results();
                    }
                  }
                let testcases = [
                  new TestCase(123456, 2, "1.23e+5"),
                  new TestCase(123456, undefined, "1.23456e+5"),
                ];)",
                "results is not a function"}};

  std::string src = R"(var arr = ["Shoes", "Car", "Bike"]; var results = [];)";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  for (const auto& test : cases) {
    ret = LEPUS_Eval(ctx_, test.src.c_str(), test.src.size(), "test.js",
                     LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_TRUE(LEPUS_IsException(ret));
    auto exception_val = LEPUS_GetException(ctx_);
    HandleScope block_scope{ctx_, &exception_val, HANDLE_TYPE_LEPUS_VALUE};
    auto msg_val = LEPUS_ToString(ctx_, exception_val);
    block_scope.PushHandle(&msg_val, HANDLE_TYPE_LEPUS_VALUE);
    const char* c_str = LEPUS_ToCString(ctx_, msg_val);
    std::string str(c_str);
    ASSERT_TRUE(str.find(test.expected) != std::string::npos);
    if (!ctx_->gc_enable) {
      LEPUS_FreeValue(ctx_, exception_val);
      LEPUS_FreeValue(ctx_, msg_val);
      LEPUS_FreeCString(ctx_, c_str);
    }
  }
}

TEST_F(CommonQjsTest, BigIntOverFlow) {
  std::string src = R"(
    const len = 79536432;
    console.log("Creating string of length " + len);
    let digits = '1'.repeat(len);
    console.log("String created. Calling BigInt().");
    let b = BigInt(digits); // Radix 10
    console.log("BigInt created.");
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, SetArrayLengthUAF) {
  std::string src = R"(
    let a = [0];
    let l = {
      valueOf: function () {
        a["x"] = "y";
        return 1;
      },
    };
    a.length = l;
  )";

  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FindNameInfoNPE) {
  std::string src = R"(
    {
      class Outer {
        #a() {
          return "Outer";
        }
        a() {
          return this.#a();
        }
        test() {
          return class {
            static #a() {
              return "Inner";
            }
            static a() {
              return this.#a();
            }
            b = undefined();
          };
        }
      }
      const obj = new Outer();
      const C = obj.test();
      obj.a.call(new C());
    }

  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, GeneratorYieldStarReentryNext) {
  std::string src = R"(
    var gen;
    var caught = false;
    var delegate = {
      [Symbol.iterator]() { return this; },
      next() {
        try { gen.next(); }
        catch (e) { if (e instanceof TypeError) caught = true; }
        return { value: 1, done: true };
      }
    };
    function* g() { return yield* delegate; }
    gen = g();
    var result = gen.next();
    if (!caught) throw new Error("reentry via next() should throw TypeError");
    if (result.value !== 1) throw new Error("value mismatch: " + result.value);
    if (result.done !== true) throw new Error("done mismatch");
  )";
  RegisterAssert(ctx_);
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, GeneratorYieldStarReentryReturn) {
  std::string src = R"(
    var gen;
    var caught = false;
    var delegate = {
      [Symbol.iterator]() { return this; },
      next() { return { value: 10, done: false }; },
      return(v) {
        try { gen.return("inner"); }
        catch (e) { if (e instanceof TypeError) caught = true; }
        return { value: v, done: true };
      }
    };
    function* g() { yield* delegate; }
    gen = g();
    gen.next();
    var result = gen.return("outer");
    if (!caught) throw new Error("reentry via return() should throw TypeError");
    if (result.value !== "outer") throw new Error("value mismatch: " + result.value);
    if (result.done !== true) throw new Error("done mismatch");
  )";
  RegisterAssert(ctx_);
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, GeneratorYieldStarReentryThrow) {
  std::string src = R"(
    var gen;
    var caught = false;
    var delegate = {
      [Symbol.iterator]() { return this; },
      next() { return { value: 20, done: false }; },
      throw(e) {
        try { gen.throw(new Error("inner")); }
        catch (err) { if (err instanceof TypeError) caught = true; }
        return { value: 30, done: true };
      }
    };
    function* g() { return yield* delegate; }
    gen = g();
    gen.next();
    var result = gen.throw(new Error("outer"));
    if (!caught) throw new Error("reentry via throw() should throw TypeError");
    if (result.value !== 30) throw new Error("value mismatch: " + result.value);
    if (result.done !== true) throw new Error("done mismatch");
  )";
  RegisterAssert(ctx_);
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, GeneratorYieldStarReentryDoneGetter) {
  std::string src = R"(
    var gen;
    var caught = false;
    var callCount = 0;
    var delegate = {
      [Symbol.iterator]() { return this; },
      next() {
        callCount++;
        if (callCount === 1) {
          return {
            get done() {
              try { gen.next(); }
              catch (e) { if (e instanceof TypeError) caught = true; }
              return false;
            },
            value: 42
          };
        }
        return { value: 99, done: true };
      }
    };
    function* g() { yield* delegate; }
    gen = g();
    gen.next();
    if (!caught) throw new Error("reentry via done getter should throw TypeError");
  )";
  RegisterAssert(ctx_);
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, GeneratorYieldStarNormalOperation) {
  std::string src = R"(
    function* inner() { yield 1; yield 2; return 3; }
    function* outer() { var r = yield* inner(); return r; }
    var g = outer();
    var a = g.next();
    if (a.value !== 1 || a.done !== false) throw new Error("first yield failed");
    var b = g.next();
    if (b.value !== 2 || b.done !== false) throw new Error("second yield failed");
    var c = g.next();
    if (c.value !== 3 || c.done !== true) throw new Error("return value failed");
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonStringifyBigIntPreservesSignedness) {
#if JS_LIMB_BITS != 64
  GTEST_SKIP() << "JSON int64 extension requires 64-bit BigInt limbs";
#endif
  const char* source = R"(
    const values = [
      -1n, -123n, -9007199254740993n, -9223372036854775808n,
      0n, 1n, 9007199254740993n, 9223372036854775807n,
      9223372036854775808n, 18446744073709551615n
    ];
    for (const value of values) {
      const expected = JSON.stringify(Number(value));
      if (JSON.stringify(value) !== expected ||
          JSON.stringify([value]) !== '[' + expected + ']' ||
          JSON.stringify({value}) !== '{"value":' + expected + '}') {
        throw new Error('incorrect BigInt serialization: ' + value);
      }
    }
    for (const value of [-9223372036854775809n, 18446744073709551616n]) {
      let rejected = false;
      try { JSON.stringify(value); } catch (e) { rejected = e instanceof TypeError; }
      if (!rejected) throw new Error('accepted out-of-range BigInt: ' + value);
    }
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-bigint-sign.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonStringifyOrdersLargeArrayIndices) {
  const char* source = R"(
    function check(object, expected) {
      if (JSON.stringify(object) !== expected) {
        throw new Error('incorrect key order: ' + JSON.stringify(object));
      }
      if (JSON.stringify(object, (key, value) => value) !== expected) {
        throw new Error('inconsistent replacer key order');
      }
    }
    for (const key of ['2147483647', '2147483648', '4294967294']) {
      const object = {a: 1};
      object[key] = 2;
      check(object, '{"' + key + '":2,"a":1}');
    }
    const object = {a: 1};
    object['4294967294'] = 2;
    object['2147483648'] = 3;
    check(object, '{"2147483648":3,"4294967294":2,"a":1}');
    for (const key of ['4294967295', '4294967296', '02147483648', '-0']) {
      const object = {a: 1};
      object[key] = 2;
      check(object, '{"a":1,"' + key + '":2}');
    }
  )";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-index-order.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseRejectsNonJsonNumbers) {
  const char* source = R"JS(
    const rejected = [
      "0x10", "0X1F", "-0x10", "0b11", "0o17", "1_000", "0.0_1", "1.", "1.e5",
      "-.5", ".5", "01", "-01", "00", "09.5", "-", "--1", "+1", "- 1", "-\n1",
      "-/**/1", "-//\n1", "1e", "1e+", "1.5e", "1.5e-", "1n", "0n", "-3n",
      "999999999999999999n", "1.5n", "NaN", "Infinity", "-Infinity", "1 2",
      "1/**/", "1\0"
    ];
    for (const text of rejected) {
      for (const input of [text, "[" + text + "]", "{\"a\":" + text + "}",
                           "[1.5," + text + "]", "[[], " + text + " ]"]) {
        let error;
        try { JSON.parse(input); } catch (e) { error = e; }
        if (!(error instanceof SyntaxError)) {
          throw new Error("accepted " + JSON.stringify(input));
        }
      }
    }

    const accepted = [
      "0", "-0", "-0.0", "0.0", "0e5", "0E-5", "-0e1", "7", "-7", "10", "1.0",
      "999999999", "-999999999", "1000000000", "2147483647", "2147483648",
      "-2147483648", "-2147483649", "4294967296", "9007199254740993", "0.1",
      "-0.5", "1E5", "1e+5", "12.5e-3", "1e21", "1e400", "-1e400", "1e-400",
      "-1e-400", "5e-324", "1.7976931348623157e308",
      "123456789012345678901234567890", "0." + "0".repeat(100) + "125",
      "1" + "0".repeat(100) + ".5e-90"
    ];
    for (const text of accepted) {
      const expected = Number(text);
      if (!Object.is(JSON.parse(text), expected) ||
          !Object.is(JSON.parse(" \t\r\n" + text + " \t\r\n"), expected) ||
          !Object.is(JSON.parse("[" + text + "]")[0], expected) ||
          !Object.is(JSON.parse("[" + text + " ,1]")[0], expected) ||
          !Object.is(JSON.parse("{\"a\":" + text + "}").a, expected)) {
        throw new Error("wrong value for " + text);
      }
    }
  )JS";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-numbers.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseKeepsNulCharacters) {
  const char* source = R"JS(
    Assert(JSON.parse(JSON.stringify("a\0b")) === "a\0b");
    Assert(JSON.parse('"\\u0000"') === "\0");
    Assert(JSON.parse('["x\\u0000y"]')[0] === "x\0y");
    Assert(JSON.parse('"\u4e2d\\u0000\u6587"') === "\u4e2d\0\u6587");

    const object = JSON.parse(
        '{"k\\u0000a":1,"k\\u0000b":{"k":"v\\u0000w"},"k":2,"\\u0000":3}');
    Assert(Object.keys(object).join() === "k\0a,k\0b,k,\0");
    Assert(object["k\0a"] === 1);
    Assert(object["k\0b"].k === "v\0w");
    Assert(object.k === 2);
    Assert(object["\0"] === 3);

    const seen = [];
    JSON.parse('{"k\\u0000a":"v\\u0000w"}', (key, value) => {
      seen.push(key, value);
      return value;
    });
    Assert(seen[0] === "k\0a" && seen[1] === "v\0w");

    for (const input of ['"a\0b"', '{"a\0b":1}', '"a"\0', '\0', '']) {
      let error;
      try { JSON.parse(input); } catch (e) { error = e; }
      Assert(error instanceof SyntaxError);
    }
  )JS";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-nul.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseAcceptsLoneSurrogates) {
  const char* source = R"JS(
    function escape(text) {
      let result = "";
      for (let i = 0; i < text.length; i++) {
        result += "\\u" + text.charCodeAt(i).toString(16).padStart(4, "0");
      }
      return result;
    }
    const units = ["\ud800", "\udbff", "\udc00", "\udfff", "a", "\u00e9",
                   "\u4e2d", "\ud83d\ude00"];
    for (const a of units) {
      for (const b of units) {
        for (const c of units) {
          const text = a + b + c;
          // Escaped by JSON.stringify, all escaped, not escaped and mixed.
          Assert(JSON.parse(JSON.stringify(text)) === text);
          Assert(JSON.parse('"' + escape(text) + '"') === text);
          Assert(JSON.parse('"' + text + '"') === text);
          Assert(JSON.parse('"' + escape(a) + b + escape(c) + '"') === text);
          Assert(JSON.parse('"' + a + escape(b) + c + '"') === text);
          const object = JSON.parse('{"' + escape(text) + '":["' + text + '"]}');
          Assert(Object.keys(object)[0] === text && object[text][0] === text);
        }
      }
    }
    Assert(JSON.parse('"\\ud83d\\u0041"') === "\ud83dA");
    Assert(JSON.parse('"\\ud83d\\n"') === "\ud83d\n");
    Assert(JSON.parse('"\\uD83D\\uDE00"') === "\ud83d\ude00");

    for (const input of ['"\\ud83d', '"\\ud83d\\', '"\\ud83d\\"', '"\\ud83d\\u"',
                         '"\\ud83d\\u', '"\\ud83d\\u1', '"\\ud83d\\ude0',
                         '"\\ud83d\\ude0"', '"\\ud83d\\ug000"', '"\\ud83"']) {
      let error;
      try { JSON.parse(input); } catch (e) { error = e; }
      Assert(error instanceof SyntaxError);
    }
  )JS";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-surrogates.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonStringifyIgnoresArrayPrototypeIndices) {
  const char* source = R"JS(
    let calls = 0;
    const accessor = {
      get() { calls++; },
      set(value) { calls++; },
      configurable: true
    };
    const readonly = { value: 1, writable: false, configurable: true };
    function withIndices(descriptor, callback) {
      for (let i = 0; i < 4; i++) {
        Object.defineProperty(Array.prototype, i, descriptor);
      }
      try {
        return callback();
      } finally {
        for (let i = 0; i < 4; i++) delete Array.prototype[i];
      }
    }

    const flat = { a: 1, b: 2, c: 3 };
    const nested = { a: { b: [1, [2, { c: { d: 3 } }]] }, e: [] };
    const list = ["c", "a", "c", "b"];
    const circular = { a: [] };
    circular.a.push({ circular });
    for (const descriptor of [accessor, readonly]) {
      withIndices(descriptor, () => {
        Assert(JSON.stringify(flat) === '{"a":1,"b":2,"c":3}');
        Assert(JSON.stringify(flat, list) === '{"c":3,"a":1,"b":2}');
        Assert(JSON.stringify([flat], list) === '[{"c":3,"a":1,"b":2}]');
        Assert(JSON.stringify(nested) ===
               '{"a":{"b":[1,[2,{"c":{"d":3}}]]},"e":[]}');
        Assert(JSON.stringify(nested, (key, value) => value) ===
               '{"a":{"b":[1,[2,{"c":{"d":3}}]]},"e":[]}');
        Assert(JSON.stringify([[flat]], list, 1) ===
               '[\n [\n  {\n   "c": 3,\n   "a": 1,\n   "b": 2\n  }\n ]\n]');
        let error;
        try { JSON.stringify(circular); } catch (e) { error = e; }
        Assert(error instanceof TypeError);
      });
    }
    Assert(calls === 0);

    // The same object may appear more than once if it is not circular.
    Assert(JSON.stringify([flat, [flat], { flat }], ["flat", "a"]) ===
           '[{"a":1},[{"a":1}],{"flat":{"a":1}}]');
  )JS";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "json-setters.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, LepusParseJsonMatchesJsonParse) {
  const char* rejected[] = {"2n",        "[3n,4n]", "-3n",         "0x10",
                            "1.",        ".5",      "[1/**/]",     "//\n1",
                            "\"\\x41\"", "\"\\v\"", "\"\\u{41}\"", "'a'"};
  for (const char* input : rejected) {
    LEPUSValue parsed =
        LEPUS_ParseJSON(ctx_, input, strlen(input), "test.json");
    EXPECT_TRUE(LEPUS_IsException(parsed)) << input;
    LEPUSValue error = LEPUS_GetException(ctx_);
    EXPECT_TRUE(LEPUS_IsError(ctx_, error)) << input;
    if (!ctx_->gc_enable) {
      LEPUS_FreeValue(ctx_, error);
      LEPUS_FreeValue(ctx_, parsed);
    }
  }

  // The length decides where the text ends, not the first NUL character.
  const char nul[] = "[1]\0";
  LEPUSValue parsed = LEPUS_ParseJSON(ctx_, nul, sizeof(nul) - 1, "test.json");
  EXPECT_TRUE(LEPUS_IsException(parsed));
  LEPUSValue error = LEPUS_GetException(ctx_);
  EXPECT_TRUE(LEPUS_IsError(ctx_, error));
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, error);
    LEPUS_FreeValue(ctx_, parsed);
  }

  const char* input =
      R"({"a\u0000b":"x\u0000y","c":["\ud800",1.5,-0,1e3,true,null,{}]})";
  LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
  parsed = LEPUS_ParseJSON(ctx_, input, strlen(input), "test.json");
  ASSERT_FALSE(LEPUS_IsException(parsed)) << js_get_exception_string(ctx_);
  LEPUS_SetPropertyStr(ctx_, global, "parsed", parsed);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, global);

  const char* source = R"JS(
    Assert(Object.keys(parsed).join() === "a\0b,c");
    Assert(parsed["a\0b"] === "x\0y");
    Assert(parsed.c.length === 7);
    Assert(parsed.c[0] === "\ud800");
    Assert(parsed.c[1] === 1.5);
    Assert(Object.is(parsed.c[2], -0));
    Assert(parsed.c[3] === 1000);
    Assert(parsed.c[4] === true);
    Assert(parsed.c[5] === null);
    Assert(Object.keys(parsed.c[6]).length === 0);
  )JS";
  auto ret = LEPUS_Eval(ctx_, source, strlen(source), "parse-json-api.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, NonAsciiNamesDoNotMatchLatin1Atoms) {
  // The UTF-8 bytes of "\u00e9" and "\u4e2d" are the characters of
  // "\u00c3\u00a9" and "\u00e4\u00b8\u00ad". Create these atoms first.
  const char* setup = R"JS(
    globalThis.latin1 = {"\u00c3\u00a9": 1, "\u00e4\u00b8\u00ad": 1};
  )JS";
  auto ret = LEPUS_Eval(ctx_, setup, strlen(setup), "atoms.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);

  LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
  LEPUSValue latin1 = LEPUS_GetPropertyStr(ctx_, global, "latin1");
  LEPUSValue value = LEPUS_GetPropertyStr(ctx_, latin1, "\xc3\xa9");
  EXPECT_TRUE(LEPUS_IsUndefined(value));
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, value);
    LEPUS_FreeValue(ctx_, latin1);
  }

  const char* input = "{\"\xc3\xa9\":2,\"\xe4\xb8\xad\":3}";
  LEPUSValue parsed = LEPUS_ParseJSON(ctx_, input, strlen(input), "test.json");
  ASSERT_FALSE(LEPUS_IsException(parsed)) << js_get_exception_string(ctx_);
  LEPUS_SetPropertyStr(ctx_, global, "parsed", parsed);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, global);

  const char* source = R"JS(
    function check(obj) {
      Assert(Object.keys(obj).join() === "\u00e9,\u4e2d");
      Assert(obj["\u00e9"] === 2 && obj["\u4e2d"] === 3);
    }
    check(parsed);
    check(JSON.parse('{"\u00e9":2,"\u4e2d":3}'));
    (0, eval)("var \u00e9 = 4;");
    Assert(globalThis["\u00e9"] === 4);
    Assert(!("\u00c3\u00a9" in globalThis));
  )JS";
  ret = LEPUS_Eval(ctx_, source, strlen(source), "non-ascii-names.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseErrorAfterNumberNoLeak) {
  // Verify error path: parse a number then hit a trailing comma.
  std::string src = R"(
    var caught = false;
    try {
      JSON.parse("[1.5, ]");
    } catch (e) {
      caught = true;
    }
    if (!caught) throw new Error("should have thrown on trailing comma");
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseErrorMidArrayAfterNumbers) {
  // Verify error path: multiple numbers parsed, then invalid content.
  std::string src = R"(
    var caught = false;
    try {
      JSON.parse("[1.5, 2e3, 3 invalid");
    } catch (e) {
      caught = true;
    }
    if (!caught) throw new Error("should have thrown on invalid content");
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseErrorAfterDocumentEnd) {
  // Verify error path: valid number followed by unexpected trailing content.
  std::string src = R"(
    var caught = false;
    try {
      JSON.parse("42 extra");
    } catch (e) {
      caught = true;
    }
    if (!caught) throw new Error("should have thrown on trailing content");
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseNormalNumbersNoRegression) {
  // Verify regular JSON parsing is unaffected by the fix.
  std::string src = R"(
    var obj = JSON.parse('{"a": 1, "b": 2.5, "c": -3, "d": [0, 1e10]}');
    if (obj.a !== 1) throw new Error("a mismatch");
    if (obj.b !== 2.5) throw new Error("b mismatch");
    if (obj.c !== -3) throw new Error("c mismatch");
    if (obj.d[0] !== 0) throw new Error("d[0] mismatch");
    if (obj.d[1] !== 1e10) throw new Error("d[1] mismatch");
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseRepeatedCallsNoCumulativeLeak) {
  // Stress test: repeated parse to catch cumulative leaks.
  std::string src = R"(
    for (var i = 0; i < 1000; i++) {
      var r = JSON.parse('[' + i + '.5,"v\\u0000' + i + '",{"k\\u0000' + i + '":1}]');
      if (r[0] !== i + 0.5) throw new Error("mismatch at " + i);
      if (r[1] !== "v\0" + i) throw new Error("wrong string at " + i);
      if (r[2]["k\0" + i] !== 1) throw new Error("wrong key at " + i);
    }
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, JsonParseRepeatedErrorsNoCumulativeLeak) {
  // Stress test: repeated parse failures to catch error-path leaks.
  std::string src = R"(
    for (var i = 0; i < 1000; i++) {
      for (var input of ['[' + i + '.5, ]', '["a' + i + '",{"k":' + i + 'n}]',
                         '[{"a":"' + i + '"}, -.5]']) {
        try {
          JSON.parse(input);
        } catch (e) {
          continue;
        }
        throw new Error("accepted " + input);
      }
    }
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, AsyncGeneratorStaleReactionNoUAF) {
  // Bug #4: An async generator's await reaction could fire after the generator
  // was reentrantly completed, writing into freed frame memory. The fix checks
  // state != EXECUTING and returns early. This test verifies no crash/assert.
  std::string src = R"(
    var resolved = false;
    var error = null;

    async function* gen() {
      await Promise.resolve(1);
      await Promise.resolve(2);
      await Promise.resolve(3);
      return "done";
    }

    var it = gen();
    // Start - suspends on first await
    it.next();
    // Reentrantly complete while await reactions are queued
    it.return("early");
    it.return("again");
    // If we reach here without crash/assert, the fix works
    resolved = true;
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);

  // Drain microtask/promise job queue — stale reactions fire here
  LEPUSContext* ctx1;
  while (LEPUS_ExecutePendingJob(rt_, &ctx1) > 0) {
  }

  // Verify the script completed without crash
  LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
  LEPUSValue resolved_val = LEPUS_GetPropertyStr(ctx_, global, "resolved");
  EXPECT_TRUE(LEPUS_ToBool(ctx_, resolved_val));
  if (!ctx_->gc_enable) {
    LEPUS_FreeValue(ctx_, resolved_val);
    LEPUS_FreeValue(ctx_, global);
  }
}

TEST_F(CommonQjsTest, FastArrayShrinkFinalizationReentrancyNoUAF) {
  // Bug: set_array_length's fast-array shrink loop called LEPUS_FreeValue
  // before updating p->u.array.count. If FreeValue triggers a
  // FinalizationRegistry cleanup callback that shrinks the same array,
  // the outer loop uses a stale count and double-frees slots.
  // The fix moves count update before the free loop.
  std::string src = R"(
    var arr = new Array(4);
    var witness = 0;

    // Create objects registered with FinalizationRegistry
    var fr = new FinalizationRegistry(function(held) {
      // This callback fires synchronously during FreeValue in RC mode.
      // Before the fix, arr.length was still the old value here,
      // so shrinking again would double-free.
      if (arr.length > 0) {
        arr.length = 0;
      }
      witness++;
    });

    for (var i = 0; i < 4; i++) {
      var obj = { idx: i };
      fr.register(obj, i);
      arr[i] = obj;
    }
    // Drop all other references so array holds the only ref
    obj = undefined;

    // Trigger the shrink — this should not crash/double-free
    arr.length = 0;

    // If we reach here without crash, the fix works
    witness = witness;  // keep alive
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FastArrayDeleteLastFinalizationReentrancyNoUAF) {
  // Same reentrancy issue but via delete of the last element.
  std::string src = R"(
    var arr = [null, null];
    var fr = new FinalizationRegistry(function(held) {
      // Nested shrink via length assignment during finalizer
      arr.length = 0;
    });

    var target = { x: 1 };
    fr.register(target, "t");
    arr[1] = target;
    target = undefined;

    // Delete last element triggers FreeValue -> finalizer -> nested shrink
    delete arr[1];

    // Should not crash
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FastArrayShrinkFinalizerPushNoLeak) {
  // Verify no crash/leak when FinalizationRegistry callback pushes onto the
  // same array during shrink. Before the snapshot fix, count was overwritten
  // after the callback returned, orphaning the pushed element.
  std::string src = R"(
    var arr = new Array(2);
    var pushed_obj = { alive: true };
    var fr = new FinalizationRegistry(function(held) {
      arr.push(pushed_obj);
    });

    var target = { x: 1 };
    fr.register(target, "t");
    arr[0] = target;
    arr[1] = { y: 2 };
    target = undefined;

    // Trigger the shrink — should not crash regardless of whether
    // the finalizer fires synchronously or asynchronously
    arr.length = 0;
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FastArrayShrinkFinalizerAssignSlotNoUAF) {
  // Verify that a finalizer assigning to a slot doesn't cause UAF.
  // Before snapshot fix, FreeValue read from values[i] which the callback
  // could have overwritten with a new object, causing wrong-object release.
  std::string src = R"(
    var arr = new Array(3);
    var replacement = { replaced: true };
    var holder = replacement;

    var fr = new FinalizationRegistry(function(held) {
      arr.length = 2;
      arr[0] = replacement;
      arr[1] = replacement;
    });

    var victim = { v: 1 };
    fr.register(victim, "v");
    arr[0] = victim;
    arr[1] = { b: 2 };
    arr[2] = { c: 3 };
    victim = undefined;

    // Should not crash regardless of finalizer timing
    arr.length = 0;
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, FastArrayDeleteLastFinalizerPushNoLeak) {
  // Verify delete-last + finalizer push doesn't leak the pushed value.
  // delete arr[2] reduces count to 2 but length stays 3.
  // Verify delete-last + finalizer push doesn't crash.
  std::string src = R"(
    var arr = [null, null, null];
    var pushed = { keep: true };
    var fr = new FinalizationRegistry(function(held) {
      arr.push(pushed);
    });

    var target = { x: 1 };
    fr.register(target, "t");
    arr[2] = target;
    target = undefined;

    // Should not crash regardless of finalizer timing
    delete arr[2];
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, CopyWithinFinalizationReentrancyNoUAF) {
  if (ctx_->gc_enable) GTEST_SKIP();
  const char* source = R"(
    (function () {
      var arr = [];
      for (var i = 0; i < 16; i++) arr[i] = { id: i };
      var witness = 0;
      var fr = new FinalizationRegistry(function () {
        if (arr.length > 1) arr.length = 1;
        witness++;
      });
      (function () {
        var victim = { id: -1 };
        fr.register(victim, "held");
        arr[0] = victim;
      })();
      arr.copyWithin(0, 8);
      drainJobs();
      return witness === 1 && arr.length === 1;
    })()
  )";
  LEPUSValue ret = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                              LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  EXPECT_TRUE(LEPUS_ToBool(ctx_, ret));
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, CopyWithinFinalizationReentrancyCopiesEveryIndex) {
  if (ctx_->gc_enable) GTEST_SKIP();
  const char* source = R"(
    (function () {
      function dump(a) {
        var cells = [];
        for (var i = 0; i < a.length; i++) {
          cells.push((i in a) ? String(a[i]) : "<hole>");
        }
        return "len=" + a.length + "[" + cells.join(",") + "]";
      }
      var fired = 0;
      var registries = [];
      function armReentry(arr, index, onDrop) {
        var fr = new FinalizationRegistry(function () {
          fired++;
          onDrop();
        });
        registries.push(fr);
        (function () {
          var victim = {};
          fr.register(victim, "held");
          arr[index] = victim;
        })();
      }

      var fwd = [null, 1, 2, 3];
      armReentry(fwd, 0, function () { if (fwd.length > 2) fwd.length = 2; });
      fwd.copyWithin(0, 2);

      var rev = [0, 1, 2, null];
      armReentry(rev, 3, function () { if (rev.length > 2) rev.length = 2; });
      rev.copyWithin(1, 0);

      var slow = [null, 1, 2, 3];
      armReentry(slow, 0, function () {
        Object.defineProperty(slow, 3, {
          get: function () { return "G"; },
          configurable: true
        });
      });
      slow.copyWithin(0, 2);

      drainJobs();
      return "fwd=" + dump(fwd) + " rev=" + dump(rev) + " slow=" + dump(slow) +
             " fired=" + fired;
    })()
  )";
  LEPUSValue ret = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                              LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  const char* got = LEPUS_ToCString(ctx_, ret);
  EXPECT_STREQ(got,
               "fwd=len=2[2,3] rev=len=2[0,0] slow=len=4[2,3,2,G] fired=3");
  LEPUS_FreeCString(ctx_, got);
  LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, SeparableStringWideFlattenOverflowRejected) {
  // BUG-022: JS_ConcatSeparableString built rope nodes without a length limit,
  // letting a pure-JS concat loop drive the logical length up to the 31-bit
  // bitfield maximum (0x7FFFFFFF) while allocating only ~1KB. Flattening such a
  // wide rope made js_alloc_string_rt compute (max_len << is_wide_char) on an
  // int, overflowing signed int and under-allocating the backing JSString,
  // which produced a heap-buffer-overflow write on the first uint16 store.
  //
  // With the fix the over-long concatenation must throw "string too long"
  // before the rope is ever built, so flattening it can never overflow.
  std::string src = R"(
    // A single wide (uint16) leaf; any code point >= 0x100 forces is_wide_char.
    var seed = String.fromCharCode(0x4141);

    // Build the largest valid rope, JS_STRING_LEN_MAX == 2^30 - 1, from
    // shared subtrees. Every intermediate concatenation remains within the
    // supported string-length range.
    var parts = [seed];
    var t = seed;
    for (var i = 1; i < 30; i++) { t = t + t; parts.push(t); }
    var maxLengthRope = parts[29];
    for (var i = 28; i >= 0; i--)
      maxLengthRope = maxLengthRope + parts[i];

    // Appending one character would make the logical length 2^30, so this
    // exact boundary crossing must be rejected before a rope node is built.
    var threw = false;
    try {
      var payload = maxLengthRope + seed;
      // Force a wide flatten if the concat unexpectedly succeeded.
      payload.charCodeAt(0);
    } catch (e) {
      threw = e instanceof InternalError && e.message === "string too long";
    }
    if (!threw) throw new Error("over-long rope concat was not rejected");
  )";
  auto ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                        LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(ret)) {
    std::string err = js_get_exception_string(ctx_);
    FAIL() << err;
  }
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

// /abc/gi as emitted by the original compiler: a 7-byte header, a search
// prefix, save_start 0, case-folded 'A' 'B' 'C', save_end 0, match.
static const uint8_t kLegacyAbcBytecode[] = {
    0x03, 0x01, 0x00, 0x19, 0x00, 0x00, 0x00, 0x08, 0x06, 0x00, 0x00,
    0x00, 0x04, 0x07, 0xf5, 0xff, 0xff, 0xff, 0x0b, 0x00, 0x01, 0x41,
    0x00, 0x01, 0x42, 0x00, 0x01, 0x43, 0x00, 0x0c, 0x00, 0x0a,
};

// Precompiled templates keep their original regexp bytecode without conversion.
TEST_F(CommonQjsTest, LegacyRegExpBytecodeExecutesWithoutRecompilation) {
  LEPUSValue pattern = LEPUS_NewString(ctx_, "abc");
  HandleScope scope(ctx_, &pattern, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue bc = js_new_string8_len(
      ctx_, reinterpret_cast<const char*>(kLegacyAbcBytecode),
      sizeof(kLegacyAbcBytecode));
  scope.PushHandle(&bc, HANDLE_TYPE_LEPUS_VALUE);

#ifdef ENABLE_COMPATIBLE_MM
  LEPUSValue re = ctx_->gc_enable ? js_regexp_constructor_internal_gc(
                                        ctx_, LEPUS_UNDEFINED, pattern, bc)
                                  : js_regexp_constructor_internal(
                                        ctx_, LEPUS_UNDEFINED, pattern, bc);
#else
  LEPUSValue re =
      js_regexp_constructor_internal(ctx_, LEPUS_UNDEFINED, pattern, bc);
#endif
  ASSERT_FALSE(LEPUS_IsException(re)) << js_get_exception_string(ctx_);
  scope.PushHandle(&re, HANDLE_TYPE_LEPUS_VALUE);
  JSString* bytecode = LEPUS_VALUE_GET_OBJ(re)->u.regexp.bytecode;
  EXPECT_EQ(bytecode, LEPUS_VALUE_GET_STRING(bc));
  ASSERT_EQ(bytecode->len, sizeof(kLegacyAbcBytecode));
  EXPECT_EQ(
      memcmp(bytecode->u.str8, kLegacyAbcBytecode, sizeof(kLegacyAbcBytecode)),
      0);
  EXPECT_EQ(lre_get_flags(bytecode->u.str8),
            LRE_FLAG_GLOBAL | LRE_FLAG_IGNORECASE);

  LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
  LEPUS_SetPropertyStr(ctx_, global, "legacyRe", re);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, global);
  std::string src = R"(
    var m = legacyRe.exec("xxABCxx");
    if (!m || m[0] !== "ABC" || m.index !== 2 || legacyRe.flags !== "gi" ||
        legacyRe.source !== "abc") {
      throw new Error("legacy regexp did not execute correctly");
    }
  )";
  LEPUSValue ret = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                              LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
}

TEST_F(CommonQjsTest, RegExpCompilerPreservesLegacyFormat) {
  std::string src = "/abc/gi";
  LEPUSValue re = LEPUS_Eval(ctx_, src.c_str(), src.size(), "test.js",
                             LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(re)) << js_get_exception_string(ctx_);
  HandleScope scope(ctx_, &re, HANDLE_TYPE_LEPUS_VALUE);
  JSString* bytecode = LEPUS_VALUE_GET_OBJ(re)->u.regexp.bytecode;
  ASSERT_FALSE(bytecode->is_wide_char);
  ASSERT_EQ(bytecode->len, sizeof(kLegacyAbcBytecode));
  EXPECT_EQ(
      memcmp(bytecode->u.str8, kLegacyAbcBytecode, sizeof(kLegacyAbcBytecode)),
      0);
  EXPECT_EQ(lre_get_flags(bytecode->u.str8),
            LRE_FLAG_GLOBAL | LRE_FLAG_IGNORECASE);
  EXPECT_EQ(bytecode->u.str8[1], 1);
  EXPECT_EQ(get_u32(bytecode->u.str8 + 3), bytecode->len - 7);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, re);
}

// /\u1fd3/iu as emitted by the original compiler. U+1FD3 and U+0390 match each
// other, but the original case folding keeps both.
static const uint8_t kLegacyCaseFoldPairBytecode[] = {
    0x12, 0x01, 0x00, 0x13, 0x00, 0x00, 0x00, 0x08, 0x06,
    0x00, 0x00, 0x00, 0x04, 0x07, 0xf5, 0xff, 0xff, 0xff,
    0x0b, 0x00, 0x01, 0xd3, 0x1f, 0x0c, 0x00, 0x0a,
};

// Precompiled case insensitive patterns still match their own characters.
TEST_F(CommonQjsTest, LegacyRegExpBytecodeMatchesCaseFoldPair) {
  const uint16_t subject = 0x1fd3;
  uint8_t* capture[2];
  EXPECT_EQ(lre_exec(capture, kLegacyCaseFoldPairBytecode,
                     reinterpret_cast<const uint8_t*>(&subject), 0, 1, 1, ctx_),
            1);
}

// Adds a global collect() that runs a full GC.
static void AddCollect(LEPUSContext* ctx) {
  auto collect = LEPUS_NewCFunction(
      ctx,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx, ctx->global_obj, "collect", collect), 0);
}

static void EvalOrFail(LEPUSContext* ctx, const char* source) {
  LEPUSValue ret = LEPUS_Eval(ctx, source, strlen(source), "test.js",
                              LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx);
  if (!ctx->gc_enable) LEPUS_FreeValue(ctx, ret);
}

// Running out of memory while flattening a rope used to store the exception
// as the rope's content, so reading the rope after catching the error
// crashed.
TEST_F(CommonQjsTest, SeparableStringFlattenOOMKeepsRope) {
  EvalOrFail(ctx_, R"(
    var piece = 'x'.repeat(1 << 16);
    var rope = piece;
    for (var i = 0; i < 255; i++) rope = rope + piece;
    rope = rope + 'end';
  )");
  LEPUS_RunGC(rt_);
  LEPUS_SetMemoryLimit(rt_, LEPUS_GetHeapSize(rt_) + (1 << 20));
  EvalOrFail(ctx_, R"(
    var outOfMemory = false;
    try {
      rope.indexOf('y');
    } catch (e) {
      outOfMemory = e instanceof InternalError;
    }
  )");
  LEPUS_SetMemoryLimit(rt_, SIZE_MAX);
  EvalOrFail(ctx_, R"(
    if (!outOfMemory) throw new Error('flattening did not run out of memory');
    var length = (256 << 16) + 3;
    if (rope.length !== length || rope[0] !== 'x' ||
        rope.charCodeAt(1) !== 0x78 || rope.slice(-3) !== 'end' ||
        JSON.stringify(rope).length !== length + 2 ||
        rope !== 'x'.repeat(256 << 16) + 'end') {
      throw new Error('rope content changed after running out of memory');
    }
  )");
}

// RegExp replace used to read the bytecode before lastIndex.valueOf(), which
// can recompile the regexp and free that bytecode.
TEST_F(CommonQjsTest, RegExpReplaceReadsBytecodeAfterLastIndex) {
  AddCollect(ctx_);
  // An empty replacement takes the fast path in all builds.
  EvalOrFail(ctx_, R"(
    var re = /(a)(b)(c)(d)(e)(f)(g)(h)(i)/g;
    Object.defineProperty(re, 'constructor', {
      get() {
        re.lastIndex = {
          valueOf() {
            re.compile('z', 'g');
            collect();
            return 0;
          }
        };
        return RegExp;
      }
    });
    var result = 'abcdefghi-abcdefghi-zz'.replace(re, '');
    if (result !== 'abcdefghi-abcdefghi-')
      throw new Error('replace used the old regexp: ' + result);
  )");
}

// Recompiles 're' and allocates strings that can reuse the memory of its old
// bytecode, then checks that a match of /(?<first>a)(?<second>b)/ still has
// the group names of the old bytecode.
static constexpr const char kRegExpExecRecompile[] = R"(
  var keep = [];
  function recompile(re) {
    re.compile('q', 'g');
    if (typeof collect === 'function') collect();
    for (var n = 16; n < 160; n++)
      for (var i = 0; i < 64; i++) keep.push('Z'.repeat(n) + i);
  }
  function check(m) {
    var groups = JSON.stringify(m && m.groups);
    if (groups !== '{"first":"a","second":"b"}')
      throw new Error('exec read the freed bytecode: ' + groups);
  }
)";

// RegExp exec used to read the group names from the bytecode after setting
// lastIndex. Releasing the old lastIndex runs FinalizationRegistry cleanups,
// which can recompile the regexp and free that bytecode.
TEST_F(CommonQjsTest, RegExpExecKeepsBytecodeDuringFinalizer) {
  if (LEPUS_IsGCMode(ctx_)) {
    GTEST_SKIP() << "Requires synchronous reference-counted finalization";
  }
  EvalOrFail(ctx_, kRegExpExecRecompile);
  EvalOrFail(ctx_, R"(
    var re = new RegExp('(?<first>a)(?<second>b)', 'g');
    var registry = new FinalizationRegistry(function() { recompile(re); });
    (function() {
      var lastIndex = { valueOf() { return 0; } };
      registry.register(lastIndex, 0);
      re.lastIndex = lastIndex;
    })();
    check(re.exec('ab'));
  )");
}

// In builds that keep RegExp.$1, RegExp exec reads rx.constructor after
// reading the group names' position in the bytecode. A getter can recompile
// the regexp there.
TEST_F(CommonQjsTest, RegExpExecKeepsBytecodeDuringConstructorGetter) {
  AddCollect(ctx_);
  EvalOrFail(ctx_, kRegExpExecRecompile);
  EvalOrFail(ctx_, R"(
    var re = new RegExp('(?<first>a)(?<second>b)');
    Object.defineProperty(re, 'constructor', {
      get() {
        recompile(re);
        return RegExp;
      }
    });
    check(re.exec('ab'));
  )");
}

// StructuredClone of a Map or Set used to keep reading the source table
// while user code changed it, and in tracing GC mode after the table was
// rebuilt and collected.
TEST_F(CommonQjsTest, StructuredCloneMapSetCopiesEntriesFirst) {
  JS_AddStructuredClone(ctx_);
  AddCollect(ctx_);
  EvalOrFail(ctx_, R"(
    function mutate(source, add, remove) {
      // Grow past the capacity so the table is rebuilt, then remove the rest.
      for (var j = 0; j < 64; j++) add('n' + j);
      for (var j = 1; j < 8; j++) remove('k' + j);
      for (var j = 0; j < 64; j++) remove('n' + j);
      var garbage = [];
      for (var j = 0; j < 20000; j++) garbage.push({j: j, s: 'g' + j});
      garbage = null;
      collect();
    }
    function check(copy, expected) {
      var entries = [];
      copy.forEach(function (v, k) { entries.push(k + '=' + v); });
      if (entries.join() !== expected)
        throw new Error('unexpected clone: ' + entries.join());
    }

    var map = new Map();
    for (var i = 0; i < 8; i++) map.set('k' + i, i);
    var set = Map.prototype.set;
    var mutated = false;
    Map.prototype.set = function (k, v) {
      if (this !== map && !mutated) {
        mutated = true;
        mutate(map, function (k) { set.call(map, k, 0); },
               function (k) { map.delete(k); });
        set.call(map, 'k0', 'changed');
      }
      return set.call(this, k, v);
    };
    var mapCopy;
    try {
      mapCopy = structuredClone(map);
    } finally {
      Map.prototype.set = set;
    }
    check(mapCopy, 'k0=0,k1=1,k2=2,k3=3,k4=4,k5=5,k6=6,k7=7');

    var setSource = new Set();
    for (var i = 0; i < 8; i++) setSource.add('k' + i);
    var add = Set.prototype.add;
    mutated = false;
    Set.prototype.add = function (k) {
      if (this !== setSource && !mutated) {
        mutated = true;
        mutate(setSource, function (k) { add.call(setSource, k); },
               function (k) { setSource.delete(k); });
      }
      return add.call(this, k);
    };
    var setCopy;
    try {
      setCopy = structuredClone(setSource);
    } finally {
      Set.prototype.add = add;
    }
    check(setCopy, 'k0=k0,k1=k1,k2=k2,k3=k3,k4=k4,k5=k5,k6=k6,k7=k7');
  )");
}

// Function.prototype.apply and Reflect.construct used to root every argument
// with its own handle, and the handle table never shrinks.
TEST_F(CommonQjsTest, ApplyArgumentsDoNotGrowHandleTable) {
  if (!ctx_->gc_enable) GTEST_SKIP() << "handles are specific to tracing GC";
  AddCollect(ctx_);
  // The arguments are created by a getter and collected in between, so they
  // must stay rooted while the argument list is built.
  EvalOrFail(ctx_, R"(
    var n = 1 << 16;
    var args = new Proxy({}, {
      get(target, key) {
        if (key === 'length') return n;
        var i = +key;
        if (i % 8192 === 0) collect();
        return {i: i};
      }
    });
    function check(values) {
      if (values.length !== n) throw new Error('length ' + values.length);
      for (var i = 0; i < n; i++) {
        if (values[i].i !== i) throw new Error('argument ' + i);
      }
    }
    var pushed = [];
    Array.prototype.push.apply(pushed, args);
    check(pushed);
    check(Reflect.construct(Array, args));
    check(Reflect.apply(Array.of, null, args));
  )");
  EXPECT_LT(rt_->ptr_handles->GetHandleSize(), 1 << 16);
}

TEST_F(CommonQjsTest, CopyDataPropertiesReReadsDescriptor) {
  auto detach = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t argc, LEPUSValue* argv) {
        if (argc > 0) LEPUS_DetachArrayBuffer(ctx, argv[0]);
        return LEPUS_UNDEFINED;
      },
      "detachBuffer", 1);
  ASSERT_GE(
      LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "detachBuffer", detach), 0);

  EvalOrFail(ctx_, R"(
    function assertEq(actual, expected, msg) {
      if (actual !== expected) {
        throw new Error(msg + ': expected ' + expected + ', got ' + actual);
      }
    }

    // Getter hides or deletes a later own property; prototype property must not
    // be copied in its place.
    var proto = { b: 99 };
    function source(change) {
      var o = Object.create(proto);
      Object.defineProperty(o, 'a', {
        get() { change(this); return 1; },
        enumerable: true,
        configurable: true,
      });
      o.b = 2;
      return o;
    }
    var hide = function(o) { Object.defineProperty(o, 'b', { enumerable: false }); };
    var drop = function(o) { delete o.b; };

    assertEq(JSON.stringify(Object.keys(Object.assign({}, source(hide)))), '["a"]', 'assign hide');
    assertEq(JSON.stringify(Object.keys({ ...source(hide) })), '["a"]', 'spread hide');
    assertEq(JSON.stringify(Object.keys(Object.assign({}, source(drop)))), '["a"]', 'assign drop');
    assertEq(JSON.stringify(Object.keys({ ...source(drop) })), '["a"]', 'spread drop');
    var { ...restHide } = source(hide);
    var { ...restDrop } = source(drop);
    assertEq(JSON.stringify(Object.keys(restHide)), '["a"]', 'rest hide');
    assertEq(JSON.stringify(Object.keys(restDrop)), '["a"]', 'rest drop');
    assertEq('b' in Object.assign({}, source(drop)), false, 'assign drop proto');
    assertEq('b' in { ...source(drop) }, false, 'spread drop proto');

    // Non-enumerable own property made enumerable during copy is copied; newly
    // added property is not.
    function makeUnhide() {
      var o = {
        get a() {
          Object.defineProperty(this, 'b', { enumerable: true });
          this.c = 3;
          return 1;
        },
      };
      Object.defineProperty(o, 'b', { value: 2, enumerable: false, configurable: true });
      return o;
    }
    assertEq(JSON.stringify(Object.assign({}, makeUnhide())), '{"a":1,"b":2}', 'assign unhide');
    assertEq(JSON.stringify({ ...makeUnhide() }), '{"a":1,"b":2}', 'spread unhide');

    // Target setter in Object.assign mutating the source object.
    var src = { a: 1, b: 2, c: 3 };
    Object.defineProperty(src, 'd', { value: 4, enumerable: false, configurable: true });
    var target = {
      set a(v) {
        this._a = v;
        delete src.b;
        Object.defineProperty(src, 'c', { enumerable: false });
        Object.defineProperty(src, 'd', { enumerable: true });
        src.e = 5;
      },
    };
    Object.assign(target, src);
    assertEq(target._a, 1, 'setter _a');
    assertEq('b' in target, false, 'setter deleted b');
    assertEq('c' in target, false, 'setter hidden c');
    assertEq(target.d, 4, 'setter unhidden d');
    assertEq('e' in target, false, 'setter added e');

    // Symbol properties hidden, deleted, and unhidden during copy.
    var s1 = Symbol('s1');
    var s2 = Symbol('s2');
    var s3 = Symbol('s3');
    function makeSymSrc() {
      var o = {
        get a() {
          Object.defineProperty(this, s1, { enumerable: false });
          delete this[s2];
          Object.defineProperty(this, s3, { enumerable: true });
          return 1;
        },
        [s1]: 10,
        [s2]: 20,
      };
      Object.defineProperty(o, s3, { value: 30, enumerable: false, configurable: true });
      return o;
    }
    var symAssign = Object.assign({}, makeSymSrc());
    var symSpread = { ...makeSymSrc() };
    assertEq(Object.getOwnPropertySymbols(symAssign).map(String).join(','), 'Symbol(s3)', 'sym assign');
    assertEq(symAssign[s3], 30, 'sym assign val');
    assertEq(Object.getOwnPropertySymbols(symSpread).map(String).join(','), 'Symbol(s3)', 'sym spread');
    assertEq(symSpread[s3], 30, 'sym spread val');

    // Fast array mutated during Object.assign target setter.
    var arr = [10, 20, 30, 40];
    var arrTarget = {
      set 0(v) {
        this._0 = v;
        arr.pop();
        Object.defineProperty(arr, '1', { enumerable: false });
        delete arr[2];
      },
    };
    Object.assign(arrTarget, arr);
    assertEq(JSON.stringify(Object.keys(arrTarget)), '["0","_0"]', 'fast array mutated');
    assertEq(arrTarget._0, 10, 'fast array _0');

    // TypedArray detached before and during copy.
    var ta1 = new Uint8Array([7, 8]);
    detachBuffer(ta1.buffer);
    assertEq(JSON.stringify(Object.assign({}, ta1)), '{}', 'assign detached ta');
    assertEq(JSON.stringify({ ...ta1 }), '{}', 'spread detached ta');

    var ta2 = new Uint8Array([7, 8, 9]);
    var taTarget = {
      set 0(v) {
        this._0 = v;
        detachBuffer(ta2.buffer);
      },
    };
    Object.assign(taTarget, ta2);
    assertEq(JSON.stringify(Object.keys(taTarget)), '["0","_0"]', 'ta detached mid-copy');
    assertEq(taTarget._0, 7, 'ta _0');

    // Setter-only own accessor does not fall through to prototype.
    var setOnly = Object.create({ x: 42 });
    Object.defineProperty(setOnly, 'x', { set() {}, enumerable: true, configurable: true });
    assertEq(Object.assign({}, setOnly).x, undefined, 'assign setter-only');
    assertEq(({ ...setOnly }).x, undefined, 'spread setter-only');

    // getOwnPropertySymbols does not include fast array or String indices.
    assertEq(Object.getOwnPropertySymbols([1, 2]).length, 0, 'array symbols');
    assertEq(Object.getOwnPropertySymbols(new String('ab')).length, 0, 'string symbols');
  )");
}

TEST_F(CommonQjsTest, CopyDataPropertiesProxyTrapsAndHandles) {
  AddCollect(ctx_);
  EvalOrFail(ctx_, R"(
    function assertEq(actual, expected, msg) {
      if (actual !== expected) {
        throw new Error(msg + ': expected ' + expected + ', got ' + actual);
      }
    }

    // getOwnPropertyDescriptor and get interleave per key.
    function checkInterleaved(run) {
      var log = [];
      var p = new Proxy({ a: 1, b: 2 }, {
        ownKeys(t) { log.push('ownKeys'); return Reflect.ownKeys(t); },
        getOwnPropertyDescriptor(t, k) {
          log.push('gOPD ' + k);
          return Reflect.getOwnPropertyDescriptor(t, k);
        },
        get(t, k) { log.push('get ' + k); return Reflect.get(t, k); },
      });
      var out = run(p);
      assertEq(log.join(', '), 'ownKeys, gOPD a, get a, gOPD b, get b', 'trap order');
      assertEq(JSON.stringify(out), '{"a":1,"b":2}', 'copied values');
    }
    checkInterleaved(function(p) { return Object.assign({}, p); });
    checkInterleaved(function(p) { return { ...p }; });
    checkInterleaved(function(p) { var { ...r } = p; return r; });

    // Object rest skips excluded keys before getOwnPropertyDescriptor and keeps
    // Proxy ownKeys order.
    var exclSym = Symbol('excl');
    var inclSym = Symbol('incl');
    var restLog = [];
    var restProxy = new Proxy({}, {
      ownKeys() { return [exclSym, 'exclStr', '0', inclSym, 'nonEnum', '1']; },
      getOwnPropertyDescriptor(_t, k) {
        restLog.push('gOPD:' + String(k));
        if (k === 'nonEnum') {
          return { value: 0, enumerable: false, configurable: true };
        }
        return { value: 'desc', enumerable: true, configurable: true };
      },
      get(_t, k) {
        restLog.push('get:' + String(k));
        return 'val:' + String(k);
      },
    });
    var { [exclSym]: _a, exclStr: _b, 0: _c, ...restObj } = restProxy;
    assertEq(
      restLog.join(', '),
      'get:Symbol(excl), get:exclStr, get:0, gOPD:Symbol(incl), get:Symbol(incl), gOPD:nonEnum, gOPD:1, get:1',
      'rest proxy traps'
    );
    assertEq(restObj[inclSym], 'val:Symbol(incl)', 'rest sym');
    assertEq(restObj[1], 'val:1', 'rest idx');
    assertEq('nonEnum' in restObj, false, 'rest nonEnum');

    // Large Proxy copy with GC in between must keep values alive without growing
    // the handle table linearly.
    var n = 1 << 14;
    var keys = [];
    for (var i = 0; i < n; i++) keys.push('k' + i);
    var gcProxy = new Proxy({}, {
      ownKeys() { return keys; },
      getOwnPropertyDescriptor(_t, k) {
        return { value: { k: k }, enumerable: true, configurable: true };
      },
      get(_t, k) {
        var idx = +k.slice(1);
        if (idx % 4096 === 0) collect();
        return { idx: idx };
      },
    });
    var copied = { ...gcProxy };
    assertEq(copied.k0.idx, 0, 'gc proxy first');
    assertEq(copied['k' + (n - 1)].idx, n - 1, 'gc proxy last');
  )");
  if (ctx_->gc_enable) {
    EXPECT_LT(rt_->ptr_handles->GetHandleSize(), 1 << 14);
  }
}

// Detaching an ArrayBuffer releases its backing store, so the finalizer must
// not release it a second time.
TEST(ArrayBufferTest, DetachedBufferIsReleasedOnce) {
  static uint8_t data[8];
  int release_count = 0;
  LEPUSRuntime* rt = LEPUS_NewRuntime();
  LEPUSContext* ctx = LEPUS_NewContext(rt);
  {
    LEPUSValue buffer = LEPUS_NewArrayBuffer(
        ctx, data, sizeof(data),
        [](LEPUSRuntime*, void* opaque, void*) {
          ++*static_cast<int*>(opaque);
        },
        &release_count, false);
    EXPECT_FALSE(LEPUS_IsException(buffer));
    LEPUS_DetachArrayBuffer(ctx, buffer);
    EXPECT_EQ(release_count, 1);
    if (!ctx->gc_enable) LEPUS_FreeValue(ctx, buffer);
  }
  LEPUS_FreeContext(ctx);
  LEPUS_FreeRuntime(rt);
  EXPECT_EQ(release_count, 1);
}

// JSON.stringify used to treat a separable indentation string as a flat
// JSString in reference-counting mode, reading rope node fields (or past the
// node for wide ropes) into the formatted output.
TEST_F(CommonQjsTest, JsonStringifySeparableStringSpace) {
  EvalOrFail(ctx_, R"(
    function makeRope(left, right) {
      return left + right;
    }

    // Short 8-bit rope (length <= 10, hits the full-length substring branch).
    var shortRope = makeRope('  ', '--');
    if (JSON.stringify({a: 1}, null, shortRope) !== '{\n  --"a": 1\n}')
      throw new Error('short 8-bit rope space failed');

    // Long 8-bit rope (length > 10, clamped to 10 characters; left_op holds a
    // heap flat string whose pointer bytes must never leak into the indent).
    var marker = '0123456789abcdef'.slice(0);
    var longRope = makeRope(marker, 'tail');
    if (JSON.stringify({a: 1}, null, longRope) !== '{\n0123456789"a": 1\n}')
      throw new Error('long 8-bit rope space leaked or misformatted');

    // Wide 16-bit ropes (short and > 10 chars, which previously read past the
    // end of JSSeparableString).
    var shortWideRope = makeRope('\u00a0\u00a0', '\u4e2d\u6587');
    if (JSON.stringify([1], null, shortWideRope) !==
        '[\n\u00a0\u00a0\u4e2d\u65871\n]') {
      throw new Error('short wide rope space failed');
    }

    var longWideRope = makeRope('ab', '\u4e2d'.repeat(12));
    var expectedIndent = 'ab' + '\u4e2d'.repeat(8);
    if (JSON.stringify([1], null, longWideRope) !==
        '[\n' + expectedIndent + '1\n]') {
      throw new Error('long wide rope space failed');
    }

    // Multi-level rope and boxed String wrapper over a rope.
    var deepRope = makeRope(makeRope('..', '++'), makeRope('==', '~~~~~~~~'));
    if (JSON.stringify({k: 2}, null, deepRope) !== '{\n..++==~~~~"k": 2\n}')
      throw new Error('deep rope space failed');
    if (JSON.stringify({k: 2}, null, new String(deepRope)) !==
        '{\n..++==~~~~"k": 2\n}') {
      throw new Error('boxed rope space failed');
    }
  )");

  // OOM while linearizing a large separable space string must neither leak nor
  // corrupt the rope.
  EvalOrFail(ctx_, R"(
    var piece = ' '.repeat(1 << 16);
    globalThis.oomSpaceRope = piece;
    for (var i = 0; i < 64; i++) globalThis.oomSpaceRope += piece;
  )");
  LEPUS_RunGC(rt_);
  LEPUS_SetMemoryLimit(rt_, LEPUS_GetHeapSize(rt_) + (1 << 19));
  EvalOrFail(ctx_, R"(
    var caught = false;
    try {
      JSON.stringify({a: 1}, null, globalThis.oomSpaceRope);
    } catch (e) {
      caught = e instanceof InternalError;
    }
    globalThis.oomSpaceCaught = caught;
  )");
  LEPUS_SetMemoryLimit(rt_, SIZE_MAX);
  EvalOrFail(ctx_, R"(
    if (!globalThis.oomSpaceCaught)
      throw new Error('expected OOM while flattening space rope');
    if (JSON.stringify({a: 1}, null, globalThis.oomSpaceRope) !==
        '{\n          "a": 1\n}') {
      throw new Error('space rope corrupted after OOM');
    }
    delete globalThis.oomSpaceRope;
    delete globalThis.oomSpaceCaught;
  )");
}

// Array Iterator next() and indirect function-call paths must keep both the
// iterator and any borrowed source/receiver/callee alive across reentrant JS.
TEST_F(CommonQjsTest, ArrayIteratorAndCallReentrancyKeepTargetsAlive) {
  AddCollect(ctx_);
  EvalOrFail(ctx_, R"(
    // 1. Sole-owned closure source invoked through Function.prototype.call as
    //    an indexed getter while nested iterator.next() exhausts it->obj.
    function checkClosureSource(method, mutateCapture) {
      var state = { iterator: null, reclaimer: [] };
      function makeVictim() {
        var captured = { tag: 42 };
        return function (a) {
          var nested = state.iterator.next();
          if (!nested.done || nested.value !== undefined)
            throw new Error('nested next should exhaust iterator');
          // Attempt to reclaim a 1-slot var_refs allocation.
          state.reclaimer[0] = 1.25;
          collect();
          if (mutateCapture) captured = { tag: 99 };
          return captured.tag;
        };
      }
      state.iterator = (function () {
        var victim = makeVictim();
        Object.defineProperty(victim, 0, {
          get: Function.prototype.call,
          configurable: true
        });
        return Array.prototype[method].call(victim);
      })();
      var step = state.iterator.next();
      if (step.done) throw new Error('outer next unexpectedly done');
      var expected = mutateCapture ? 99 : 42;
      if (method === 'entries') {
        if (step.value[0] !== 0 || step.value[1] !== expected)
          throw new Error('bad entries result: ' + step.value);
      } else if (step.value !== expected) {
        throw new Error('bad values result: ' + step.value);
      }
      var after = state.iterator.next();
      if (!after.done || after.value !== undefined)
        throw new Error('iterator must stay exhausted');
    }
    for (var method of ['values', 'entries', Symbol.iterator]) {
      checkClosureSource(method, false);
      checkClosureSource(method, true);
    }

    // 2. Sole-owned BoundFunction source invoked via Function.prototype.call /
    //    Function.prototype.apply when iterator exhaustion drops it->obj.
    for (var helper of [Function.prototype.call, Function.prototype.apply]) {
      var boundState = { iterator: null };
      boundState.iterator = (function () {
        var inner = function (boundArg) {
          boundState.iterator.next();
          collect();
          return this.base + boundArg;
        };
        var bound = inner.bind({ base: 10 }, 7);
        Object.defineProperty(bound, 'length', { value: 1 });
        Object.defineProperty(bound, 0, { get: helper });
        return Array.prototype.values.call(bound);
      })();
      var r = boundState.iterator.next();
      if (r.done || r.value !== 17)
        throw new Error('bound source reentry failed');
    }

    // 3. Reentrant exhaustion inside the length getter must not read elements
    //    from undefined or revive an already-exhausted iterator.
    var lenIter;
    var firstLen = true;
    var lenSource = {
      get length() {
        if (firstLen) {
          firstLen = false;
          var inner = lenIter.next();
          if (!inner.done) throw new Error('inner next should exhaust');
          collect();
          return 4;
        }
        return 0;
      },
      0: 'unreachable'
    };
    lenIter = Array.prototype.values.call(lenSource);
    var lenStep = lenIter.next();
    if (!lenStep.done || lenStep.value !== undefined)
      throw new Error('exhausted iterator revived after length getter');

    // 4. Sole-owned ArrayIterator used as receiver of %ArrayIteratorPrototype%.next
    //    when its last reference is dropped inside the source's getter.
    var arrayIterNext = [].values().next;
    for (var iterMethod of ['values', 'entries']) {
      var outerIter = (function () {
        var innerSource = {
          length: 1,
          get 0() {
            outerIter.next();
            collect();
            return 77;
          }
        };
        var soleIter = Array.prototype[iterMethod].call(innerSource);
        Object.defineProperty(soleIter, 'length', { value: 1 });
        Object.defineProperty(soleIter, 0, { get: arrayIterNext });
        return Array.prototype.values.call(soleIter);
      })();
      var outerStep = outerIter.next();
      if (outerStep.done || outerStep.value.done)
        throw new Error('sole-owned array iterator failed');
      var yielded = outerStep.value.value;
      if (iterMethod === 'entries') {
        if (yielded[0] !== 0 || yielded[1] !== 77)
          throw new Error('sole-owned entries iterator mismatch');
      } else if (yielded !== 77) {
        throw new Error('sole-owned values iterator mismatch');
      }
    }

    // 5. Sole-owned RegExpStringIterator whose last reference is dropped inside
    //    custom exec().
    var regExpIterNext = 'a'.matchAll(/a/g).next;
    var rxOuter = (function () {
      var customRe = /a/g;
      customRe.exec = function () {
        rxOuter.next();
        collect();
        customRe.exec = function () { return null; };
        return ['a'];
      };
      var soleRxIter = 'a'.matchAll(customRe);
      Object.defineProperty(soleRxIter, 'length', { value: 1 });
      Object.defineProperty(soleRxIter, 0, { get: regExpIterNext });
      return Array.prototype.values.call(soleRxIter);
    })();
    var rxStep = rxOuter.next();
    if (rxStep.done || rxStep.value.done || rxStep.value.value[0] !== 'a')
      throw new Error('sole-owned regexp string iterator failed');

    // 6. Function.prototype.apply and Reflect.construct building argument lists
    //    whose getters run GC and mutate surrounding holders.
    var applyArgs = {
      get length() {
        collect();
        return 2;
      },
      0: 10,
      1: 20
    };
    var applyRes = (function (a, b) {
      return this.tag + a + b;
    }).apply({ tag: 5 }, applyArgs);
    if (applyRes !== 35)
      throw new Error('apply with reentrant arg list failed');

    function Ctor(a, b) {
      this.sum = a + b;
    }
    function NewTarget() {}
    NewTarget.prototype = { marker: 7 };
    var constructed = Reflect.construct(Ctor, applyArgs, NewTarget);
    if (constructed.sum !== 30 || constructed.marker !== 7)
      throw new Error('Reflect.construct with reentrant arg list failed');
  )");
}

TEST_F(CommonQjsTest, ObjectPrototypeIsImmutableAcrossRealms) {
  LEPUSContext* other_ctx = LEPUS_NewContext(rt_);
  ASSERT_NE(other_ctx, nullptr);

  {
    HandleScope func_scope(ctx_);
    const char* expr = "Object.prototype";
    LEPUSValue other_proto = LEPUS_Eval(other_ctx, expr, strlen(expr),
                                        "<realm>", LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_FALSE(LEPUS_IsException(other_proto));
    func_scope.PushHandle(&other_proto, HANDLE_TYPE_LEPUS_VALUE);

    LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
    func_scope.PushHandle(&global, HANDLE_TYPE_LEPUS_VALUE);
    LEPUS_SetPropertyStr(
        ctx_, global, "otherObjectProto",
        ctx_->gc_enable ? other_proto : LEPUS_DupValue(ctx_, other_proto));
    if (!ctx_->gc_enable) {
      LEPUS_FreeValue(other_ctx, other_proto);
      LEPUS_FreeValue(ctx_, global);
    }
  }

  EvalOrFail(ctx_, R"(
    function assertImmutable(proto) {
      let threw = 'none';
      try {
        Object.setPrototypeOf(proto, Object.create(null));
      } catch (e) {
        threw = e.name;
      }
      if (threw !== 'TypeError') {
        throw new Error('expected TypeError, got ' + threw);
      }
      if (Reflect.setPrototypeOf(proto, Object.create(null)) !== false) {
        throw new Error('Reflect.setPrototypeOf returned true');
      }
      if (Reflect.setPrototypeOf(proto, null) !== true) {
        throw new Error('Reflect.setPrototypeOf(null) returned false');
      }
      if (Object.setPrototypeOf(proto, null) !== proto) {
        throw new Error('Object.setPrototypeOf(null) failed');
      }
    }
    try {
      assertImmutable(Object.prototype);
      Object.prototype[0] = 1;
      try {
        assertImmutable(Object.prototype);
      } finally {
        delete Object.prototype[0];
      }
      assertImmutable(otherObjectProto);
    } finally {
      delete globalThis.otherObjectProto;
    }
  )");

  LEPUS_FreeContext(other_ctx);
}

TEST_F(CommonQjsTest, ComputedPropertyKeyEvaluationOrder) {
  EvalOrFail(ctx_, R"(
    const order = [];
    const key = { toString() { order.push('key'); return 'p'; } };
    const literal = { [key]: (order.push('value'), 1) };
    if (order.join(', ') !== 'key, value' || literal.p !== 1) {
      throw new Error('literal order: ' + order.join(', '));
    }

    order.length = 0;
    const target = {};
    target[key] = (order.push('value'), 1);
    if (order.join(', ') !== 'value, key' || target.p !== 1) {
      throw new Error('assignment order: ' + order.join(', '));
    }

    order.length = 0;
    target[key] += (order.push('value'), 2);
    if (order.join(', ') !== 'key, value' || target.p !== 3) {
      throw new Error('compound order: ' + order.join(', '));
    }

    const log = [];
    let errName = 'none';
    try {
      null[{ toString() { log.push('toString'); return 'p'; } }] =
          (log.push('rhs'), 1);
    } catch (e) {
      errName = e.name;
    }
    if (log.join(', ') !== 'rhs' || errName !== 'TypeError') {
      throw new Error('null base: ' + log.join(', ') + ' / ' + errName);
    }
  )");
}

TEST_F(CommonQjsTest, NoStrictModeSetPropertyOnNullOrUndefined) {
  LEPUS_SetNoStrictMode(ctx_);
  EvalOrFail(ctx_, R"(
    let closureVal = 7;
    function setWithVariousKeys(base, argVal) {
      let localVal = 42;
      const keys = [
        undefined,
        null,
        true,
        false,
        1.5,
        {},
        1n,
        0,
        'k',
        Symbol('s'),
      ];
      for (const k of keys) {
        base[k] = localVal;
        base[k] = argVal;
        base[k] = closureVal;
        base[k] = 1;
        base[k] = 'v';
        base[k] = null;
        base[k] = undefined;
        base[k] = true;
      }
      let errName = 'none';
      try {
        base[{ toString() { throw new RangeError('key'); } }] = 1;
      } catch (e) {
        errName = e.name;
      }
      if (errName !== 'RangeError') {
        throw new Error('expected RangeError from key conversion, got ' +
                        errName);
      }
    }
    setWithVariousKeys(undefined, 99);
    setWithVariousKeys(null, 99);
  )");
  EXPECT_EQ(LEPUS_SetPropertyUint32(ctx_, LEPUS_UNDEFINED, 0x80000000u,
                                    LEPUS_NewInt32(ctx_, 1)),
            0);
  EXPECT_EQ(LEPUS_SetPropertyUint32(ctx_, LEPUS_NULL, 0x80000000u,
                                    LEPUS_NewInt32(ctx_, 1)),
            0);
}

TEST_F(CommonQjsTest, AsyncGeneratorYieldStarSpecSemantics) {
  EvalOrFail(ctx_, R"(
    let nextSame = null;
    let returnSame = null;
    let throwSame = null;
    let plainYieldValue = null;
    let tickOrder = null;
    let asyncError = null;

    // 1. yield* passes inner iterator promise values through without awaiting.
    const inner = Promise.resolve('unwrapped');
    const itNext = {
      [Symbol.asyncIterator]() { return this; },
      next() { return { done: false, value: inner }; },
    };
    async function* fNext() { yield* itNext; }
    fNext().next().then(
        (res) => { nextSame = (res.value === inner); },
        (e) => { asyncError = e; });

    // 2. yield* return() with done:true does not unwrap inner promise.
    const itReturn = {
      [Symbol.asyncIterator]() { return this; },
      next() { return { done: false }; },
      return() { return { done: true, value: inner }; },
    };
    async function* fReturn() { yield* itReturn; }
    const gReturn = fReturn();
    gReturn.next();
    gReturn.return().then(
        (res) => { returnSame = (res.value === inner); },
        (e) => { asyncError = e; });

    // 3. yield* throw() with done:true does not unwrap inner promise.
    const itThrow = {
      [Symbol.asyncIterator]() { return this; },
      next() { return { done: false }; },
      throw() { return { done: true, value: inner }; },
    };
    async function* fThrow() {
      const v = yield* itThrow;
      throwSame = (v === inner);
    }
    const gThrow = fThrow();
    gThrow.next();
    gThrow.throw(new Error('boom')).catch((e) => { asyncError = e; });

    // 4. Plain yield in async generator still awaits its operand.
    async function* fPlain() { yield Promise.resolve('awaited'); }
    fPlain().next().then(
        (res) => { plainYieldValue = res.value; },
        (e) => { asyncError = e; });

    // 5. yield* return() with thenable executes in the spec-mandated ticks.
    const log = [];
    const itTicks = {
      [Symbol.asyncIterator]() { return this; },
      next() { return { done: false }; },
      get return() { log.push('get return'); },
    };
    async function* fTicks() {
      log.push('start');
      yield* itTicks;
    }
    Promise.resolve()
        .then(() => log.push('tick 1'))
        .then(() => log.push('tick 2'))
        .then(() => log.push('tick 3'))
        .then(() => { tickOrder = log.join(', '); });
    const gTicks = fTicks();
    gTicks.next();
    gTicks.return({ get then() { log.push('get then'); } });

    drainJobs();

    if (asyncError) throw asyncError;
    if (nextSame !== true) {
      throw new Error('yield* next unwrapped promise: ' + nextSame);
    }
    if (returnSame !== true) {
      throw new Error('yield* return unwrapped promise: ' + returnSame);
    }
    if (throwSame !== true) {
      throw new Error('yield* throw unwrapped promise: ' + throwSame);
    }
    if (plainYieldValue !== 'awaited') {
      throw new Error('plain yield did not await: ' + plainYieldValue);
    }
    const expectedTicks =
        'start, tick 1, get then, tick 2, get return, get then, tick 3';
    if (tickOrder !== expectedTicks) {
      throw new Error('tick order: got "' + tickOrder + '", expected "' +
                      expectedTicks + '"');
    }
  )");
}

// A thread stack below the overflow check's 400KB guess must end recursion
// with a caught stack overflow, not a fault; under ASan few frames fit.
TEST(StackOverflowQjsTest, DeepRecursionThrowsOnSmallThreadStack) {
  constexpr size_t kStackSize = 384 * 1024;
  auto run = [](void* depth) -> void* {
    LEPUSRuntime* rt = LEPUS_NewRuntime();
    LEPUSContext* ctx = LEPUS_NewContext(rt);
    const char* src = R"(
      let depth = 0;
      function f() { ++depth; return f() + 1; }
      try { f(); } catch (e) { if (e.message !== 'stack overflow') throw e; }
      depth;
    )";
    LEPUSValue ret = LEPUS_Eval(ctx, src, strlen(src), "test", 0);
    if (LEPUS_IsException(ret)) {
      LEPUSValue error = LEPUS_GetException(ctx);
      if (!ctx->gc_enable) LEPUS_FreeValue(ctx, error);
    } else {
      LEPUS_ToInt32(ctx, static_cast<int32_t*>(depth), ret);
    }
    if (!ctx->gc_enable) LEPUS_FreeValue(ctx, ret);
    LEPUS_FreeContext(ctx);
    LEPUS_FreeRuntime(rt);
    return nullptr;
  };
  pthread_attr_t attr;
  ASSERT_EQ(pthread_attr_init(&attr), 0);
  EXPECT_EQ(pthread_attr_setstacksize(&attr, kStackSize), 0);
  int32_t depth = 0;
  pthread_t thread;
  int created = pthread_create(&thread, &attr, run, &depth);
  pthread_attr_destroy(&attr);
  ASSERT_EQ(created, 0);
  ASSERT_EQ(pthread_join(thread, nullptr), 0);
  EXPECT_GT(depth, 0);
}

// On a 1MB thread, like the JS thread of a host app, deeply nested input ends
// in a caught stack overflow.
TEST(StackOverflowQjsTest, DeepNestingOnOneMegabyteThread) {
  constexpr size_t kStackSize = 1024 * 1024;
  auto run = [](void* result) -> void* {
    LEPUSRuntime* rt = LEPUS_NewRuntime();
    LEPUSContext* ctx = LEPUS_NewContext(rt);
    const char* src = R"(
      const N = 100000;
      const errors = [];
      function check(f) {
        try { f(); } catch (e) {
          if (e.message !== 'stack overflow') throw e;
          errors.push(e.name);
        }
      }
      check(() => JSON.parse('['.repeat(N) + ']'.repeat(N)));
      check(() => JSON.parse('{"a":'.repeat(N) + '1' + '}'.repeat(N)));
      let nested = [1];
      for (let i = 0; i < N; i++) nested = [nested];
      check(() => nested.flat(Infinity));
      check(() => JSON.stringify(nested));
      // Unlink one level at a time: reference counting frees a long chain
      // dropped at once recursively.
      while (nested) { const next = nested[0]; nested[0] = null; nested = next; }
      errors.join();
    )";
    LEPUSValue ret = LEPUS_Eval(ctx, src, strlen(src), "test", 0);
    std::string* out = static_cast<std::string*>(result);
    if (LEPUS_IsException(ret)) {
      *out = js_get_exception_string(ctx);
    } else {
      const char* str = LEPUS_ToCString(ctx, ret);
      *out = str ? str : "";
      if (!ctx->gc_enable) LEPUS_FreeCString(ctx, str);
    }
    if (!ctx->gc_enable) LEPUS_FreeValue(ctx, ret);
    LEPUS_FreeContext(ctx);
    LEPUS_FreeRuntime(rt);
    return nullptr;
  };
  pthread_attr_t attr;
  ASSERT_EQ(pthread_attr_init(&attr), 0);
  EXPECT_EQ(pthread_attr_setstacksize(&attr, kStackSize), 0);
  std::string result;
  pthread_t thread;
  int created = pthread_create(&thread, &attr, run, &result);
  pthread_attr_destroy(&attr);
  ASSERT_EQ(created, 0);
  ASSERT_EQ(pthread_join(thread, nullptr), 0);
  EXPECT_EQ(result, "SyntaxError,SyntaxError,InternalError,InternalError");
}

// The names bound by a binding pattern in `export const`, `export let` and
// `export var` are exported.
static LEPUSModuleDef* LoadDestructuringExportModule(LEPUSContext* ctx,
                                                     const char* module_name,
                                                     void* opaque) {
  static const char kSource[] = R"(
    export const [a, , b = 2, ...rest] = [1, 0, undefined, 3, 4];
    export let { c, d: { e }, ...others } = { c: 5, d: { e: 6 }, f: 7 };
    export var [{ g }, [h]] = [{ g: 8 }, [9]];
  )";
  LEPUSValue func_val =
      LEPUS_Eval(ctx, kSource, strlen(kSource), module_name,
                 LEPUS_EVAL_TYPE_MODULE | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  if (LEPUS_IsException(func_val)) return nullptr;
  auto* m = static_cast<LEPUSModuleDef*>(LEPUS_VALUE_GET_PTR(func_val));
  if (!ctx->gc_enable) LEPUS_FreeValue(ctx, func_val);
  return m;
}

TEST_F(CommonQjsTest, ExportDestructuringBindings) {
  LEPUS_SetModuleLoaderFunc(rt_, nullptr, LoadDestructuringExportModule,
                            nullptr);
  const char* source = R"(
    import * as ns from "lib.mjs";
    globalThis.exportedNames = Object.keys(ns).join();
    globalThis.exportedValues = Object.keys(ns).map(k => ns[k]).join();
  )";
  LEPUSValue ret = LEPUS_Eval(ctx_, source, strlen(source), "main.mjs",
                              LEPUS_EVAL_TYPE_MODULE);
  ASSERT_FALSE(LEPUS_IsException(ret)) << js_get_exception_string(ctx_);
  if (!ctx_->gc_enable) LEPUS_FreeValue(ctx_, ret);
  EvalOrFail(ctx_, R"(
    Assert(exportedNames === "a,b,c,e,g,h,others,rest");
    Assert(exportedValues === "1,2,5,6,8,9,[object Object],3,4");
  )");
}

TEST_F(CommonQjsTest, IterateObjectCallbackShapeResizeAndGC) {
  const char* setup = R"(
    globalThis.iterTarget = {};
    for (let i = 0; i < 40; ++i) {
      globalThis.iterTarget['k' + i] = i * 10;
    }
    globalThis.mutateIterTarget = function() {
      for (let i = 0; i < 200; ++i) globalThis.iterTarget['x' + i] = i;
      for (let i = 0; i < 40; ++i) delete globalThis.iterTarget['k' + i];
      for (let i = 0; i < 300; ++i) globalThis.iterTarget['y' + i] = i;
    };
  )";
  EvalOrFail(ctx_, setup);

  LEPUSValue target =
      LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "iterTarget");
  HandleScope scope(ctx_, &target, HANDLE_TYPE_LEPUS_VALUE);

  struct IterState {
    std::vector<std::pair<std::string, int32_t>> visited;
    bool mutated = false;
  } state;

  LEPUS_IterateObject(
      ctx_, target,
      [](LEPUSContext* ctx, LEPUSValue key, LEPUSValue value, void*,
         void* raw_data) {
        auto* st = static_cast<IterState*>(raw_data);
        const char* kstr = LEPUS_ToCString(ctx, key);
        int32_t v = -1;
        LEPUS_ToInt32(ctx, &v, value);
        st->visited.emplace_back(kstr ? kstr : "", v);
        if (!ctx->rt->gc_enable && kstr) LEPUS_FreeCString(ctx, kstr);
        if (!st->mutated) {
          st->mutated = true;
          const char* mut = "globalThis.mutateIterTarget();";
          LEPUSValue r = LEPUS_Eval(ctx, mut, strlen(mut), "mut.js",
                                    LEPUS_EVAL_TYPE_GLOBAL);
          if (!ctx->rt->gc_enable) LEPUS_FreeValue(ctx, r);
          LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        }
      },
      nullptr, &state);

  ASSERT_EQ(state.visited.size(), 40u);
  for (size_t i = 0; i < 40; ++i) {
    EXPECT_EQ(state.visited[i].first, "k" + std::to_string(i));
    EXPECT_EQ(state.visited[i].second, static_cast<int32_t>(i * 10));
  }
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, target);
}

TEST_F(CommonQjsTest, DeepEqualGetterShapeResizeAndGC) {
  auto collect = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "collect", collect),
            0);

  EvalOrFail(ctx_, R"(
    globalThis.leftObj = {};
    globalThis.rightObj = {};
    for (let i = 0; i < 40; ++i) {
      globalThis.leftObj['k' + i] = i;
      if (i === 0) {
        Object.defineProperty(globalThis.rightObj, 'k0', {
          enumerable: true,
          configurable: true,
          get() {
            for (let j = 0; j < 300; ++j) globalThis.leftObj['x' + j] = j;
            for (let j = 1; j < 40; ++j) delete globalThis.leftObj['k' + j];
            collect();
            return 0;
          }
        });
      } else {
        globalThis.rightObj['k' + i] = i;
      }
    }
  )");

  LEPUSValue left = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "leftObj");
  LEPUSValue right = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "rightObj");
  HandleScope scope(ctx_, &left, HANDLE_TYPE_LEPUS_VALUE);
  scope.PushHandle(&right, HANDLE_TYPE_LEPUS_VALUE);

  LEPUSValue eq = LEPUS_DeepEqual(ctx_, left, right);
  ASSERT_TRUE(LEPUS_IsBool(eq));
  EXPECT_TRUE(LEPUS_VALUE_GET_BOOL(eq));
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, left);
    LEPUS_FreeValue(ctx_, right);
  }
}

TEST_F(CommonQjsTest, ApplyAndConstructArgListGCAndReentry) {
  auto collect = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "collect", collect),
            0);

  EvalOrFail(ctx_, R"(
    let holder = {
      fn: function(a, b) { return this.tag + ':' + a + ':' + b; },
      recv: { tag: 'ok' },
      ctor: function(a) { this.val = a; },
      target: function() {}
    };
    holder.target.prototype = { protoTag: 't' };
    const argsProxy = new Proxy({}, {
      get(_, prop) {
        if (prop === 'length') {
          holder = null;
          collect();
          return 2;
        }
        collect();
        return prop === '0' ? 'x' : 'y';
      }
    });
    const res = Function.prototype.apply.call(holder.fn, holder.recv, argsProxy);
    if (res !== 'ok:x:y') throw new Error('unexpected apply result: ' + res);

    holder = {
      ctor: function(a) { this.val = a; },
      target: function() {}
    };
    holder.target.prototype = { protoTag: 't' };
    const ctorArgs = new Proxy({}, {
      get(_, prop) {
        if (prop === 'length') {
          holder = null;
          collect();
          return 1;
        }
        collect();
        return 99;
      }
    });
    const inst = Reflect.construct(holder.ctor, ctorArgs, holder.target);
    if (inst.val !== 99 || inst.protoTag !== 't') {
      throw new Error('unexpected construct result');
    }
  )");
}

TEST_F(CommonQjsTest, ProxyRevokeAndGeneratorReleaseOrder) {
  EvalOrFail(ctx_, R"(
    const { proxy, revoke } = Proxy.revocable({ a: 1 }, { get() { return 2; } });
    if (proxy.a !== 2) throw new Error('before revoke');
    revoke();
    revoke();
    let threw = false;
    try { void proxy.a; } catch (e) { threw = e instanceof TypeError; }
    if (!threw) throw new Error('expected TypeError after revoke');

    function* gen() {
      try { yield 1; } finally {}
    }
    const g = gen();
    if (g.return(42).value !== 42) throw new Error('gen return');
    if (g.next().done !== true) throw new Error('gen completed');
  )");

  LEPUS_Throw(ctx_, LEPUS_NewInt32(ctx_, 1));
  LEPUS_Throw(ctx_, LEPUS_NewInt32(ctx_, 2));
  LEPUSValue exc = LEPUS_GetException(ctx_);
  int32_t code = 0;
  ASSERT_EQ(LEPUS_ToInt32(ctx_, &code, exc), 0);
  EXPECT_EQ(code, 2);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, exc);
}

TEST_F(CommonQjsTest, DeepCopyPromiseSpeciesGetterMutatesParentAndFastArray) {
  JS_AddStructuredClone(ctx_);
  auto collect = LEPUS_NewCFunction(
      ctx_,
      [](LEPUSContext* ctx, LEPUSValue, int32_t, LEPUSValue*) {
        LEPUS_RunGC(LEPUS_GetRuntime(ctx));
        return LEPUS_UNDEFINED;
      },
      "collect", 0);
  ASSERT_GE(LEPUS_SetPropertyStr(ctx_, ctx_->global_obj, "collect", collect),
            0);

  EvalOrFail(ctx_, R"(
    const outer = {};
    for (let i = 0; i < 40; ++i) outer['k' + i] = i;
    const p = Promise.resolve(7);
    Object.defineProperty(p, 'constructor', {
      get() {
        for (let i = 0; i < 300; ++i) outer['x' + i] = i;
        for (let i = 0; i < 40; ++i) delete outer['k' + i];
        collect();
        return Promise;
      }
    });
    outer.p = p;
    outer.tail = 123;
    const clonedObj = structuredClone(outer);
    if (clonedObj.k0 !== 0 || clonedObj.k39 !== 39 || clonedObj.tail !== 123) {
      throw new Error('object snapshot mismatch');
    }

    const arr = [10, Promise.resolve(8), 30, 40];
    Object.defineProperty(arr[1], 'constructor', {
      get() {
        arr.length = 0;
        for (let i = 0; i < 200; ++i) arr.push(i + 1000);
        collect();
        return Promise;
      }
    });
    const clonedArr = structuredClone(arr);
    if (clonedArr[0] !== 10 || clonedArr[2] !== 30 || clonedArr[3] !== 40) {
      throw new Error('array snapshot mismatch');
    }
  )");
}

TEST_F(CommonQjsTest, SeparableRopeStrictEqAndWrapperUnderMemoryCap) {
  EvalOrFail(ctx_, R"(
    let s = 'abcd';
    let t = 'abcd';
    for (let i = 0; i < 16; ++i) {
      s = s + s;
      t = t + t;
    }
    // Depth > 60 rope as well
    let deep1 = 'x';
    let deep2 = 'x';
    for (let i = 0; i < 80; ++i) {
      deep1 = deep1 + 'a';
      deep2 = deep2 + 'a';
    }
    globalThis.ropeA = s;
    globalThis.ropeB = t;
    globalThis.deepA = deep1;
    globalThis.deepB = deep2;
    globalThis.strWrap = new String(s);
    globalThis.ropeMap = new Map([[deep1, 77]]);
  )");

  size_t current_heap = LEPUS_GetHeapSize(rt_);
  // Cap heap tightly so flattening a 256KB rope fails with OOM, while leaf
  // walking requires zero JS heap memory.
  LEPUS_SetMemoryLimit(rt_, current_heap + 8 * 1024);

  LEPUSValue rope_a = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "ropeA");
  LEPUSValue rope_b = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "ropeB");
  LEPUSValue deep_a = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "deepA");
  LEPUSValue deep_b = LEPUS_GetPropertyStr(ctx_, ctx_->global_obj, "deepB");
  HandleScope scope(ctx_, &rope_a, HANDLE_TYPE_LEPUS_VALUE);
  scope.PushHandle(&rope_b, HANDLE_TYPE_LEPUS_VALUE);
  scope.PushHandle(&deep_a, HANDLE_TYPE_LEPUS_VALUE);
  scope.PushHandle(&deep_b, HANDLE_TYPE_LEPUS_VALUE);

  // LEPUS_StrictEq takes ownership of both operands in reference counting mode.
  if (!ctx_->rt->gc_enable) {
    LEPUS_DupValue(ctx_, rope_a);
    LEPUS_DupValue(ctx_, rope_b);
  }
  EXPECT_EQ(LEPUS_StrictEq(ctx_, rope_a, rope_b), 1);
  EXPECT_TRUE(LEPUS_IsNull(ctx_->rt->current_exception));
  EXPECT_EQ(LEPUS_SameValue(ctx_, deep_a, deep_b), 1);
  EXPECT_TRUE(LEPUS_IsNull(ctx_->rt->current_exception));

  const char* check_expr =
      "(globalThis.ropeA === globalThis.ropeB) && "
      "!(globalThis.ropeA < globalThis.ropeB) && "
      "(globalThis.ropeMap.get(globalThis.deepB) === 77)";
  LEPUSValue cmp_res = LEPUS_Eval(ctx_, check_expr, strlen(check_expr),
                                  "rope_eq.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(cmp_res)) << js_get_exception_string(ctx_);
  EXPECT_EQ(LEPUS_ToBool(ctx_, cmp_res), 1);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, cmp_res);

  // Accessing indexed property on new String(rope) under OOM must throw cleanly
  // without corrupting the String wrapper's internal data slot.
  const char* wrap_idx = "globalThis.strWrap[0]";
  LEPUSValue idx_res = LEPUS_Eval(ctx_, wrap_idx, strlen(wrap_idx), "wrap.js",
                                  LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(idx_res)) {
    LEPUSValue exc = LEPUS_GetException(ctx_);
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, exc);
  } else if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, idx_res);
  }

  // Restore generous limit and verify wrapper is still intact.
  LEPUS_SetMemoryLimit(rt_, static_cast<size_t>(-1));
  LEPUSValue idx_after = LEPUS_Eval(ctx_, wrap_idx, strlen(wrap_idx),
                                    "wrap2.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(idx_after)) << js_get_exception_string(ctx_);
  const char* ch = LEPUS_ToCString(ctx_, idx_after);
  ASSERT_NE(ch, nullptr);
  EXPECT_STREQ(ch, "a");
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeCString(ctx_, ch);
    LEPUS_FreeValue(ctx_, idx_after);
    LEPUS_FreeValue(ctx_, rope_a);
    LEPUS_FreeValue(ctx_, rope_b);
    LEPUS_FreeValue(ctx_, deep_a);
    LEPUS_FreeValue(ctx_, deep_b);
  }
}

TEST_F(CommonQjsTest, ParserAndRegExpDeepRecursionThrowsStackOverflow) {
  EvalOrFail(ctx_, R"(
    let caught = 0;
    try { eval('!'.repeat(250000) + '0'); } catch (e) {
      if (e instanceof SyntaxError) caught++;
    }
    try { eval('{'.repeat(250000) + '}'.repeat(250000)); } catch (e) {
      if (e instanceof SyntaxError) caught++;
    }
    try { new RegExp('(?:'.repeat(250000) + 'a' + ')'.repeat(250000)); } catch (e) {
      if (e instanceof SyntaxError) caught++;
    }
    if (caught !== 3) {
      throw new Error('expected 3 SyntaxErrors, got ' + caught);
    }
  )");
}

#if !defined(_WIN32)
TEST_F(CommonQjsTest, EvalAndParseJsonOnGuardPageNonNulBuffer) {
  const size_t page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void* mapping = mmap(nullptr, page_size * 2, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(mapping, MAP_FAILED);
  ASSERT_EQ(mprotect(static_cast<uint8_t*>(mapping) + page_size, page_size,
                     PROT_NONE),
            0);

  const char expr[] = "123+456";
  const size_t expr_len = sizeof(expr) - 1;
  char* expr_tail = static_cast<char*>(mapping) + page_size - expr_len;
  memcpy(expr_tail, expr, expr_len);

  LEPUSValue eval_res =
      LEPUS_Eval(ctx_, expr_tail, expr_len, "guard.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(eval_res)) << js_get_exception_string(ctx_);
  int32_t sum = 0;
  ASSERT_EQ(LEPUS_ToInt32(ctx_, &sum, eval_res), 0);
  EXPECT_EQ(sum, 579);
  if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, eval_res);

  const char json_src[] = "{\"k\":789}";
  const size_t json_len = sizeof(json_src) - 1;
  char* json_tail = static_cast<char*>(mapping) + page_size - json_len;
  memcpy(json_tail, json_src, json_len);

  LEPUSValue parsed = LEPUS_ParseJSON(ctx_, json_tail, json_len, "guard.json");
  ASSERT_FALSE(LEPUS_IsException(parsed)) << js_get_exception_string(ctx_);
  HandleScope scope(ctx_, &parsed, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue k_val = LEPUS_GetPropertyStr(ctx_, parsed, "k");
  int32_t k_num = 0;
  ASSERT_EQ(LEPUS_ToInt32(ctx_, &k_num, k_val), 0);
  EXPECT_EQ(k_num, 789);
  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, k_val);
    LEPUS_FreeValue(ctx_, parsed);
  }

  munmap(mapping, page_size * 2);
}
#endif

TEST_F(CommonQjsTest, WriteObjectLepusDebugInfoOutsideOldTargetSdkDoesNotUAF) {
  ctx_->debuginfo_outside = 1;
  SetLynxTargetSdkVersion(ctx_, "2.0");

  const char* src = R"(
    function outer(x) {
      function inner(y) { return x + y; }
      return inner(20);
    }
    outer(22);
  )";
  LEPUSValue top_func =
      LEPUS_Eval(ctx_, src, strlen(src), "lepus_old_sdk.js",
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  ASSERT_FALSE(LEPUS_IsException(top_func)) << js_get_exception_string(ctx_);
  HandleScope scope(ctx_, &top_func, HANDLE_TYPE_LEPUS_VALUE);

  size_t out_len = 0;
  uint8_t* out_buf =
      LEPUS_WriteObject(ctx_, &out_len, top_func, LEPUS_WRITE_OBJ_BYTECODE);
  ASSERT_NE(out_buf, nullptr) << js_get_exception_string(ctx_);
  ASSERT_GT(out_len, 0u);
  scope.PushHandle(out_buf, HANDLE_TYPE_DIR_HEAP_OBJ);

  LEPUSValue res = LEPUS_EvalBinary(ctx_, out_buf, out_len, 0);
  ASSERT_FALSE(LEPUS_IsException(res)) << js_get_exception_string(ctx_);
  int32_t num = 0;
  ASSERT_EQ(LEPUS_ToInt32(ctx_, &num, res), 0);
  EXPECT_EQ(num, 42);

  if (!ctx_->rt->gc_enable) {
    LEPUS_FreeValue(ctx_, res);
    lepus_free(ctx_, out_buf);
    LEPUS_FreeValue(ctx_, top_func);
  }
}

}  // namespace common_qjs_test
