// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "gtest/gtest.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "quickjs/include/quickjs-libc.h"
#include "quickjs/include/quickjs.h"
#ifdef __cplusplus
}
#endif
#include "gc/trace-gc.h"
#include "quickjs/include/quickjs-inner.h"

namespace finalization_registry_test {

// Runs queued jobs the way a host does once its call into JS returns.
static LEPUSValue js_drain_jobs(LEPUSContext* ctx, LEPUSValueConst this_val,
                                int argc, LEPUSValueConst* argv) {
  LEPUSContext* job_ctx;
  int ret = 1;
  while (ret > 0) ret = LEPUS_ExecutePendingJob(ctx->rt, &job_ctx);
  return ret < 0 ? LEPUS_EXCEPTION : LEPUS_UNDEFINED;
}

class FinalizationRegistryTest : public ::testing::Test {
 protected:
  FinalizationRegistryTest() = default;
  ~FinalizationRegistryTest() override = default;

  void SetUp() override {
    rt_ = LEPUS_NewRuntime();
    ctx_ = LEPUS_NewContext(rt_);
    LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
    LEPUS_SetPropertyStr(
        ctx_, global, "drainJobs",
        LEPUS_NewCFunction(ctx_, js_drain_jobs, "drainJobs", 0));
    if (!LEPUS_IsGCMode(ctx_)) LEPUS_FreeValue(ctx_, global);
  }

  void TearDown() override {
    LEPUS_FreeContext(ctx_);
    LEPUS_FreeRuntime(rt_);
  }

  LEPUSContext* ctx_;
  LEPUSRuntime* rt_;
};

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
  if (count == 0) return result;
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

TEST_F(FinalizationRegistryTest, WrongParamTest) {
  const char* filename =
      TEST_CASE_DIR "finalization_registry_test/wrong_param_fg_test.js";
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
    std::string true_result =
        R"(TypeError: FinalizationRegistry: cleanup must be callable
    at <eval> ()" TEST_CASE_DIR
        R"(finalization_registry_test/wrong_param_fg_test.js:6:43))";
    true_result += "\n";

    // std::cout << "result: " << result << std::endl;
    ASSERT_TRUE(result == true_result);
  } else {
    if (!ctx_->rt->gc_enable) LEPUS_FreeValue(ctx_, val);
    ASSERT_TRUE(false);
  }
}

TEST_F(FinalizationRegistryTest, ClearWeakRefsBeforeCycleCleanupCallback) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();

  const char* source = R"(
    globalThis.cleanupCalled = false;
    globalThis.cleanupResult = "pending";
    var weakRef;
    var registry = new FinalizationRegistry(function() {
      var object = weakRef.deref();
      cleanupCalled = true;
      cleanupResult = object && object.ref && object.ref.name;
    });

    (function() {
      var first = { name: "first" };
      var second = { name: "second" };
      first.ref = second;
      second.ref = first;
      weakRef = new WeakRef(second);
      registry.register(first, "held value");
    })();
  )";

  LEPUSValue result = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  LEPUS_FreeValue(ctx_, result);

  LEPUS_RunGC(rt_);
  js_drain_jobs(ctx_, LEPUS_UNDEFINED, 0, nullptr);

  const char* check = "cleanupCalled === true && cleanupResult === undefined";
  result =
      LEPUS_Eval(ctx_, check, strlen(check), "test.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  EXPECT_TRUE(LEPUS_ToBool(ctx_, result));
  LEPUS_FreeValue(ctx_, result);
}

static LEPUSValue js_force_gc(LEPUSContext* ctx, LEPUSValueConst this_val,
                              int argc, LEPUSValueConst* argv) {
  LEPUS_RunGC(ctx->rt);
  return LEPUS_UNDEFINED;
}

class CollectionCleanupTest : public FinalizationRegistryTest {
 protected:
  void SetUp() override {
    FinalizationRegistryTest::SetUp();
    LEPUSValue global = LEPUS_GetGlobalObject(ctx_);
    ASSERT_EQ(1, LEPUS_SetPropertyStr(
                     ctx_, global, "forceGC",
                     LEPUS_NewCFunction(ctx_, js_force_gc, "forceGC", 0)));
    if (!LEPUS_IsGCMode(ctx_)) LEPUS_FreeValue(ctx_, global);
  }

  void Check(const char* source) {
    LEPUSValue result = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                                   LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_FALSE(LEPUS_IsException(result)) << js_get_exception_string(ctx_);
    EXPECT_TRUE(LEPUS_ToBool(ctx_, result));
    LEPUS_FreeValue(ctx_, result);
  }
};

TEST_F(CollectionCleanupTest, MapDeleteCommitsRecordBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var map = new Map();
      var calls = 0;
      var sawCommittedState = false;
      var registry = new FinalizationRegistry(function() {
        calls++;
        sawCommittedState = map.size === 0 && !map.has('victim');
        map.clear();
        map.set('added', 42);
      });
      (function() {
        var target = {};
        registry.register(target, 0);
        map.set('victim', target);
      })();
      var deleted = map.delete('victim');
      drainJobs();
      return deleted && calls === 1 && sawCommittedState && map.size === 1 &&
             map.get('added') === 42;
    })()
  )");
}

TEST_F(CollectionCleanupTest, MapClearCommitsAllRecordsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var map = new Map();
      var calls = 0;
      var sawCommittedState = false;
      var nestedDeleteResult = true;
      var registry = new FinalizationRegistry(function() {
        calls++;
        sawCommittedState = map.size === 0 && !map.has('first') &&
                            !map.has('second');
        nestedDeleteResult = map.delete('second');
        map.set('added', 42);
      });
      (function() {
        var target = {};
        registry.register(target, 0);
        map.set('first', target);
        map.set('second', 2);
      })();
      map.clear();
      drainJobs();
      return calls === 1 && sawCommittedState && !nestedDeleteResult &&
             map.size === 1 && map.get('added') === 42;
    })()
  )");
}

TEST_F(CollectionCleanupTest, SetClearCommitsAllRecordsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var set = new Set();
      var calls = 0;
      var sawCommittedState = false;
      var registry = new FinalizationRegistry(function() {
        calls++;
        sawCommittedState = set.size === 0;
        set.clear();
        set.add('added');
      });
      (function() {
        var target = {};
        registry.register(target, 0);
        set.add(target);
        set.add(2);
      })();
      set.clear();
      drainJobs();
      return calls === 1 && sawCommittedState && set.size === 1 &&
             set.has('added');
    })()
  )");
}

TEST_F(CollectionCleanupTest, WeakMapDeleteHidesRetiringValueFromCycleGC) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var weakMap = new WeakMap();
      var key = {};
      var calls = 0;
      var sawCommittedState = false;
      var registry = new FinalizationRegistry(function() {
        calls++;
        sawCommittedState = !weakMap.has(key);
        forceGC();
        weakMap.set(key, { replacement: true });
      });
      (function() {
        var target = {};
        registry.register(target, 0);
        weakMap.set(key, target);
      })();
      var deleted = weakMap.delete(key);
      drainJobs();
      return deleted && calls === 1 && sawCommittedState && weakMap.has(key) &&
             weakMap.get(key).replacement;
    })()
  )");
}

TEST_F(CollectionCleanupTest, WeakMapFinalizerSurvivesValueReleasingNextKey) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  // The first record's value holds the only strong reference to the second
  // record's key. Releasing that value while the WeakMap is finalized frees
  // the key, which unlinks and frees the second record.
  Check(R"(
    (function() {
      var calls = 0;
      var registry = new FinalizationRegistry(function() { calls++; });
      var first = {};
      var weakMap = new WeakMap();
      (function() {
        var second = {};
        registry.register(second, 0);
        weakMap.set(first, second);
        weakMap.set(second, 1);
      })();
      weakMap = null;
      drainJobs();
      return calls === 1;
    })()
  )");
}

TEST_F(CollectionCleanupTest, WeakMapFinalizerSurvivesValueChainAcrossRecords) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  // Every value keeps the next key alive, so finalizing the WeakMap frees all
  // the later keys from inside the release of the first value. The record
  // count is large enough to share hash buckets and to resize the table.
  Check(R"(
    (function() {
      var count = 200;
      var calls = 0;
      var registry = new FinalizationRegistry(function() { calls++; });
      var first = {};
      var weakMap = new WeakMap();
      (function() {
        var key = first;
        for (var i = 1; i < count; i++) {
          var next = {};
          registry.register(next, i);
          weakMap.set(key, next);
          key = next;
        }
        weakMap.set(key, 1);
        key = null;
        next = null;
      })();
      weakMap = null;
      drainJobs();
      return calls === count - 1;
    })()
  )");
}

TEST_F(CollectionCleanupTest, WeakMapFinalizerSurvivesValueReleasingLaterKeys) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  // One value keeps many later keys alive, none of them in the record right
  // after it. The records released before that value share hash buckets with
  // the records of those keys, so unlinking the latter must not write to the
  // former.
  Check(R"(
    (function() {
      var count = 64;
      var calls = 0;
      var registry = new FinalizationRegistry(function() { calls++; });
      var holder = {};
      var survivors = [];
      var weakMap = new WeakMap();
      (function() {
        var held = [];
        for (var i = 0; i < count; i++) {
          held.push({});
          registry.register(held[i], i);
        }
        for (var i = 0; i < count; i++) {
          var early = {};
          survivors.push(early);
          weakMap.set(early, i);
        }
        weakMap.set(holder, held);
        for (var i = 0; i < count; i++) {
          var late = {};
          survivors.push(late);
          weakMap.set(late, i);
          weakMap.set(held[i], i);
        }
      })();
      weakMap = null;
      drainJobs();
      return calls === count && survivors.length === 2 * count;
    })()
  )");
}

TEST_F(CollectionCleanupTest, MapClearKeepsIteratorRecordsAliveDuringCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var map = new Map();
      var iterator;
      var calls = 0;
      var sawCommittedState = false;
      var iteratorDone = false;
      var registry = new FinalizationRegistry(function() {
        calls++;
        sawCommittedState = map.size === 0;
        iteratorDone = iterator.next().done;
        map.set('added', 42);
      });
      (function() {
        var target = {};
        registry.register(target, 0);
        map.set('first', target);
        map.set('second', 2);
      })();
      iterator = map.values();
      iterator.next();
      map.clear();
      drainJobs();
      return calls === 1 && sawCommittedState && iteratorDone &&
             map.size === 1 && map.get('added') === 42;
    })()
  )");
}

TEST_F(CollectionCleanupTest, MapIteratorExhaustionCommitsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      function check(method) {
        var iterator;
        var calls = 0;
        var nestedResult;
        var registry = new FinalizationRegistry(function() {
          calls++;
          nestedResult = iterator.next();
        });
        (function() {
          var map = new Map([['key', 42]]);
          // Trigger cleanup before records are freed so an incorrect nested
          // yield remains safe to inspect.
          registry.register(map, 0);
          iterator = map[method]();
          if (iterator.next().done) throw new Error('missing map entry');
        })();
        var result = iterator.next();
        var repeated = iterator.next();
        drainJobs();
        return calls === 1 && nestedResult.done === true &&
               nestedResult.value === undefined && result.done === true &&
               result.value === undefined && repeated.done === true &&
               repeated.value === undefined;
      }
      return ['keys', 'values', 'entries', Symbol.iterator].every(check);
    })()
  )");
}

TEST_F(CollectionCleanupTest, SetIteratorExhaustionCommitsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      function check(method) {
        var iterator;
        var calls = 0;
        var nestedResult;
        var registry = new FinalizationRegistry(function() {
          calls++;
          nestedResult = iterator.next();
        });
        (function() {
          var set = new Set([42]);
          registry.register(set, 0);
          iterator = set[method]();
          if (iterator.next().done) throw new Error('missing set entry');
        })();
        var result = iterator.next();
        var repeated = iterator.next();
        drainJobs();
        return calls === 1 && nestedResult.done === true &&
               nestedResult.value === undefined && result.done === true &&
               result.value === undefined && repeated.done === true &&
               repeated.value === undefined;
      }
      return ['keys', 'values', 'entries', Symbol.iterator].every(check);
    })()
  )");
}

TEST_F(CollectionCleanupTest, ArrayIteratorExhaustionCommitsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      function check(method) {
        var iterator;
        var calls = 0;
        var nestedResult;
        var registry = new FinalizationRegistry(function() {
          calls++;
          nestedResult = iterator.next();
        });
        (function() {
          var array = [42];
          registry.register(array, 0);
          iterator = array[method]();
          if (iterator.next().done) throw new Error('missing array element');
        })();
        var result = iterator.next();
        var repeated = iterator.next();
        drainJobs();
        return calls === 1 && nestedResult.done === true &&
               nestedResult.value === undefined && result.done === true &&
               result.value === undefined && repeated.done === true &&
               repeated.value === undefined;
      }
      return ['keys', 'values', 'entries', Symbol.iterator].every(check);
    })()
  )");
}

TEST_F(FinalizationRegistryTest, DeletePropertyCommitsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();

  const char* source = R"(
    (function() {
      for (var mode = 0; mode < 3; mode++) {
        for (var recreate = 0; recreate < 2; recreate++) {
          var receiver = { keep: 17 };
          var calls = 0;
          var consistent = true;
          var registry = new FinalizationRegistry(function() {
            calls++;
            var hasSlot = Object.getOwnPropertyNames(receiver).indexOf('slot') >= 0;
            consistent = consistent && hasSlot === (recreate === 1 && calls > 1);
            for (var i = 0; i < 64; i++) receiver['field' + calls + '_' + i] = i;
            if (recreate === 1 && calls === 1) receiver.slot = 42;
          });
          if (mode === 0) {
            receiver.slot = new ArrayBuffer(8);
            registry.register(receiver.slot, 0);
          } else {
            var getter = function() { return 1; };
            var setter = mode === 1 ? function(v) {} : getter;
            Object.defineProperty(receiver, 'slot', {
              get: getter, set: setter, enumerable: true, configurable: true
            });
            registry.register(getter, 0);
            if (mode === 1) registry.register(setter, 1);
            getter = null;
            setter = null;
          }
          if (!delete receiver.slot || calls !== 0) return false;
          drainJobs();
          if (!consistent || calls !== (mode === 1 ? 2 : 1)) return false;
          var names = Object.getOwnPropertyNames(receiver);
          var descriptor = Object.getOwnPropertyDescriptor(receiver, 'slot');
          if (names.length !== 1 + calls * 64 + recreate || receiver.keep !== 17 ||
              receiver.field1_63 !== 63) return false;
          if (recreate === 0 && (descriptor !== undefined || 'slot' in receiver))
            return false;
          if (recreate === 1 && (!descriptor || descriptor.value !== 42 ||
              !descriptor.writable || !descriptor.enumerable ||
              !descriptor.configurable)) return false;
        }
      }
      return true;
    })()
  )";
  LEPUSValue result = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result)) << js_get_exception_string(ctx_);
  EXPECT_TRUE(LEPUS_ToBool(ctx_, result));
  LEPUS_FreeValue(ctx_, result);
}

TEST_F(FinalizationRegistryTest, DefinePropertyCommitsFlagsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();

  // Only inspect property names in the callback, not the retiring value.
  // This detects the old ordering without accessing invalid object storage.
  const char* source = R"(
    (function() {
      var receiver = { slot: {} };
      var calls = 0;
      var sawCommittedFlags = false;
      var registry = new FinalizationRegistry(function() {
        calls++;
        sawCommittedFlags = Object.keys(receiver).indexOf('slot') === -1;
      });
      registry.register(receiver.slot, 0);
      Object.defineProperty(receiver, 'slot', {
        value: 42, writable: false, enumerable: false, configurable: false
      });
      drainJobs();
      var descriptor = Object.getOwnPropertyDescriptor(receiver, 'slot');
      return calls === 1 && sawCommittedFlags && descriptor.value === 42 &&
             !descriptor.writable && !descriptor.enumerable &&
             !descriptor.configurable;
    })()
  )";
  LEPUSValue result = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result)) << js_get_exception_string(ctx_);
  EXPECT_TRUE(LEPUS_ToBool(ctx_, result));
  LEPUS_FreeValue(ctx_, result);
}

class DefinePropertyCleanupTest : public FinalizationRegistryTest {
 protected:
  void Check(const char* source) {
    LEPUSValue result = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                                   LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_FALSE(LEPUS_IsException(result)) << js_get_exception_string(ctx_);
    EXPECT_TRUE(LEPUS_ToBool(ctx_, result));
    LEPUS_FreeValue(ctx_, result);
  }
};

TEST_F(DefinePropertyCleanupTest, ReceiverMutationAfterCommit) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      for (var action = 0; action < 3; action++) {
        var receiver = { slot: {} };
        var calls = 0;
        var consistent = false;
        var registry = new FinalizationRegistry(function() {
          calls++;
          var d = Object.getOwnPropertyDescriptor(receiver, 'slot');
          consistent = d.value === 42 && !d.writable && !d.enumerable &&
                       d.configurable;
          // Exercise ordinary growth only; no heap reclamation or forged data.
          for (var i = 0; i < 64; i++) receiver['field' + i] = i;
          if (action === 1) delete receiver.slot;
          if (action === 2)
            Object.defineProperty(receiver, 'slot', {
              get: function() { return 73; }, configurable: true
            });
        });
        registry.register(receiver.slot, 0);
        Object.defineProperty(receiver, 'slot', {
          value: 42, writable: false, enumerable: false, configurable: true
        });
        drainJobs();
        if (calls !== 1 || !consistent || receiver.field63 !== 63) return false;
        if (action === 0 && receiver.slot !== 42) return false;
        if (action === 1 && Object.prototype.hasOwnProperty.call(receiver, 'slot'))
          return false;
        if (action === 2 && receiver.slot !== 73) return false;
      }
      return true;
    })()
  )");
}

TEST_F(DefinePropertyCleanupTest, AccessorTransitions) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      // data -> accessor, accessor -> data, getter/setter replacements,
      // including releasing two references to the same function.
      for (var mode = 0; mode < 6; mode++) {
        var receiver = {};
        var newGet = function() { return 42; };
        var newSet = function(v) {};
        var calls = 0;
        var consistent = true;
        var registry = new FinalizationRegistry(function() {
          calls++;
          var d = Object.getOwnPropertyDescriptor(receiver, 'slot');
          if (mode === 1 || mode === 5)
            consistent = consistent && d.value === 42 && !d.writable;
          else
            consistent = consistent && d.get === newGet && d.set === newSet;
          consistent = consistent && !d.enumerable && d.configurable;
          for (var i = 0; i < 64; i++) receiver['field' + i] = i;
        });
        if (mode === 0) {
          receiver.slot = {};
          registry.register(receiver.slot, 0);
        } else {
          var oldGet = mode === 3 ? newGet : function() { return 1; };
          var oldSet = mode === 2 ? newSet : function(v) {};
          if (mode === 5) oldSet = oldGet;
          Object.defineProperty(receiver, 'slot', {
            get: oldGet, set: oldSet, enumerable: true, configurable: true
          });
          if (mode !== 3) registry.register(oldGet, 0);
          if (mode !== 2 && mode !== 5) registry.register(oldSet, 1);
          oldGet = null;
          oldSet = null;
        }
        if (mode === 1 || mode === 5)
          Object.defineProperty(receiver, 'slot', {
            value: 42, writable: false, enumerable: false
          });
        else if (mode === 2)
          Object.defineProperty(receiver, 'slot', {
            get: newGet, enumerable: false
          });
        else if (mode === 3)
          Object.defineProperty(receiver, 'slot', {
            set: newSet, enumerable: false
          });
        else
          Object.defineProperty(receiver, 'slot', {
            get: newGet, set: newSet, enumerable: false
          });
        drainJobs();
        var expectedCalls = mode === 1 || mode === 4 ? 2 : 1;
        if (!consistent || calls !== expectedCalls || receiver.slot !== 42)
          return false;
      }
      return true;
    })()
  )");
}

TEST_F(DefinePropertyCleanupTest, MappedArgumentsTransitions) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      for (var mode = 0; mode < 3; mode++) {
        var receiver;
        var calls = 0;
        var consistent = false;
        var newGet = function() { return 42; };
        var registry = new FinalizationRegistry(function() {
          calls++;
          var d = Object.getOwnPropertyDescriptor(receiver, '0');
          consistent = !d.enumerable && d.configurable &&
            (mode === 2 ? d.get === newGet :
             d.value === 42 && d.writable === (mode === 0));
          for (var i = 0; i < 64; i++) receiver['field' + i] = i;
        });
        (function(value) {
          registry.register(value, 0);
          receiver = arguments;
        })({});
        if (mode === 0)
          Object.defineProperty(receiver, '0', { value: 42, enumerable: false });
        else if (mode === 1)
          Object.defineProperty(receiver, '0', {
            value: 42, writable: false, enumerable: false
          });
        else
          Object.defineProperty(receiver, '0', { get: newGet, enumerable: false });
        drainJobs();
        if (calls !== 1 || !consistent || receiver[0] !== 42) return false;
      }
      return true;
    })()
  )");
}

TEST_F(DefinePropertyCleanupTest, SameValueRetainsOwnership) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var calls = 0;
      var registry = new FinalizationRegistry(function() { calls++; });
      var receiver = { slot: {} };
      registry.register(receiver.slot, 0);
      Object.defineProperty(receiver, 'slot', { value: receiver.slot });
      if (calls !== 0) return false;
      delete receiver.slot;
      drainJobs();
      if (calls !== 1) return false;
      Object.defineProperty(receiver, 'slot', {
        get: function() { return 42; }, configurable: true
      });
      var getter = Object.getOwnPropertyDescriptor(receiver, 'slot').get;
      registry.register(getter, 0);
      Object.defineProperty(receiver, 'slot', { get: getter });
      getter = null;
      if (calls !== 1 || receiver.slot !== 42) return false;
      delete receiver.slot;
      drainJobs();
      return calls === 2;
    })()
  )");
}

TEST_F(DefinePropertyCleanupTest, ShapeAllocationFailurePreservesDataProperty) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  LEPUSValue receiver = LEPUS_NewObject(ctx_);
  LEPUSValue sibling = LEPUS_NewObject(ctx_);
  LEPUSValue old_value = LEPUS_NewObject(ctx_);
  ASSERT_EQ(1, LEPUS_DefinePropertyValueStr(ctx_, receiver, "slot",
                                            LEPUS_DupValue(ctx_, old_value),
                                            LEPUS_PROP_C_W_E));
  ASSERT_EQ(
      1, LEPUS_DefinePropertyValueStr(
             ctx_, sibling, "slot", LEPUS_NewInt32(ctx_, 1), LEPUS_PROP_C_W_E));
  ASSERT_EQ(LEPUS_VALUE_GET_OBJ(receiver)->shape,
            LEPUS_VALUE_GET_OBJ(sibling)->shape);
  JSAtom atom = LEPUS_NewAtom(ctx_, "slot");
  size_t saved_limit = rt_->malloc_state.malloc_limit;
  LEPUS_SetMemoryLimit(rt_, 0);
  int result = LEPUS_DefineProperty(
      ctx_, receiver, atom, LEPUS_NewInt32(ctx_, 42), LEPUS_UNDEFINED,
      LEPUS_UNDEFINED, LEPUS_PROP_HAS_VALUE | LEPUS_PROP_HAS_ENUMERABLE);
  LEPUS_SetMemoryLimit(rt_, saved_limit);
  EXPECT_EQ(-1, result);
  LEPUS_FreeValue(ctx_, LEPUS_GetException(ctx_));
  LEPUSPropertyDescriptor descriptor;
  ASSERT_EQ(1, LEPUS_GetOwnProperty(ctx_, &descriptor, receiver, atom));
  EXPECT_EQ(LEPUS_VALUE_GET_PTR(old_value),
            LEPUS_VALUE_GET_PTR(descriptor.value));
  EXPECT_EQ(LEPUS_PROP_C_W_E, descriptor.flags & LEPUS_PROP_C_W_E);
  LEPUS_FreeValue(ctx_, descriptor.value);
  LEPUS_FreeValue(ctx_, descriptor.getter);
  LEPUS_FreeValue(ctx_, descriptor.setter);
  LEPUS_FreeAtom(ctx_, atom);
  LEPUS_FreeValue(ctx_, old_value);
  LEPUS_FreeValue(ctx_, receiver);
  LEPUS_FreeValue(ctx_, sibling);
}

TEST_F(FinalizationRegistryTest, SetPrototypeCommitsBeforeCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();

  const char* source = R"(
    (function() {
      function check(replacement, action, useReflect) {
        var receiver = Object.create({ retired: true });
        var nestedPrototype = { inherited: 73 };
        var calls = 0;
        var sawCommittedPrototype = false;
        if (action === 1)
          for (var i = 0; i < 64; i++) receiver['field' + i] = i;
        var registry = new FinalizationRegistry(function() {
          calls++;
          sawCommittedPrototype = Object.getPrototypeOf(receiver) === replacement;
          if (action === 1) {
            for (var i = 0; i < 64; i++) delete receiver['field' + i];
            receiver.afterCleanup = 42;
          } else {
            for (var i = 0; i < 64; i++) receiver['field' + i] = i;
          }
          if (action === 2) Object.setPrototypeOf(receiver, nestedPrototype);
        });
        registry.register(Object.getPrototypeOf(receiver), 0);
        var result = useReflect ? Reflect.setPrototypeOf(receiver, replacement) :
                                  Object.setPrototypeOf(receiver, replacement);
        drainJobs();
        var expected = action === 2 ? nestedPrototype : replacement;
        if (result !== (useReflect ? true : receiver) || calls !== 1 ||
            !sawCommittedPrototype || Object.getPrototypeOf(receiver) !== expected)
          return false;
        if (receiver.retired !== undefined ||
            receiver.inherited !== (expected === null ? undefined : expected.inherited))
          return false;
        if (action === 1)
          return Object.keys(receiver).length === 1 && receiver.afterCleanup === 42;
        return receiver.field63 === 63;
      }
      for (var action = 0; action < 3; action++) {
        for (var useReflect = 0; useReflect < 2; useReflect++) {
          if (!check({ inherited: 42 }, action, useReflect) ||
              !check(null, action, useReflect)) return false;
        }
      }
      return true;
    })()
  )";
  LEPUSValue result = LEPUS_Eval(ctx_, source, strlen(source), "test.js",
                                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result)) << js_get_exception_string(ctx_);
  EXPECT_TRUE(LEPUS_ToBool(ctx_, result));
  LEPUS_FreeValue(ctx_, result);
}

class ProxyTrapLifetimeTest : public DefinePropertyCleanupTest {
 protected:
  // detach() returns a host whose prototype slot owns the only reference to a
  // proxy; its `name` trap empties that slot before running `act`.
  void CheckDetached(const std::string& body) {
    const std::string source = R"((function() {
      function F() {}
      function detach(name, act, target) {
        var host, handler = {};
        handler[name] = function() {
          Object.setPrototypeOf(host, null);
          return act();
        };
        return host = Object.create(new Proxy(target || {}, handler));
      }
      function chained() { return Object.create(F.prototype); }
    )" + body + "})()";
    Check(source.c_str());
  }
};

TEST_F(ProxyTrapLifetimeTest, Get) {
  CheckDetached("return detach('get', function() { return 8; }).key === 8;");
}

TEST_F(ProxyTrapLifetimeTest, Set) {
  CheckDetached(R"(
    detach('set', function() { return true; }).key = 1;
    return true;
  )");
}

TEST_F(ProxyTrapLifetimeTest, Has) {
  CheckDetached("return !('key' in detach('has', function() {}));");
}

TEST_F(ProxyTrapLifetimeTest, ForInOwnKeys) {
  CheckDetached(R"(
    for (var k in detach('ownKeys', function() { return []; })) return false;
    return true;
  )");
}

TEST_F(ProxyTrapLifetimeTest, ForInDescriptor) {
  CheckDetached(R"(
    var host = detach('getOwnPropertyDescriptor', function() {}, { a: 1 });
    for (var k in host) return false;
    return true;
  )");
}

TEST_F(ProxyTrapLifetimeTest, InstanceOf) {
  CheckDetached("return detach('getPrototypeOf', chained) instanceof F;");
}

TEST_F(ProxyTrapLifetimeTest, IsPrototypeOf) {
  CheckDetached(
      "return F.prototype.isPrototypeOf(detach('getPrototypeOf', chained));");
}

TEST_F(ProxyTrapLifetimeTest, LookupGetter) {
  CheckDetached(R"(
    Object.defineProperty(F.prototype, 'x', { get: function() {} });
    var host = detach('getPrototypeOf', chained);
    return typeof host.__lookupGetter__('x') === 'function';
  )");
}

TEST_F(ProxyTrapLifetimeTest, RevokeInsideTrap) {
  CheckDetached(R"(
    var host, revoke;
    (function(r) {
      revoke = r.revoke;
      host = Object.create(r.proxy);
    })(Proxy.revocable({}, { get: function() {
      revoke();
      Object.setPrototypeOf(host, null);
      return 8;
    } }));
    return host.key === 8;
  )");
}

TEST_F(ProxyTrapLifetimeTest, TargetIsExtensibleDetachesOuterProxy) {
  CheckDetached(R"(
    var host = Object.create(new Proxy(new Proxy({}, {
      isExtensible: function() {
        Object.setPrototypeOf(host, null);
        return true;
      },
    }), { ownKeys: function() { return []; } }));
    for (var k in host) return false;
    return true;
  )");
}

class DeletePropertyCleanupTest : public DefinePropertyCleanupTest {};

TEST_F(DeletePropertyCleanupTest, CommitsBeforeCleanupGrowsReceiver) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      // mode 0: data value, 1: accessor, 2: cleanup re-adds the key.
      for (var mode = 0; mode < 3; mode++) {
        var receiver = {};
        var calls = 0;
        var committed = false;
        var registry = new FinalizationRegistry(function() {
          calls++;
          committed = !Object.prototype.hasOwnProperty.call(receiver, 'slot');
          // Growth moves the property storage and rehashes every live slot.
          for (var i = 0; i < 64; i++) receiver['field' + i] = i;
          if (mode === 2) receiver.slot = 73;
        });
        var value = mode === 1 ? function() {} : new ArrayBuffer(8);
        registry.register(value, 0);
        if (mode === 1)
          Object.defineProperty(receiver, 'slot', { get: value, configurable: true });
        else
          receiver.slot = value;
        value = null;
        if (!(delete receiver.slot)) return false;
        drainJobs();
        if (calls !== 1 || !committed || receiver.field63 !== 63) return false;
        var names = Object.getOwnPropertyNames(receiver);
        var expected = mode === 2 ? 73 : undefined;
        if (receiver.slot !== expected ||
            names.length !== (mode === 2 ? 65 : 64)) return false;
      }
      return true;
    })()
  )");
}

TEST_F(DeletePropertyCleanupTest, DyingObjectIsNotRevivedByWeakRef) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var weak;
      var revived;
      var calls = 0;
      var registry = new FinalizationRegistry(function() {
        calls++;
        revived = weak.deref();
      });
      (function() {
        var dying = { child: {} };
        registry.register(dying.child, 0);
        weak = new WeakRef(dying);
      })();
      drainJobs();
      return calls === 1 && revived === undefined && weak.deref() === undefined;
    })()
  )");
}

TEST_F(DeletePropertyCleanupTest, AccessorCleanupPreservesReaddedProperty) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      // Exercise two distinct functions, a shared function, and a setter only.
      for (var mode = 0; mode < 3; mode++) {
        var receiver = {};
        var calls = 0;
        var consistent = true;
        var registry = new FinalizationRegistry(function() {
          calls++;
          consistent = consistent && (calls === 1 ?
              !Object.prototype.hasOwnProperty.call(receiver, 'slot') :
              receiver.slot === 73);
          for (var i = 0; i < 64; i++) receiver['field' + i] = i;
          receiver.slot = 73;
        });
        var getter = mode === 2 ? undefined : function() {};
        var setter = mode === 1 ? getter : function(v) {};
        if (getter) registry.register(getter, 0);
        if (setter !== getter) registry.register(setter, 1);
        Object.defineProperty(receiver, 'slot', {
          get: getter, set: setter, configurable: true
        });
        getter = setter = null;
        if (!Reflect.deleteProperty(receiver, 'slot')) return false;
        drainJobs();
        if (!consistent || calls !== (mode === 0 ? 2 : 1) || receiver.slot !== 73 ||
            receiver.field63 !== 63 || Object.keys(receiver).length !== 65)
          return false;
      }
      return true;
    })()
  )");
}

TEST_F(CollectionCleanupTest, CycleCollectedRegistryQueuesNoCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  // The sweep frees the callback regardless of refcount, so no job may keep it.
  Check(R"(
    (function() {
      var calls = 0;
      (function() {
        var target = {};
        var registry = new FinalizationRegistry(function() { calls++; });
        target.registry = registry;
        registry.target = target;
        registry.register(target, {});
      })();
      forceGC();
      drainJobs();
      return calls === 0;
    })()
  )");
}

TEST_F(FinalizationRegistryTest, FreeingContextDropsItsQueuedCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  LEPUSContext* other = LEPUS_NewContext(rt_);
  const char* source =
      "var registry = new FinalizationRegistry(() => {}); "
      "registry.register({}, 0);";
  LEPUSValue result = LEPUS_Eval(other, source, strlen(source), "test.js",
                                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  LEPUS_FreeValue(other, result);
  ASSERT_TRUE(LEPUS_IsJobPending(rt_));
  LEPUS_FreeContext(other);
  EXPECT_FALSE(LEPUS_IsJobPending(rt_));
}

TEST_F(CollectionCleanupTest, ThrowingCleanupKeepsJobQueueRunning) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  Check(R"(
    (function() {
      var calls = 0;
      var registry = new FinalizationRegistry(function() {
        calls++;
        throw new Error('cleanup');
      });
      registry.register({}, 0);
      registry.register({}, 1);
      drainJobs();
      return calls === 2;
    })()
  )");
}

#ifdef ENABLE_LEPUSNG
TEST_F(FinalizationRegistryTest,
       CycleCollectedLepusRefHeldValueQueuesNoCleanup) {
  if (LEPUS_IsGCMode(ctx_)) GTEST_SKIP();
  // The cleanup outlives the cycle; the target is created first so the sweep
  // releases it before the registry.
  const char* source =
      "var cleanup = function() {};"
      "(function(held) {"
      "  var target = {};"
      "  var registry = new FinalizationRegistry(cleanup);"
      "  target.registry = registry;"
      "  registry.target = target;"
      "  registry.register(target, held);"
      "})";
  LEPUSValue register_in_cycle = LEPUS_Eval(ctx_, source, strlen(source),
                                            "test.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(register_in_cycle));

  LEPUSValue held = LEPUS_NewLepusWrap(ctx_, nullptr, 0);
  // The ToObject cache, as JSRef2Value fills it, dies with the cycle.
  static_cast<LEPUSLepusRef*>(LEPUS_VALUE_GET_PTR(held))->lepus_val =
      LEPUS_NewObject(ctx_);
  LEPUSValue result =
      LEPUS_Call(ctx_, register_in_cycle, LEPUS_UNDEFINED, 1, &held);
  ASSERT_FALSE(LEPUS_IsException(result));
  LEPUS_FreeValue(ctx_, result);
  LEPUS_FreeValue(ctx_, register_in_cycle);
  LEPUS_FreeValue(ctx_, held);

  LEPUS_RunGC(rt_);
  EXPECT_FALSE(LEPUS_IsJobPending(rt_));
}
#endif

}  // namespace finalization_registry_test
