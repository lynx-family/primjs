#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gc/collector.h"
#include "test_base.h"

namespace heap_test {

static LEPUSValue ReturnFortyTwo(LEPUSContext *ctx, LEPUSValueConst, int,
                                 LEPUSValueConst *) {
  return LEPUS_NewInt32(ctx, 42);
}

static LEPUSValue InitializeFortyThree(LEPUSContext *ctx, LEPUSObject *, JSAtom,
                                       void *) {
  return LEPUS_NewInt32(ctx, 43);
}

static LEPUSValue CountAutoInitCalls(LEPUSContext *ctx, LEPUSObject *, JSAtom,
                                     void *opaque) {
  ++*static_cast<int *>(opaque);
  return LEPUS_NewInt32(ctx, 45);
}

class HeapTest : public TestBase {
 public:
  HeapTest() : TestBase() {}
  void SetUp() override {
    TestBase::SetUp();
    ctx = get_ctx();
  }

  LEPUSContext *ctx;
};

TEST_F(HeapTest, TestEmpty) {}

constexpr size_t kLargeStringLength = ROS_GC::RosAllocImpl::kLargeObjSize * 2;
constexpr size_t kHugeArrayBufferLength =
    ROS_GC::RosAllocImpl::kHugeObjSize + 4096;
constexpr size_t kMinimumMemorySlotGrowths[] = {0, kLargeStringLength,
                                                kHugeArrayBufferLength};
constexpr size_t kExpectedMemorySlotCount = 1u << 8;
constexpr uint32_t kExpectedMaxGCPayloadSize =
    (static_cast<uint32_t>(1) << 31) - 1;
constexpr size_t kLargeArrayBufferLength = 128u * 1024 * 1024;

struct MemorySlotCheckState {
  LEPUSRuntime *rt;
  int32_t slot;
  size_t previous;
  size_t checkpoint_count;
};

#ifdef ENABLE_COMPATIBLE_MM
struct MemorySlotDumpSnapshot {
  bool concurrent_mark;
  bool concurrent_sweep;
  int32_t max_slot;
  int32_t selected_slot;
  size_t selected_slot_bytes;
};

class MemorySlotDumpObserver final : public GCObserver {
 public:
  MemorySlotDumpObserver(LEPUSRuntime *rt, int32_t *selected_slot)
      : rt_(rt), selected_slot_(selected_slot) {}

  void OnGC(std::string) override {
    size_t slots[LEPUS_MEMORY_SIZE_SLOTS] = {};
    MemorySlotDumpSnapshot snapshot = {
        rt_->ros_->GetConcurrentMarkState(),
        rt_->ros_->GetConcurrentSweepState(),
        LEPUS_DumpMemorySlots(rt_, slots),
        *selected_slot_,
        0,
    };
    snapshot.selected_slot_bytes = slots[snapshot.selected_slot];
    snapshots.push_back(snapshot);
  }

  std::vector<MemorySlotDumpSnapshot> snapshots;

 private:
  LEPUSRuntime *rt_;
  int32_t *selected_slot_;
};

class ScopedGCObserverRegistration {
 public:
  ScopedGCObserverRegistration(LEPUSRuntime *rt, GCObserver *observer)
      : rt_(rt) {
    LEPUS_SetGCObserver(rt_, observer);
  }
  ~ScopedGCObserverRegistration() { LEPUS_SetGCObserver(rt_, nullptr); }

 private:
  LEPUSRuntime *rt_;
};
#endif

static size_t LoadCommittedMemorySlot(LEPUSRuntime *rt, int32_t slot) {
  EXPECT_GE(slot, LEPUS_MEMORY_CATEGORY_UNKNOWN);
  EXPECT_LT(slot, LEPUS_MEMORY_SIZE_SLOTS);
  return __atomic_load_n(&rt->malloc_state.memory_size_slots[slot],
                         __ATOMIC_RELAXED);
}

static size_t LoadMemorySlot(LEPUSRuntime *rt, int32_t slot) {
#ifdef ENABLE_COMPATIBLE_MM
  if (rt->gc_enable && rt->ros_->HasMemoryTracking()) {
    rt->ros_->FlushPendingMemorySlotAllocations();
  }
#endif
  return LoadCommittedMemorySlot(rt, slot);
}

static void ExpectNoUnknownAllocations(LEPUSRuntime *rt) {
  EXPECT_EQ(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_UNKNOWN), 0u);
}

static LEPUSValue CheckMemorySlotGrowth(LEPUSContext *ctx,
                                        LEPUSValueConst this_val, int argc,
                                        LEPUSValueConst *argv) {
  auto *state =
      static_cast<MemorySlotCheckState *>(LEPUS_GetContextOpaque(ctx));
  if (!state) {
    ADD_FAILURE() << "missing memory slot check state";
    return LEPUS_UNDEFINED;
  }
  if (state->checkpoint_count >= sizeof(kMinimumMemorySlotGrowths) /
                                     sizeof(kMinimumMemorySlotGrowths[0])) {
    ADD_FAILURE() << "unexpected memory slot checkpoint";
    return LEPUS_UNDEFINED;
  }

  size_t current = LoadMemorySlot(state->rt, state->slot);
  if (current <= state->previous) {
    ADD_FAILURE() << "memory slot did not increase";
  } else {
    EXPECT_GT(current - state->previous,
              kMinimumMemorySlotGrowths[state->checkpoint_count]);
  }
  state->previous = current;
  state->checkpoint_count++;
  return LEPUS_UNDEFINED;
}

#ifdef ENABLE_COMPATIBLE_MM
static void ExpectGCAllocationKinds(LEPUSContext *ctx, LEPUSRuntime *rt) {
  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  LEPUSValue root = LEPUS_GetPropertyStr(ctx, global, "memorySlotTestRoot");
  ASSERT_TRUE(LEPUS_IsObject(root));
  LEPUSValue large_string = LEPUS_GetPropertyStr(ctx, root, "largeString");
  ASSERT_TRUE(LEPUS_IsString(large_string));
  LEPUSValue huge_buffer = LEPUS_GetPropertyStr(ctx, root, "hugeBuffer");
  ASSERT_TRUE(LEPUS_IsArrayBuffer(huge_buffer));

  auto &page_groups = rt->ros_->GetPageGroups();
  address_t root_address =
      reinterpret_cast<address_t>(LEPUS_VALUE_GET_OBJ(root)) -
      ROS_GC::kHeaderSize;
  uint32_t root_group_index = page_groups.GetGroupIdx(root_address);
  EXPECT_EQ(page_groups.GetTypeForAddr(root_address, root_group_index),
            ROS_GC::kPRun);

  address_t string_address =
      reinterpret_cast<address_t>(LEPUS_VALUE_GET_STRING(large_string)) -
      ROS_GC::kHeaderSize;
  uint32_t string_group_index = page_groups.GetGroupIdx(string_address);
  EXPECT_EQ(page_groups.GetTypeForAddr(string_address, string_group_index),
            ROS_GC::kPLargeObj);

  size_t buffer_size = 0;
  uint8_t *buffer_data = LEPUS_GetArrayBuffer(ctx, &buffer_size, huge_buffer);
  ASSERT_NE(buffer_data, nullptr);
  EXPECT_EQ(buffer_size, kHugeArrayBufferLength);
  uint32_t buffer_group_index =
      page_groups.GetGroupIdx(reinterpret_cast<address_t>(buffer_data));
  EXPECT_TRUE(page_groups.GetGroupByIdx(buffer_group_index).IsHugeObj());
}

static void CollectMemorySlots(LEPUSRuntime *rt, bool concurrent) {
  if (concurrent) {
    rt->ros_->GetGCTracer()->SetGCTaskType(ROS_GC::GCTaskType::kDoConMark);
    rt->collector_->RunFullCollection();
    ASSERT_TRUE(rt->ros_->GetConcurrentMarkState());
    ASSERT_TRUE(rt->collector_->EnureConcurrentIsCompleted());
  } else {
    rt->collector_->RunFullCollection(0, ROS_GC::kEagerLevelMin, true);
  }
  EXPECT_FALSE(rt->ros_->GetConcurrentMarkState());
  EXPECT_FALSE(rt->ros_->GetConcurrentSweepState());
}

// Keep discarded allocation addresses out of the caller's active stack.
static __attribute__((noinline)) void AllocateSlotGarbage(LEPUSRuntime *rt) {
  for (size_t i = 0; i < 1024; ++i) {
    ASSERT_NE(rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR), nullptr);
  }
  ASSERT_NE(rt->js_malloc_rt(rt, kLargeStringLength, ALLOC_TAG_WITHOUT_PTR),
            nullptr);
  ASSERT_NE(rt->js_malloc_rt(rt, kHugeArrayBufferLength, ALLOC_TAG_WITHOUT_PTR),
            nullptr);
}

static void ExpectSlotSumMatchesAllocator(LEPUSRuntime *rt) {
  size_t slots[LEPUS_MEMORY_SIZE_SLOTS];
  LEPUS_DumpMemorySlots(rt, slots);
  size_t total = 0;
  for (size_t bytes : slots) total += bytes;
  EXPECT_EQ(total, rt->ros_->GetAllocatedInternalSize());
}

static __attribute__((noinline)) void AllocateEverySlot(LEPUSRuntime *rt,
                                                        int32_t *selector) {
  for (int repeat = 0; repeat < 4; ++repeat) {
    for (int slot = 0; slot < LEPUS_MEMORY_SIZE_SLOTS; ++slot) {
      *selector = slot;
      ASSERT_NE(rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR), nullptr);
    }
  }
}

static __attribute__((noinline)) size_t ResizeRootedSlotObject(LEPUSRuntime *rt,
                                                               void **root,
                                                               size_t size,
                                                               int32_t owner) {
  const size_t before = rt->ros_->GetAllocatedInternalSize();
  void *resized = rt->js_realloc_rt(rt, *root, size, ALLOC_TAG_WITHOUT_PTR);
  if (!resized) {
    ADD_FAILURE() << "reallocation failed";
    return 0;
  }
  if (*root) {
    for (size_t i = 0; i < 32; ++i)
      EXPECT_EQ(static_cast<uint8_t *>(resized)[i], 0x5a);
  }
  memset(resized, 0x5a, 32);
  EXPECT_EQ(get_memory_slot(resized), owner);
  *root = resized;
  return rt->ros_->GetAllocatedInternalSize() - before;
}
#endif

static LEPUSRuntime *NewMemorySlotRuntime(bool expect_gc,
                                          int32_t *current_slot) {
#ifdef ENABLE_COMPATIBLE_MM
  if (expect_gc) {
    return JS_NewRuntime_GC(0, current_slot);
  }
#endif
  return LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, current_slot);
}

static void RunJavaScriptMemorySlotTest(bool expect_gc) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = NewMemorySlotRuntime(expect_gc, &current_slot);
  ASSERT_NE(rt, nullptr);
  EXPECT_EQ(rt->gc_enable, expect_gc);
  EXPECT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);
  int32_t page_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(page_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  current_slot = page_slot;

  LEPUSContext *ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);
  if (expect_gc) {
    LEPUS_SetGCPauseSuppressionMode(rt, true);
  }

  MemorySlotCheckState state = {rt, page_slot, 0, 0};
  LEPUS_SetContextOpaque(ctx, &state);

  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  LEPUSValue check_function = LEPUS_NewCFunction(ctx, CheckMemorySlotGrowth,
                                                 "checkMemorySlotGrowth", 0);
  ASSERT_FALSE(LEPUS_IsException(check_function));
  ASSERT_GE(LEPUS_SetPropertyStr(ctx, global, "checkMemorySlotGrowth",
                                 check_function),
            0);
  if (!rt->gc_enable) {
    LEPUS_FreeValue(ctx, global);
  }

  state.previous = LoadMemorySlot(rt, page_slot);
  std::string source =
      "globalThis.memorySlotTestRoot = {"
      "  object: { value: 1 },"
      "  values: [1, 2, 3]"
      "};"
      "checkMemorySlotGrowth();"
      "globalThis.memorySlotTestRoot.largeString = 'x'.repeat(" +
      std::to_string(kLargeStringLength) +
      ");"
      "checkMemorySlotGrowth();"
      "globalThis.memorySlotTestRoot.hugeBuffer = new ArrayBuffer(" +
      std::to_string(kHugeArrayBufferLength) +
      ");"
      "checkMemorySlotGrowth();";

  LEPUSValue result = LEPUS_Eval(ctx, source.c_str(), source.size(),
                                 "memory_slot_test.js", LEPUS_EVAL_TYPE_GLOBAL);
  EXPECT_FALSE(LEPUS_IsException(result));
  if (!rt->gc_enable) {
    LEPUS_FreeValue(ctx, result);
  }
  EXPECT_EQ(state.checkpoint_count, 3u);
  EXPECT_GT(LoadMemorySlot(rt, page_slot),
            kLargeStringLength + kHugeArrayBufferLength);

#ifdef ENABLE_COMPATIBLE_MM
  if (expect_gc && !LEPUS_IsException(result)) {
    ExpectGCAllocationKinds(ctx, rt);
  }
#endif

  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

static void RunJavaScriptMemorySlotReallocationTest(bool expect_gc) {
  constexpr int32_t kArrayLength = 1024;
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = NewMemorySlotRuntime(expect_gc, &current_slot);
  ASSERT_NE(rt, nullptr);
  EXPECT_EQ(rt->gc_enable, expect_gc);
  int32_t page_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(page_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  current_slot = page_slot;

  LEPUSContext *ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);
  if (expect_gc) {
    LEPUS_SetGCPauseSuppressionMode(rt, true);
  }

  size_t baseline = LoadMemorySlot(rt, page_slot);
  constexpr char source[] = R"(
    const values = [];
    for (let i = 0; i < 1024; i++) {
      values.push(i);
    }
    globalThis.reallocatedArray = values;
    values.length;
  )";
  LEPUSValue result =
      LEPUS_Eval(ctx, source, sizeof(source) - 1, "reallocation_test.js",
                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));

  int32_t result_length = 0;
  EXPECT_EQ(LEPUS_ToInt32(ctx, &result_length, result), 0);
  EXPECT_EQ(result_length, kArrayLength);

  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  LEPUSValue array = LEPUS_GetPropertyStr(ctx, global, "reallocatedArray");
  ASSERT_TRUE(LEPUS_IsArray(ctx, array));
  LEPUSObject *array_object = LEPUS_VALUE_GET_OBJ(array);
  ASSERT_NE(array_object, nullptr);
  EXPECT_TRUE(array_object->fast_array);
  EXPECT_EQ(array_object->u.array.count, kArrayLength);
  EXPECT_GE(array_object->u.array.u1.size, kArrayLength);
  ASSERT_NE(array_object->u.array.u.values, nullptr);
  EXPECT_GT(LoadMemorySlot(rt, page_slot), baseline);

#ifdef ENABLE_COMPATIBLE_MM
  if (expect_gc) {
    EXPECT_EQ(get_memory_slot(array_object->u.array.u.values), page_slot);
    EXPECT_EQ(rt->ros_->gc_cnt, 0);
  }
#endif

  if (!rt->gc_enable) {
    LEPUS_FreeValue(ctx, array);
    LEPUS_FreeValue(ctx, global);
    LEPUS_FreeValue(ctx, result);
  }
  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

static bool EvalMemorySlotSource(LEPUSContext *ctx, const char *source,
                                 size_t source_size, const char *filename) {
  LEPUSValue result =
      LEPUS_Eval(ctx, source, source_size, filename, LEPUS_EVAL_TYPE_GLOBAL);
  bool succeeded = !LEPUS_IsException(result);
  EXPECT_TRUE(succeeded);
  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, result);
  }
  return succeeded;
}

static bool CompileAndRetainMemorySlotSource(LEPUSContext *ctx,
                                             const char *source,
                                             size_t source_size,
                                             const char *filename) {
  LEPUSValue compiled =
      LEPUS_Eval(ctx, source, source_size, filename,
                 LEPUS_EVAL_TYPE_GLOBAL | LEPUS_EVAL_FLAG_COMPILE_ONLY);
  HandleScope scope(ctx, &compiled, HANDLE_TYPE_LEPUS_VALUE);
  bool succeeded = !LEPUS_IsException(compiled);
  EXPECT_TRUE(succeeded);
  if (!succeeded) {
    return false;
  }

  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  scope.PushHandle(&global, HANDLE_TYPE_LEPUS_VALUE);
  succeeded =
      LEPUS_SetPropertyStr(ctx, global, "__appBytecodeWarmup", compiled) >= 0;
  EXPECT_TRUE(succeeded);
  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, global);
  }
  compiled = global = LEPUS_UNDEFINED;
  return succeeded;
}

static int32_t CallAppDoSomething(LEPUSContext *ctx, uint32_t app_index) {
  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  HandleScope scope(ctx, &global, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue apps = LEPUS_GetPropertyStr(ctx, global, "apps_array");
  scope.PushHandle(&apps, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue app = LEPUS_GetPropertyUint32(ctx, apps, app_index);
  scope.PushHandle(&app, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue method = LEPUS_GetPropertyStr(ctx, app, "doSomething");
  scope.PushHandle(&method, HANDLE_TYPE_LEPUS_VALUE);
  EXPECT_TRUE(LEPUS_IsFunction(ctx, method));

  LEPUSValue result = LEPUS_Call(ctx, method, app, 0, nullptr);
  scope.PushHandle(&result, HANDLE_TYPE_LEPUS_VALUE);
  EXPECT_FALSE(LEPUS_IsException(result));
  int32_t call_count = -1;
  if (!LEPUS_IsException(result)) {
    EXPECT_EQ(LEPUS_ToInt32(ctx, &call_count, result), 0);
  }

  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, result);
    LEPUS_FreeValue(ctx, method);
    LEPUS_FreeValue(ctx, app);
    LEPUS_FreeValue(ctx, apps);
    LEPUS_FreeValue(ctx, global);
  }
  result = method = app = apps = global = LEPUS_UNDEFINED;
  return call_count;
}

static bool CallDeleteApp(LEPUSContext *ctx, uint32_t app_index) {
  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  HandleScope scope(ctx, &global, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue method = LEPUS_GetPropertyStr(ctx, global, "deleteApp");
  scope.PushHandle(&method, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue argument = LEPUS_NewInt32(ctx, app_index);
  LEPUSValue result = LEPUS_Call(ctx, method, global, 1, &argument);
  scope.PushHandle(&result, HANDLE_TYPE_LEPUS_VALUE);
  bool succeeded = !LEPUS_IsException(result);
  EXPECT_TRUE(succeeded);

  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, result);
    LEPUS_FreeValue(ctx, method);
    LEPUS_FreeValue(ctx, global);
  }
  result = method = global = LEPUS_UNDEFINED;
  return succeeded;
}

static bool CallClearSharedData(LEPUSContext *ctx) {
  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  HandleScope scope(ctx, &global, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue method = LEPUS_GetPropertyStr(ctx, global, "clearSharedData");
  scope.PushHandle(&method, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue result = LEPUS_Call(ctx, method, global, 0, nullptr);
  scope.PushHandle(&result, HANDLE_TYPE_LEPUS_VALUE);
  bool succeeded = !LEPUS_IsException(result);
  EXPECT_TRUE(succeeded);

  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, result);
    LEPUS_FreeValue(ctx, method);
    LEPUS_FreeValue(ctx, global);
  }
  result = method = global = LEPUS_UNDEFINED;
  return succeeded;
}

static void RunMultipleAppMemorySlotTest(bool expect_gc) {
  constexpr char common_source[] = R"(
    globalThis.apps_array = [];
    globalThis.sharedData = {};
    globalThis.deleteApp = function(index) {
      globalThis.apps_array[index] = null;
    };
    globalThis.clearSharedData = function() {
      delete globalThis.sharedData.app0;
    };
    globalThis.__shapeHashWarmup = [];
    for (let i = 0; i < 128; i++) {
      const object = {};
      object["shapeHashWarmup" + i] = i;
      globalThis.__shapeHashWarmup.push(object);
    }
  )";
  constexpr char app_source[] = R"(
    (function() {
      const appIndex = globalThis.apps_array.length;
      const retainedObjects = [];
      globalThis.apps_array[appIndex] = {
        doSomething: function() {
          if (appIndex === 0) {
            globalThis.sharedData.app0 = this;
          }
          let lastTemporary = null;
          for (let i = 0; i < 64; i++) {
            lastTemporary = { index: i, value: i };
          }
          retainedObjects.push({
            sequence: retainedObjects.length,
            value: lastTemporary.value,
            lastTemporary: lastTemporary
          });
          return retainedObjects.length;
        }
      };
    })();
  )";
  constexpr char retain_warmup_source[] = R"(
    globalThis.__appWarmup = globalThis.apps_array[0];
    globalThis.apps_array.length = 0;
  )";

  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = NewMemorySlotRuntime(expect_gc, &current_slot);
  ASSERT_NE(rt, nullptr);
  EXPECT_EQ(rt->gc_enable, expect_gc);
  EXPECT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);

  LEPUSContext *ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);
  ASSERT_TRUE(EvalMemorySlotSource(ctx, common_source,
                                   sizeof(common_source) - 1, "common.js"));
  ASSERT_TRUE(CompileAndRetainMemorySlotSource(
      ctx, app_source, sizeof(app_source) - 1, "app.js"));
  ASSERT_TRUE(
      EvalMemorySlotSource(ctx, app_source, sizeof(app_source) - 1, "app.js"));
  ASSERT_EQ(CallAppDoSomething(ctx, 0), 1);
  ASSERT_TRUE(EvalMemorySlotSource(ctx, retain_warmup_source,
                                   sizeof(retain_warmup_source) - 1,
                                   "common.js"));
  ASSERT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), 0u);

  int32_t app0_slot = LEPUS_AllocateMemorySlot(rt);
  int32_t app1_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(app0_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  ASSERT_GT(app1_slot, app0_slot);

  current_slot = app0_slot;
  ASSERT_TRUE(
      EvalMemorySlotSource(ctx, app_source, sizeof(app_source) - 1, "app.js"));
  ASSERT_GT(LoadMemorySlot(rt, app0_slot), 0u);

  current_slot = app1_slot;
  ASSERT_TRUE(
      EvalMemorySlotSource(ctx, app_source, sizeof(app_source) - 1, "app.js"));
  ASSERT_GT(LoadMemorySlot(rt, app1_slot), 0u);

  size_t app0_registered_size = LoadMemorySlot(rt, app0_slot);
  size_t app1_registered_size = LoadMemorySlot(rt, app1_slot);
  for (int32_t i = 1; i <= 6; i++) {
    current_slot = app0_slot;
    EXPECT_EQ(CallAppDoSomething(ctx, 0), i);
    current_slot = app1_slot;
    EXPECT_EQ(CallAppDoSomething(ctx, 1), i);
  }
  EXPECT_GT(LoadMemorySlot(rt, app0_slot), app0_registered_size);
  EXPECT_GT(LoadMemorySlot(rt, app1_slot), app1_registered_size);

  current_slot = LEPUS_MEMORY_CATEGORY_COMMON;
  ASSERT_TRUE(CallDeleteApp(ctx, 0));
  LEPUS_RunGC(rt);
  EXPECT_GT(LoadMemorySlot(rt, app0_slot), 0u);
  EXPECT_GT(LoadMemorySlot(rt, app1_slot), 0u);

  ASSERT_TRUE(CallClearSharedData(ctx));
  LEPUS_RunGC(rt);
  EXPECT_EQ(LoadMemorySlot(rt, app0_slot), 0u);
  EXPECT_GT(LoadMemorySlot(rt, app1_slot), 0u);

  ASSERT_TRUE(CallDeleteApp(ctx, 1));
  LEPUS_RunGC(rt);
  EXPECT_EQ(LoadMemorySlot(rt, app1_slot), 0u);
  EXPECT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), 0u);

  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, TrackingQueryHandlesNullRuntimeAndSelector) {
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(nullptr), 0);
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, nullptr), LEPUS_FreeRuntime);
  ASSERT_NE(runtime.get(), nullptr);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(runtime.get()), 0);
}

TEST(HeapMemorySlotTest, RuntimeHonorsPlatformTrackingSupport) {
  int32_t selector = 7;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &selector), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  if (rt->gc_enable || QJS_RC_MEMORY_SLOT_TRACKING_SUPPORTED) {
    EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);
    EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, &selector);
    EXPECT_EQ(selector, LEPUS_MEMORY_CATEGORY_COMMON);
    EXPECT_EQ(LEPUS_AllocateMemorySlot(rt),
              LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW + 1);
  } else {
    EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 0);
    EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, nullptr);
    EXPECT_EQ(selector, 7);
    EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), -1);
    LEPUS_RebindRuntimeMemoryTrackSlot(rt, &selector);
    EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 0);
    EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, nullptr);
    void *ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
    ASSERT_NE(ptr, nullptr);
    size_t slots[LEPUS_MEMORY_SIZE_SLOTS];
    memset(slots, 0xff, sizeof(slots));
    EXPECT_EQ(LEPUS_DumpMemorySlots(rt, slots),
              LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
    for (size_t bytes : slots) EXPECT_EQ(bytes, 0u);
    lepus_free_rt(rt, ptr);
    EXPECT_EQ(selector, 7);
  }
}

#if QJS_RC_MEMORY_SLOT_TRACKING_SUPPORTED || \
    (defined(ENABLE_COMPATIBLE_MM) && defined(ENABLE_TRACING_GC))
TEST(HeapMemorySlotTest, CommonScopeRestoresCurrentSlot) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current_slot);
  ASSERT_NE(rt, nullptr);
  ASSERT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);

  int32_t app_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(app_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  current_slot = app_slot;
  const size_t common_size = LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON);
  void *ptr = nullptr;
  {
    ScopedCommonMemorySlot common_scope(rt);
    EXPECT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);
    {
      ScopedCommonMemorySlot nested_common_scope(rt);
      EXPECT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);
    }
    EXPECT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);

    ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
    ASSERT_NE(ptr, nullptr);
    EXPECT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), common_size);
    EXPECT_EQ(LoadMemorySlot(rt, app_slot), 0u);
  }
  EXPECT_EQ(current_slot, app_slot);
  if (!rt->gc_enable) {
    lepus_free_rt(rt, ptr);
    EXPECT_EQ(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), common_size);
  }

  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, RebindBetweenCommonScopes) {
  int32_t original = 0, replacement = 0, last = 0;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &original), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  const int32_t page = LEPUS_AllocateMemorySlot(rt);
  original = page;
  {
    ScopedCommonMemorySlot outer(rt);
    {
      ScopedCommonMemorySlot inner(rt);
      EXPECT_EQ(original, LEPUS_MEMORY_CATEGORY_COMMON);
    }
    EXPECT_EQ(original, LEPUS_MEMORY_CATEGORY_COMMON);
  }
  EXPECT_EQ(original, page);
  replacement = page;
  LEPUS_RebindRuntimeMemoryTrackSlot(rt, &replacement);
  {
    ScopedCommonMemorySlot scope(rt);
    EXPECT_EQ(replacement, LEPUS_MEMORY_CATEGORY_COMMON);
    EXPECT_EQ(original, page);
  }
  EXPECT_EQ(replacement, page);
  last = page;
  LEPUS_RebindRuntimeMemoryTrackSlot(rt, &last);
  EXPECT_EQ(last, page);
  EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, &last);
  void *ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(ptr, nullptr);
  EXPECT_GT(LoadMemorySlot(rt, page), 0u);
  if (!rt->gc_enable) lepus_free_rt(rt, ptr);
  LEPUS_RebindRuntimeMemoryTrackSlot(rt, nullptr);
  EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, &last);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);
}

TEST(HeapMemorySlotTest, DisabledTrackingAndDumpContract) {
  int32_t selector = 2;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 0);
  EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), -1);
  LEPUS_RebindRuntimeMemoryTrackSlot(rt, &selector);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 0);
  EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, nullptr);
  {
    ScopedCommonMemorySlot scope(rt);
    EXPECT_EQ(selector, 2);
  }
  void *p = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(p, nullptr);
  size_t slots[LEPUS_MEMORY_SIZE_SLOTS];
  memset(slots, 0xff, sizeof(slots));
  EXPECT_EQ(LEPUS_DumpMemorySlots(rt, slots),
            LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  for (size_t bytes : slots) EXPECT_EQ(bytes, 0u);
  if (!rt->gc_enable) lepus_free_rt(rt, p);
}

TEST(HeapMemorySlotTest, DumpsCurrentSlotsWithoutFreeingRuntime) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current_slot);
  ASSERT_NE(rt, nullptr);
  int32_t page_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(page_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  current_slot = page_slot;

  void *first_ptr = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(first_ptr, nullptr);
  size_t first_dump[LEPUS_MEMORY_SIZE_SLOTS];
  memset(first_dump, 0xff, sizeof(first_dump));
  EXPECT_EQ(LEPUS_DumpMemorySlots(rt, first_dump), page_slot);
  EXPECT_EQ(first_dump[LEPUS_MEMORY_CATEGORY_UNKNOWN], 0u);
  EXPECT_EQ(first_dump[LEPUS_MEMORY_CATEGORY_COMMON],
            LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON));
  EXPECT_EQ(first_dump[page_slot], LoadMemorySlot(rt, page_slot));
  EXPECT_GT(first_dump[page_slot], 0u);
  for (size_t i = page_slot + 1; i < LEPUS_MEMORY_SIZE_SLOTS; ++i)
    EXPECT_EQ(first_dump[i], 0u);

  void *second_ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(second_ptr, nullptr);
  size_t second_dump[LEPUS_MEMORY_SIZE_SLOTS];
  memset(second_dump, 0xff, sizeof(second_dump));
  LEPUS_DumpMemorySlots(rt, second_dump);
  EXPECT_EQ(second_dump[page_slot], LoadMemorySlot(rt, page_slot));
  EXPECT_GT(second_dump[page_slot], first_dump[page_slot]);

  if (!rt->gc_enable) {
    lepus_free_rt(rt, first_ptr);
    lepus_free_rt(rt, second_ptr);
  }
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, ReservesOverflowAndAllocatesPageSlotsSequentially) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current_slot);
  ASSERT_NE(rt, nullptr);
  EXPECT_EQ(rt->malloc_state.max_slot_index,
            LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);

  for (int32_t expected = LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW + 1;
       expected < LEPUS_MEMORY_SIZE_SLOTS; ++expected) {
    EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), expected);
  }
  EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), -1);
  EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), -1);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);

  current_slot = LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW;
  const size_t overflow_size =
      LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  void *ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(ptr, nullptr);
  EXPECT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW),
            overflow_size);
  if (rt->gc_enable) {
    EXPECT_EQ(get_memory_slot(ptr), LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  } else {
    lepus_free_rt(rt, ptr);
    EXPECT_EQ(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW),
              overflow_size);
  }
  EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), -1);
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, UnknownCategoryReceivesAllocations) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current_slot);
  ASSERT_NE(rt, nullptr);

  current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);
  void *ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(ptr, nullptr);
  EXPECT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_UNKNOWN), 0u);
  if (rt->gc_enable) {
    EXPECT_EQ(get_memory_slot(ptr), LEPUS_MEMORY_CATEGORY_UNKNOWN);
  } else {
    lepus_free_rt(rt, ptr);
    EXPECT_EQ(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_UNKNOWN), 0u);
  }
  LEPUS_FreeRuntime(rt);
}

#ifndef ENABLE_COMPATIBLE_MM
TEST(HeapMemorySlotTest, RCPreservesAllocationAfterMemoryLimitFailure) {
  int32_t current = 0;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  current = LEPUS_AllocateMemorySlot(rt);
  const int32_t owner = current;
  void *p = rt->js_realloc_rt(rt, nullptr, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(p, nullptr);
  memset(p, 0x5a, 128);
  const size_t charged = LoadMemorySlot(rt, owner);
  const uint64_t total = rt->malloc_state.malloc_size;
  current = LEPUS_AllocateMemorySlot(rt);
  LEPUS_SetMemoryLimit(rt, total);
  EXPECT_EQ(rt->js_malloc_rt(rt, 4096, ALLOC_TAG_WITHOUT_PTR), nullptr);
  EXPECT_EQ(rt->js_realloc_rt(rt, p, 4096, ALLOC_TAG_WITHOUT_PTR), nullptr);
  EXPECT_EQ(LoadMemorySlot(rt, owner), charged);
  EXPECT_EQ(rt->malloc_state.malloc_size, total);
  for (size_t i = 0; i < 128; ++i)
    EXPECT_EQ(static_cast<uint8_t *>(p)[i], 0x5a);
  LEPUS_SetMemoryLimit(rt, SIZE_MAX);
  void *q = rt->js_realloc_rt(rt, p, 32, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(q, nullptr);
  EXPECT_LE(LoadMemorySlot(rt, owner), charged);
  EXPECT_EQ(LoadMemorySlot(rt, current), 0u);
  for (size_t i = 0; i < 32; ++i) EXPECT_EQ(static_cast<uint8_t *>(q)[i], 0x5a);
  EXPECT_EQ(rt->js_realloc_rt(rt, q, 0, ALLOC_TAG_WITHOUT_PTR), nullptr);
  EXPECT_EQ(LoadMemorySlot(rt, owner), 0u);
  EXPECT_EQ(rt->js_realloc_rt(rt, nullptr, 0, ALLOC_TAG_WITHOUT_PTR), nullptr);
}

TEST(HeapMemorySlotTest, RCUsableCapacityRetainsMetadataAndAccountsPayload) {
  int32_t current = 0;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  const int32_t owner = LEPUS_AllocateMemorySlot(rt);
  const int32_t other = LEPUS_AllocateMemorySlot(rt);
  for (size_t requested :
       {size_t(15), size_t(16), size_t(17), size_t(1024 * 1024)}) {
    SCOPED_TRACE(requested);
    current = owner;
    void *p = rt->js_malloc_rt(rt, requested, ALLOC_TAG_WITHOUT_PTR);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % alignof(std::max_align_t), 0u);
    const size_t usable = rt->mf.lepus_malloc_usable_size(p);
    EXPECT_GE(usable, requested);
    EXPECT_GE(LoadMemorySlot(rt, owner), requested);
    memset(p, 0xa5, usable);
    current = other;
    void *q = rt->js_realloc_rt(rt, p, requested * 2, ALLOC_TAG_WITHOUT_PTR);
    ASSERT_NE(q, nullptr);
    EXPECT_GE(LoadMemorySlot(rt, owner), requested * 2);
    EXPECT_EQ(LoadMemorySlot(rt, other), 0u);
    for (size_t i = 0; i < requested; ++i)
      ASSERT_EQ(static_cast<uint8_t *>(q)[i], 0xa5);
    lepus_free_rt(rt, q);
    EXPECT_EQ(LoadMemorySlot(rt, owner), 0u);
  }
}

TEST(HeapMemorySlotTest, RCAllocationsUseCurrentSlot) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = LEPUS_NewRuntimeWithModeMemoryTrackSlot(0, &current_slot);
  ASSERT_NE(rt, nullptr);
  EXPECT_FALSE(rt->gc_enable);
  ASSERT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), 0u);

  int32_t first_slot = LEPUS_AllocateMemorySlot(rt);
  int32_t second_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(first_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  ASSERT_GT(second_slot, first_slot);
  current_slot = first_slot;
  void *first_ptr = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(first_ptr, nullptr);
  EXPECT_GT(LoadMemorySlot(rt, first_slot), 0u);
  EXPECT_EQ(LoadMemorySlot(rt, second_slot), 0u);

  const size_t first_size = LoadMemorySlot(rt, first_slot);
  current_slot = second_slot;
  void *second_ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(second_ptr, nullptr);
  EXPECT_EQ(LoadMemorySlot(rt, first_slot), first_size);
  EXPECT_GT(LoadMemorySlot(rt, second_slot), 0u);

  const size_t second_size = LoadMemorySlot(rt, second_slot);
  void *resized_ptr =
      rt->js_realloc_rt(rt, first_ptr, 4096, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(resized_ptr, nullptr);
  first_ptr = resized_ptr;
  EXPECT_GT(LoadMemorySlot(rt, first_slot), first_size);
  EXPECT_EQ(LoadMemorySlot(rt, second_slot), second_size);

  second_ptr = rt->js_realloc_rt(rt, second_ptr, 0, ALLOC_TAG_WITHOUT_PTR);
  EXPECT_EQ(second_ptr, nullptr);
  EXPECT_EQ(LoadMemorySlot(rt, second_slot), 0u);
  lepus_free_rt(rt, first_ptr);
  EXPECT_EQ(LoadMemorySlot(rt, first_slot), 0u);

  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, RCJavaScriptAllocations) {
  RunJavaScriptMemorySlotTest(false);
}

TEST(HeapMemorySlotTest, RCJavaScriptReallocation) {
  RunJavaScriptMemorySlotReallocationTest(false);
}

TEST(HeapMemorySlotTest, RCMultipleAppSlotsReleasedIndependently) {
  RunMultipleAppMemorySlotTest(false);
}
#endif
#endif  // Supported RC allocator or forced GC mode.

#ifdef ENABLE_COMPATIBLE_MM
TEST(HeapMemorySlotTest, GCTrackingDoesNotDependOnRCAllocator) {
  int32_t selector = 7;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      JS_NewRuntime_GC(0, &selector), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  ASSERT_TRUE(rt->gc_enable);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);
  ASSERT_EQ(rt->malloc_state.ptr_to_current_slot, &selector);
  EXPECT_TRUE(rt->ros_->HasMemoryTracking());
  EXPECT_EQ(selector, LEPUS_MEMORY_CATEGORY_COMMON);
  selector = LEPUS_AllocateMemorySlot(rt);
  ASSERT_EQ(selector, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW + 1);
  void *ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(ptr, nullptr);
  EXPECT_EQ(get_memory_slot(ptr), selector);
  EXPECT_GT(LoadMemorySlot(rt, selector), 0u);
  ExpectSlotSumMatchesAllocator(rt);
}

TEST(HeapMemorySlotTest, GCSweepsAllSlotMaskWords) {
  for (bool concurrent : {false, true}) {
    SCOPED_TRACE(concurrent);
    int32_t current = 0;
    std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
        JS_NewRuntime_GC(0, &current), LEPUS_FreeRuntime);
    auto *rt = runtime.get();
    ASSERT_NE(rt, nullptr);
    for (int slot = 3; slot < LEPUS_MEMORY_SIZE_SLOTS; ++slot)
      ASSERT_EQ(LEPUS_AllocateMemorySlot(rt), slot);
    // Root survivors on both sides of every bitmap boundary.
    void *survivors[8] = {};
    const int owners[] = {63, 64, 127, 128, 191, 192, 254, 255};
    size_t expected[LEPUS_MEMORY_SIZE_SLOTS] = {};
    HandleScope roots(rt);
    LEPUS_SetGCPauseSuppressionMode(rt, true);
    for (size_t i = 0; i < 8; ++i) {
      current = owners[i];
      roots.PushHandle(&survivors[i], HANDLE_TYPE_HEAP_OBJ);
      survivors[i] = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
      ASSERT_NE(survivors[i], nullptr);
      expected[current] = LoadMemorySlot(rt, current);
    }
    AllocateEverySlot(rt, &current);
    LEPUS_SetGCPauseSuppressionMode(rt, false);
    CollectMemorySlots(rt, concurrent);
    size_t slots[LEPUS_MEMORY_SIZE_SLOTS];
    EXPECT_EQ(LEPUS_DumpMemorySlots(rt, slots), 255);
    EXPECT_EQ(slots[LEPUS_MEMORY_CATEGORY_UNKNOWN], 0u);
    EXPECT_EQ(slots[LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW], 0u);
    for (int slot = 3; slot < LEPUS_MEMORY_SIZE_SLOTS; ++slot)
      EXPECT_EQ(slots[slot], expected[slot]) << slot;
    EXPECT_EQ(LEPUS_AllocateMemorySlot(rt), -1);
    ExpectSlotSumMatchesAllocator(rt);
  }
}

TEST(HeapMemorySlotTest, GCReallocationRetainsPhysicalChargeAndOwner) {
  int32_t current = 0, replacement = 0;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      JS_NewRuntime_GC(0, &current), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  const int32_t owner = LEPUS_AllocateMemorySlot(rt);
  const int32_t other = LEPUS_AllocateMemorySlot(rt);
  current = owner;
  void *root = nullptr;
  HandleScope roots(rt);
  roots.PushHandle(&root, HANDLE_TYPE_HEAP_OBJ);
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  size_t charge = ResizeRootedSlotObject(rt, &root, 64, owner);
  ASSERT_GT(charge, 0u);
  // Rebinding before publishing pending bytes must not change their owner.
  replacement = other;
  LEPUS_RebindRuntimeMemoryTrackSlot(rt, &replacement);
  for (size_t size : {kLargeStringLength, kHugeArrayBufferLength}) {
    SCOPED_TRACE(size);
    const size_t next_charge = ResizeRootedSlotObject(rt, &root, size, owner);
    ASSERT_GT(next_charge, charge);
    EXPECT_EQ(LoadMemorySlot(rt, owner), charge + next_charge);
    LEPUS_SetGCPauseSuppressionMode(rt, false);
    CollectMemorySlots(rt, false);
    EXPECT_EQ(LoadMemorySlot(rt, owner), next_charge);
    EXPECT_EQ(LoadMemorySlot(rt, other), 0u);
    charge = next_charge;
    LEPUS_SetGCPauseSuppressionMode(rt, true);
  }
  EXPECT_EQ(ResizeRootedSlotObject(rt, &root, 32, owner), 0u);
  EXPECT_EQ(LoadMemorySlot(rt, owner), charge);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  CollectMemorySlots(rt, true);
  EXPECT_EQ(LoadMemorySlot(rt, owner), charge);
  root = nullptr;
  CollectMemorySlots(rt, false);
  EXPECT_EQ(LoadMemorySlot(rt, owner), 0u);
  ExpectSlotSumMatchesAllocator(rt);
}

TEST(HeapMemorySlotTest, GCAllocatesNewSlotsDuringConcurrentPhases) {
  int32_t current = 0;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      JS_NewRuntime_GC(0, &current), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  const int32_t dead = LEPUS_AllocateMemorySlot(rt);
  current = dead;
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  AllocateSlotGarbage(rt);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  void *during_mark = nullptr, *during_sweep = nullptr;
  HandleScope roots(rt);
  roots.PushHandle(&during_mark, HANDLE_TYPE_HEAP_OBJ);
  roots.PushHandle(&during_sweep, HANDLE_TYPE_HEAP_OBJ);
  rt->ros_->GetGCTracer()->SetGCTaskType(ROS_GC::GCTaskType::kDoConMark);
  rt->collector_->RunFullCollection();
  ASSERT_TRUE(rt->ros_->GetConcurrentMarkState());
  // Suppress automatic phase transitions, not worker execution.
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  current = LEPUS_AllocateMemorySlot(rt);
  const int32_t mark_slot = current;
  during_mark = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(during_mark, nullptr);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  ASSERT_TRUE(rt->collector_->TriggerConcurrentSweep(0));
  ASSERT_TRUE(rt->ros_->GetConcurrentSweepState());
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  current = LEPUS_AllocateMemorySlot(rt);
  const int32_t sweep_slot = current;
  during_sweep = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(during_sweep, nullptr);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  ASSERT_TRUE(rt->collector_->EnureConcurrentIsCompleted());
  EXPECT_EQ(LoadMemorySlot(rt, dead), 0u);
  const size_t retained = LoadMemorySlot(rt, mark_slot);
  EXPECT_GT(retained, 0u);
  EXPECT_EQ(LoadMemorySlot(rt, sweep_slot), retained);
  ExpectSlotSumMatchesAllocator(rt);
}

TEST(HeapMemorySlotTest, GCBatchesAllocationsUntilSlotChangeOrDump) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = JS_NewRuntime_GC(0, &current_slot);
  ASSERT_NE(rt, nullptr);

  int32_t first_slot = LEPUS_AllocateMemorySlot(rt);
  int32_t second_slot = LEPUS_AllocateMemorySlot(rt);
  ASSERT_GT(first_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  ASSERT_GT(second_slot, first_slot);

  rt->ros_->FlushPendingMemorySlotAllocations();
  current_slot = first_slot;
  const size_t first_committed = LoadCommittedMemorySlot(rt, first_slot);
  void *first_ptr = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(first_ptr, nullptr);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);
  EXPECT_EQ(LoadCommittedMemorySlot(rt, first_slot), first_committed);

  current_slot = second_slot;
  void *second_ptr = rt->js_malloc_rt(rt, 128, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(second_ptr, nullptr);
  EXPECT_GT(LoadCommittedMemorySlot(rt, first_slot), first_committed);
  EXPECT_EQ(LoadCommittedMemorySlot(rt, second_slot), 0u);

  size_t memory_size_slots[LEPUS_MEMORY_SIZE_SLOTS] = {};
  LEPUS_DumpMemorySlots(rt, memory_size_slots);
  EXPECT_GT(memory_size_slots[second_slot], 0u);
  EXPECT_EQ(memory_size_slots[first_slot],
            LoadCommittedMemorySlot(rt, first_slot));
  EXPECT_EQ(memory_size_slots[second_slot],
            LoadCommittedMemorySlot(rt, second_slot));

  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, GCDumpsFromAllocationObserverDuringConcurrentPhases) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      JS_NewRuntime_GC(0, &current_slot), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);

  const int32_t dead_slot = LEPUS_AllocateMemorySlot(rt);
  current_slot = dead_slot;
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  AllocateSlotGarbage(rt);
  LEPUS_SetGCPauseSuppressionMode(rt, false);

  void *during_mark = nullptr;
  void *during_sweep = nullptr;
  HandleScope roots(rt);
  roots.PushHandle(&during_mark, HANDLE_TYPE_HEAP_OBJ);
  roots.PushHandle(&during_sweep, HANDLE_TYPE_HEAP_OBJ);

  MemorySlotDumpObserver observer(rt, &current_slot);
  ScopedGCObserverRegistration observer_registration(rt, &observer);
  LEPUS_SetGCInfoThreshold(rt, 64 * 1024);

  rt->ros_->GetGCTracer()->SetGCTaskType(ROS_GC::GCTaskType::kDoConMark);
  rt->collector_->RunFullCollection();
  ASSERT_TRUE(rt->ros_->GetConcurrentMarkState());
  LEPUS_SetGCPauseSuppressionMode(rt, true);

  const int32_t mark_slot = LEPUS_AllocateMemorySlot(rt);
  current_slot = mark_slot;
  during_mark = rt->js_malloc_rt(rt, 64 * 1024, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(during_mark, nullptr);
  ASSERT_EQ(observer.snapshots.size(), 1u);
  EXPECT_TRUE(observer.snapshots[0].concurrent_mark);
  EXPECT_FALSE(observer.snapshots[0].concurrent_sweep);
  EXPECT_GE(observer.snapshots[0].max_slot, mark_slot);
  EXPECT_EQ(observer.snapshots[0].selected_slot, mark_slot);
  EXPECT_GT(observer.snapshots[0].selected_slot_bytes, 0u);
  EXPECT_EQ(observer.snapshots[0].selected_slot_bytes,
            LoadCommittedMemorySlot(rt, mark_slot));

  LEPUS_SetGCPauseSuppressionMode(rt, false);
  ASSERT_TRUE(rt->collector_->TriggerConcurrentSweep(0));
  ASSERT_TRUE(rt->ros_->GetConcurrentSweepState());
  LEPUS_SetGCPauseSuppressionMode(rt, true);

  const int32_t sweep_slot = LEPUS_AllocateMemorySlot(rt);
  current_slot = sweep_slot;
  during_sweep = rt->js_malloc_rt(rt, 64 * 1024, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(during_sweep, nullptr);
  ASSERT_EQ(observer.snapshots.size(), 2u);
  EXPECT_FALSE(observer.snapshots[1].concurrent_mark);
  EXPECT_TRUE(observer.snapshots[1].concurrent_sweep);
  EXPECT_GE(observer.snapshots[1].max_slot, sweep_slot);
  EXPECT_EQ(observer.snapshots[1].selected_slot, sweep_slot);
  EXPECT_GT(observer.snapshots[1].selected_slot_bytes, 0u);
  EXPECT_EQ(observer.snapshots[1].selected_slot_bytes,
            LoadCommittedMemorySlot(rt, sweep_slot));

  LEPUS_SetGCPauseSuppressionMode(rt, false);
  ASSERT_TRUE(rt->collector_->EnureConcurrentIsCompleted());
  EXPECT_EQ(LoadMemorySlot(rt, dead_slot), 0u);
  ExpectSlotSumMatchesAllocator(rt);
}

TEST(HeapMemorySlotTest, GCHeaderSupports31BitPayloadAndEightBitSlot) {
  EXPECT_EQ(LEPUS_MEMORY_SIZE_SLOTS, kExpectedMemorySlotCount);
  EXPECT_EQ(ROS_GC::kMemorySlotBits, 8u);
  EXPECT_EQ(ROS_GC::kPayloadSizeBits, 31u);
  EXPECT_EQ(ROS_GC::kPayloadSizeMask, kExpectedMaxGCPayloadSize);

  alignas(uint64_t) uint8_t object[ROS_GC::kHeaderSize + 1] = {};
  void *payload = object + ROS_GC::kHeaderSize;
  init_obj_header(payload, static_cast<int>(kExpectedMaxGCPayloadSize),
                  ALLOC_TAG_WITHOUT_PTR, UINT8_MAX);
  EXPECT_EQ(get_obj_size(payload), kExpectedMaxGCPayloadSize);
  EXPECT_EQ(get_memory_slot(payload), UINT8_MAX);
  EXPECT_EQ(get_alloc_tag(payload), ALLOC_TAG_WITHOUT_PTR);

  set_alloc_tag(payload, ALLOC_TAG_JSShape);
  EXPECT_EQ(get_alloc_tag(payload), ALLOC_TAG_JSShape);
  EXPECT_EQ(get_obj_size(payload), kExpectedMaxGCPayloadSize);
  EXPECT_EQ(get_memory_slot(payload), UINT8_MAX);

  address_t header = reinterpret_cast<address_t>(payload) - ROS_GC::kHeaderSize;
  ROS_GC::SetColor(header);
  EXPECT_TRUE(ROS_GC::IsColored(header));
  EXPECT_EQ(get_obj_size(payload), kExpectedMaxGCPayloadSize);
  EXPECT_EQ(get_memory_slot(payload), UINT8_MAX);
  ROS_GC::ClearColorBit(header);
  EXPECT_FALSE(ROS_GC::IsColored(header));
  EXPECT_EQ(get_obj_size(payload), kExpectedMaxGCPayloadSize);
  EXPECT_EQ(get_memory_slot(payload), UINT8_MAX);
}

TEST(HeapMemorySlotTest, GCArrayBufferExceedsPreviousPayloadLimit) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = JS_NewRuntime_GC(0, &current_slot);
  ASSERT_NE(rt, nullptr);
  int32_t buffer_slot = LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW;
  while (buffer_slot < LEPUS_MEMORY_SIZE_SLOTS - 1) {
    buffer_slot = LEPUS_AllocateMemorySlot(rt);
    ASSERT_GT(buffer_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  }
  ASSERT_EQ(buffer_slot, UINT8_MAX);
  current_slot = buffer_slot;

  LEPUSContext *ctx = LEPUS_NewContext(rt);
  ASSERT_NE(ctx, nullptr);
  LEPUS_SetGCPauseSuppressionMode(rt, true);

  std::string source = "globalThis.largeArrayBuffer = new ArrayBuffer(" +
                       std::to_string(kLargeArrayBufferLength) +
                       "); largeArrayBuffer.byteLength;";
  LEPUSValue result =
      LEPUS_Eval(ctx, source.c_str(), source.size(),
                 "large_array_buffer_test.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  int64_t byte_length = 0;
  ASSERT_EQ(LEPUS_ToInt64(ctx, &byte_length, result), 0);
  EXPECT_EQ(byte_length, kLargeArrayBufferLength);

  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  LEPUSValue buffer = LEPUS_GetPropertyStr(ctx, global, "largeArrayBuffer");
  ASSERT_TRUE(LEPUS_IsArrayBuffer(buffer));
  size_t buffer_size = 0;
  uint8_t *buffer_data = LEPUS_GetArrayBuffer(ctx, &buffer_size, buffer);
  ASSERT_NE(buffer_data, nullptr);
  EXPECT_EQ(buffer_size, kLargeArrayBufferLength);
  EXPECT_EQ(get_obj_size(buffer_data), kLargeArrayBufferLength);
  EXPECT_EQ(get_memory_slot(buffer_data), buffer_slot);

  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, GCHeaderStaysEightBytesWithMemoryTracking) {
  EXPECT_EQ(ROS_GC::kHeaderSize, sizeof(uint64_t));
  LEPUSRuntime *plain_rt = JS_NewRuntime_GC(0, nullptr);
  ASSERT_NE(plain_rt, nullptr);
  EXPECT_FALSE(plain_rt->ros_->HasMemoryTracking());

  void *plain_ptr = plain_rt->js_malloc_rt(plain_rt, 32, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(plain_ptr, nullptr);
  EXPECT_TRUE(ROS_GC::IsAllocatedByAllocator(
      reinterpret_cast<address_t>(plain_ptr) - ROS_GC::kHeaderSize));
  plain_ptr =
      plain_rt->js_realloc_rt(plain_rt, plain_ptr, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(plain_ptr, nullptr);
  EXPECT_TRUE(ROS_GC::IsAllocatedByAllocator(
      reinterpret_cast<address_t>(plain_ptr) - ROS_GC::kHeaderSize));
  LEPUS_FreeRuntime(plain_rt);

  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *tracked_rt = JS_NewRuntime_GC(0, &current_slot);
  ASSERT_NE(tracked_rt, nullptr);
  EXPECT_TRUE(tracked_rt->ros_->HasMemoryTracking());
  EXPECT_EQ(current_slot, LEPUS_MEMORY_CATEGORY_COMMON);
  ASSERT_GT(LoadMemorySlot(tracked_rt, LEPUS_MEMORY_CATEGORY_COMMON), 0u);

  int32_t first_slot = LEPUS_AllocateMemorySlot(tracked_rt);
  int32_t second_slot = LEPUS_AllocateMemorySlot(tracked_rt);
  ASSERT_GT(first_slot, LEPUS_MEMORY_CATEGORY_SLOT_OVERFLOW);
  ASSERT_GT(second_slot, first_slot);
  current_slot = first_slot;
  void *tracked_ptr =
      tracked_rt->js_malloc_rt(tracked_rt, 128, ALLOC_TAG_JSShape);
  ASSERT_NE(tracked_ptr, nullptr);
  EXPECT_GT(LoadMemorySlot(tracked_rt, first_slot), 0u);
  EXPECT_EQ(LoadMemorySlot(tracked_rt, second_slot), 0u);
  EXPECT_EQ(get_memory_slot(tracked_ptr), first_slot);
  EXPECT_TRUE(ROS_GC::IsAllocatedByAllocator(
      reinterpret_cast<address_t>(tracked_ptr) - ROS_GC::kHeaderSize));
  static_cast<uint8_t *>(tracked_ptr)[0] = 0x5a;

  const size_t first_size = LoadMemorySlot(tracked_rt, first_slot);
  current_slot = second_slot;
  void *second_ptr =
      tracked_rt->js_malloc_rt(tracked_rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(second_ptr, nullptr);
  EXPECT_EQ(LoadMemorySlot(tracked_rt, first_slot), first_size);
  EXPECT_GT(LoadMemorySlot(tracked_rt, second_slot), 0u);

  const size_t second_size = LoadMemorySlot(tracked_rt, second_slot);
  tracked_ptr = tracked_rt->js_realloc_rt(tracked_rt, tracked_ptr, 4096,
                                          ALLOC_TAG_JSShape);
  ASSERT_NE(tracked_ptr, nullptr);
  EXPECT_GT(LoadMemorySlot(tracked_rt, first_slot), first_size);
  EXPECT_EQ(LoadMemorySlot(tracked_rt, second_slot), second_size);
  EXPECT_EQ(get_memory_slot(tracked_ptr), first_slot);
  EXPECT_EQ(static_cast<uint8_t *>(tracked_ptr)[0], 0x5a);

  ExpectNoUnknownAllocations(tracked_rt);
  LEPUS_FreeRuntime(tracked_rt);
}

TEST(HeapMemorySlotTest, GCToRCResetDisablesMemoryTracking) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  LEPUSRuntime *rt = JS_NewRuntime_GC(0, &current_slot);
  ASSERT_NE(rt, nullptr);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 1);
  ASSERT_GT(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), 0u);

  LEPUS_SetRuntimeInfo(rt, "effect");
  EXPECT_FALSE(rt->gc_enable);
  EXPECT_EQ(LEPUS_IsMemorySlotTrackingEnabled(rt), 0);
  EXPECT_EQ(rt->malloc_state.ptr_to_current_slot, nullptr);
  for (size_t slot = 0; slot < LEPUS_MEMORY_SIZE_SLOTS; ++slot) {
    EXPECT_EQ(LoadMemorySlot(rt, slot), 0u);
  }

  void *ptr = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(ptr, nullptr);
  EXPECT_EQ(LoadMemorySlot(rt, LEPUS_MEMORY_CATEGORY_COMMON), 0u);
  rt->mf.lepus_free(&rt->malloc_state, ptr);
  ExpectNoUnknownAllocations(rt);
  LEPUS_FreeRuntime(rt);
}

TEST(HeapMemorySlotTest, GCJavaScriptAllocations) {
  RunJavaScriptMemorySlotTest(true);
}

TEST(HeapMemorySlotTest, GCJavaScriptReallocation) {
  RunJavaScriptMemorySlotReallocationTest(true);
}

TEST(HeapMemorySlotTest, GCMultipleAppSlotsReleasedIndependently) {
  RunMultipleAppMemorySlotTest(true);
}

TEST(HeapMemorySlotTest, GCConcurrentCollectionTracksCurrentSlot) {
  int32_t current_slot = LEPUS_MEMORY_CATEGORY_UNKNOWN;
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      JS_NewRuntime_GC(0, &current_slot), LEPUS_FreeRuntime);
  LEPUSRuntime *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  ASSERT_TRUE(rt->gc_enable);
  ASSERT_TRUE(rt->ros_->GetEnableConcurrent());
  const int32_t live_slot = LEPUS_AllocateMemorySlot(rt);
  const int32_t dead_slot = LEPUS_AllocateMemorySlot(rt);
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  current_slot = live_slot;
  void *live = rt->js_malloc_rt(rt, 64, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(live, nullptr);
  HandleScope roots(rt);
  roots.PushHandle(&live, HANDLE_TYPE_HEAP_OBJ);
  const size_t live_bytes = LoadMemorySlot(rt, live_slot);
  for (bool concurrent : {false, true}) {
    SCOPED_TRACE(concurrent);
    for (int cycle = 0; cycle < 3; ++cycle) {
      LEPUS_SetGCPauseSuppressionMode(rt, true);
      current_slot = dead_slot;
      AllocateSlotGarbage(rt);
      // No dump/LoadMemorySlot here: the collector must flush pending charges.
      LEPUS_SetGCPauseSuppressionMode(rt, false);
      CollectMemorySlots(rt, concurrent);
      EXPECT_EQ(LoadMemorySlot(rt, dead_slot), 0u);
      EXPECT_EQ(LoadMemorySlot(rt, live_slot), live_bytes);
      ExpectSlotSumMatchesAllocator(rt);
    }
  }
}

// ResetBitmap clears only the indexed prefix of each bitmap, so the mark bits
// of a group's first and last granules must both fall inside it.
TEST(HeapBitmapTest, ResetClearsFirstAndLastGranuleOfEveryGroup) {
  std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)> runtime(
      JS_NewRuntime_GC(0, nullptr), LEPUS_FreeRuntime);
  auto *rt = runtime.get();
  ASSERT_NE(rt, nullptr);
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  void *huge =
      rt->js_malloc_rt(rt, kHugeArrayBufferLength, ALLOC_TAG_WITHOUT_PTR);
  ASSERT_NE(huge, nullptr);

  constexpr address_t kGranule = address_t{1} << ROS_GC::kLogObjAlignment;
  int normal_groups = 0;
  int huge_groups = 0;
  for (ROS_GC::PageGroup &group : rt->ros_->GetPageGroups().GetGroupArray()) {
    if (!group.IsInitialized()) continue;
    group.IsHugeObj() ? ++huge_groups : ++normal_groups;
    ROS_GC::Bitmap *bitmap = group.GetBitmap();
    const address_t first = group.GetBegin();
    const address_t last = first + group.GetMaxCapacity() - kGranule;
    for (address_t addr : {first, last}) {
      EXPECT_FALSE(bitmap->MarkObject(addr));
      EXPECT_TRUE(bitmap->IsObjectMarked(addr));
    }
    bitmap->ResetBitmap();
    for (address_t addr : {first, last}) {
      EXPECT_FALSE(bitmap->IsObjectMarked(addr))
          << "group " << group.GetGroupIdx() << " offset " << addr - first;
    }
  }
  EXPECT_GT(normal_groups, 0);
  EXPECT_GT(huge_groups, 0);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
}
#endif

static std::string MakeScriptWithFunctions(int function_count) {
  std::string source;
  for (int i = 0; i < function_count; ++i) {
    const std::string id = std::to_string(i);
    source += "function f" + id + "(a, b) { var s" + id + " = 'value_" + id +
              "_' + a; return s" + id + " + b + " + id + "; }\n";
  }
  return source;
}

static std::vector<uint8_t> CompileToBytecode(LEPUSContext *ctx,
                                              const std::string &source) {
  LEPUSValue func =
      LEPUS_Eval(ctx, source.c_str(), source.length(), "bulk_load.js",
                 LEPUS_EVAL_FLAG_COMPILE_ONLY | LEPUS_EVAL_TYPE_GLOBAL);
  if (LEPUS_IsException(func)) return {};
  HandleScope func_scope(ctx, &func, HANDLE_TYPE_LEPUS_VALUE);
  size_t length = 0;
  uint8_t *buf =
      LEPUS_WriteObject(ctx, &length, func, LEPUS_WRITE_OBJ_BYTECODE);
  if (!buf) return {};
  std::vector<uint8_t> bytecode(buf, buf + length);
  if (!LEPUS_IsGCMode(ctx)) lepus_free(ctx, buf);
  return bytecode;
}

// Returns how many bytes `rt` can allocate in small chunks before its next
// full collection starts.
static size_t AllocatableBeforeNextCollection(LEPUSRuntime *rt) {
  constexpr size_t kChunkSize = 1024;
  constexpr size_t kMaxProbeSize = 256 * 1024 * 1024;
  const int collections = rt->ros_->gc_cnt;
  const size_t start = rt->ros_->GetAllocatedSize();
  size_t reached = start;
  while (reached - start < kMaxProbeSize) {
    if (!rt->js_malloc_rt(rt, kChunkSize, ALLOC_TAG_WITHOUT_PTR)) break;
    if (rt->ros_->gc_cnt != collections) break;
    reached = rt->ros_->GetAllocatedSize();
  }
  return reached - start;
}

using RuntimePtr = std::unique_ptr<LEPUSRuntime, decltype(&LEPUS_FreeRuntime)>;
using ContextPtr = std::unique_ptr<LEPUSContext, decltype(&LEPUS_FreeContext)>;

TEST_F(HeapTest, BulkLoadedBytecodeKeepsStartupHeadroom) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  // Only whole page groups of the reserved headroom can be mapped.
  constexpr size_t kTolerance = ROS_GC::kRosDefaultPageGroupSize;

  std::vector<uint8_t> bytecode =
      CompileToBytecode(ctx, MakeScriptWithFunctions(8000));
  ASSERT_FALSE(bytecode.empty());

  size_t startup_heap_size = 0;
  size_t startup_headroom = 0;
  {
    RuntimePtr fresh_rt(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
    ContextPtr fresh_ctx(LEPUS_NewContext(fresh_rt.get()), LEPUS_FreeContext);
    startup_heap_size = fresh_rt->ros_->GetHeapSize();
    startup_headroom = AllocatableBeforeNextCollection(fresh_rt.get());
  }

  RuntimePtr runtime(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  ContextPtr reader(LEPUS_NewContext(runtime.get()), LEPUS_FreeContext);
  LEPUSRuntime *rt = runtime.get();
  LEPUSValue func =
      LEPUS_EvalBinary(reader.get(), bytecode.data(), bytecode.size(),
                       LEPUS_EVAL_BINARY_LOAD_ONLY);
  ASSERT_FALSE(LEPUS_IsException(func));
  HandleScope func_scope(reader.get(), &func, HANDLE_TYPE_LEPUS_VALUE);
  // Without extra headroom the bytecode would visibly shrink the room left
  // for the first render.
  ASSERT_GT(rt->ros_->GetAllocatedSize(), startup_heap_size / 4);

  EXPECT_GE(AllocatableBeforeNextCollection(rt) + kTolerance, startup_headroom);
}

TEST_F(HeapTest, MemorySavingPolicyReservesLessHeadroomForBulkLoads) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  std::vector<uint8_t> bytecode =
      CompileToBytecode(ctx, MakeScriptWithFunctions(8000));
  ASSERT_FALSE(bytecode.empty());

  RuntimePtr runtime(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  LEPUSRuntime *rt = runtime.get();
  const size_t startup_heap_size = rt->ros_->GetHeapSize();
  ASSERT_EQ(LEPUS_SetGCMemoryPolicyLevel(rt, LEPUS_GC_MEMORY_POLICY_MIN_MEMORY),
            0);
  ContextPtr reader(LEPUS_NewContext(rt), LEPUS_FreeContext);
  const int collections = rt->ros_->gc_cnt;
  const size_t allocated_size_before_load = rt->ros_->GetAllocatedSize();
  const size_t heap_size_before_load = rt->ros_->GetHeapSize();

  LEPUSValue func =
      LEPUS_EvalBinary(reader.get(), bytecode.data(), bytecode.size(),
                       LEPUS_EVAL_BINARY_LOAD_ONLY);
  ASSERT_FALSE(LEPUS_IsException(func));
  HandleScope func_scope(reader.get(), &func, HANDLE_TYPE_LEPUS_VALUE);
  ASSERT_EQ(rt->ros_->gc_cnt, collections);
  ASSERT_GT(rt->ros_->GetAllocatedSize() - allocated_size_before_load,
            startup_heap_size / 4);

  // The minimum memory level keeps a quarter of the headroom, so a bulk load
  // reserves at most a quarter of a start-up heap.
  EXPECT_LE(rt->ros_->GetHeapSize() - heap_size_before_load,
            startup_heap_size / 4);
}

#ifdef ENABLE_COMPATIBLE_MM
TEST_F(HeapTest, BulkLoadKeepsHeadroomLeftByCollectionDuringIt) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  constexpr size_t kChunkSize = 1024;
  constexpr size_t kLoadedAfterCollection = 256 * 1024;
  static const char kLongLivedScript[] =
      "var kept = []; for (var i = 0; i < 50000; ++i) kept.push('item' + i);";

  RuntimePtr runtime(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  ContextPtr loader(LEPUS_NewContext(runtime.get()), LEPUS_FreeContext);
  LEPUSRuntime *rt = runtime.get();
  ROS_GC::GCTracer *tracer = rt->ros_->GetGCTracer();
  const size_t allocated_size_before_load = rt->ros_->GetAllocatedSize();

  const ROS_GC::GCTracer::BulkLoadMark mark = tracer->MarkBulkLoadStart();
  ASSERT_FALSE(LEPUS_IsException(
      LEPUS_Eval(loader.get(), kLongLivedScript, sizeof(kLongLivedScript) - 1,
                 "long_lived.js", LEPUS_EVAL_TYPE_GLOBAL)));
  // The collection sizes the limit from the data loaded so far.
  LEPUS_RunGC(rt);
  const size_t loaded_before_collection =
      rt->ros_->GetAllocatedSize() - allocated_size_before_load;
  const int collections = rt->ros_->gc_cnt;
  const size_t heap_size_after_collection = rt->ros_->GetHeapSize();
  for (size_t size = 0; size < kLoadedAfterCollection; size += kChunkSize) {
    ASSERT_NE(rt->js_malloc_rt(rt, kChunkSize, ALLOC_TAG_WITHOUT_PTR), nullptr);
  }
  ASSERT_EQ(rt->ros_->gc_cnt, collections);
  tracer->ReserveHeadroomAfterBulkLoad(mark);

  const size_t reserved_size =
      rt->ros_->GetHeapSize() - heap_size_after_collection;
  EXPECT_GE(reserved_size, kLoadedAfterCollection);
  EXPECT_LT(reserved_size, kLoadedAfterCollection + loaded_before_collection);
}
#endif

TEST_F(HeapTest, RepeatedBytecodeLoadsStillCollectGarbage) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  constexpr int kLoadCount = 32;
  constexpr size_t kChunkSize = 1024;
  // Less than one start-up heap, as between the scripts or dynamic components
  // that a page loads from bytecode one after another.
  constexpr size_t kGarbagePerLoad = 2 * 1024 * 1024;

  std::vector<uint8_t> bytecode =
      CompileToBytecode(ctx, MakeScriptWithFunctions(200));
  ASSERT_FALSE(bytecode.empty());

  RuntimePtr runtime(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  ContextPtr reader(LEPUS_NewContext(runtime.get()), LEPUS_FreeContext);
  LEPUSRuntime *rt = runtime.get();
  const size_t startup_heap_size = rt->ros_->GetHeapSize();
  size_t peak_allocated_size = 0;
  for (int i = 0; i < kLoadCount; ++i) {
    LEPUSValue func =
        LEPUS_EvalBinary(reader.get(), bytecode.data(), bytecode.size(),
                         LEPUS_EVAL_BINARY_LOAD_ONLY);
    ASSERT_FALSE(LEPUS_IsException(func));
    for (size_t size = 0; size < kGarbagePerLoad; size += kChunkSize) {
      rt->js_malloc_rt(rt, kChunkSize, ALLOC_TAG_WITHOUT_PTR);
    }
    peak_allocated_size =
        std::max(peak_allocated_size, rt->ros_->GetAllocatedSize());
  }

  // Without collections the garbage would add up to kLoadCount times
  // kGarbagePerLoad.
  EXPECT_LT(peak_allocated_size, 2 * startup_heap_size);
}

TEST_F(HeapTest, DiscardedBytecodeLoadsAreCollected) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  // Loads only, without other garbage: each dropped load is the garbage.
  constexpr int kLoadCount = 200;

  std::vector<uint8_t> bytecode =
      CompileToBytecode(ctx, MakeScriptWithFunctions(1000));
  ASSERT_FALSE(bytecode.empty());

  RuntimePtr runtime(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  ContextPtr reader(LEPUS_NewContext(runtime.get()), LEPUS_FreeContext);
  LEPUSRuntime *rt = runtime.get();
  const size_t startup_heap_size = rt->ros_->GetHeapSize();
  size_t peak_allocated_size = 0;
  for (int i = 0; i < kLoadCount; ++i) {
    LEPUSValue func =
        LEPUS_EvalBinary(reader.get(), bytecode.data(), bytecode.size(),
                         LEPUS_EVAL_BINARY_LOAD_ONLY);
    ASSERT_FALSE(LEPUS_IsException(func));
    peak_allocated_size =
        std::max(peak_allocated_size, rt->ros_->GetAllocatedSize());
  }

  // Without collections the loads would add up to kLoadCount times the size
  // of one.
  EXPECT_LT(peak_allocated_size, 2 * startup_heap_size);
}

TEST_F(HeapTest, PageGroupSlotsAreConstructedOnDemand) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "page groups are specific to tracing GC";
  }
  const ROS_GC::PageGroups &page_groups = ctx->rt->ros_->GetPageGroups();
  size_t initialized_groups = 0;
  for (const ROS_GC::PageGroup &group : page_groups.GetGroupArray()) {
    if (group.IsInitialized()) ++initialized_groups;
  }
  EXPECT_EQ(page_groups.GetGroupsNum(), initialized_groups);
  EXPECT_LT(page_groups.GetGroupsNum(), ROS_GC::kRosDefaultPageGroupNums);
}

TEST_F(HeapTest, MemoryUsageCountsAllPageGroupSlots) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "page groups are specific to tracing GC";
  }
#ifndef ENABLE_QUICKJS_DEBUGGER
  GTEST_SKIP() << "memory usage is only computed in debugger builds";
#else
  LEPUSMemoryUsage usage;
  LEPUS_ComputeMemoryUsage(ctx->rt, &usage);
  // The slots of all groups are allocated up front, constructed or not.
  EXPECT_GE(static_cast<size_t>(usage.base_malloc_size),
            sizeof(ROS_GC::RosAllocImpl) +
                sizeof(ROS_GC::PageGroup) * ROS_GC::kRosDefaultPageGroupNums);
#endif
}

TEST_F(HeapTest, PageGroupCreatedDuringConcurrentMarkHasBarrierEnabled) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "page groups are specific to tracing GC";
  }
  ROS_GC::PageGroups &page_groups = ctx->rt->ros_->GetPageGroups();
  page_groups.SetConcurrentMarkForAll(true);
  ROS_GC::PageGroup &group = page_groups.NewPageGroup();
  EXPECT_TRUE(
      ROS_GC::PageGroups::GetIsConcurrentMarkingFromAddr(group.GetBegin()));

  page_groups.SetConcurrentMarkForAll(false);
  EXPECT_FALSE(
      ROS_GC::PageGroups::GetIsConcurrentMarkingFromAddr(group.GetBegin()));
}

// Creates a runtime named `info` that sees `settings` besides the loaded
// ones. Creating a runtime reloads the settings, so they are added after it.
static RuntimePtr NewNamedRuntime(const char *info, int settings) {
  RuntimePtr runtime(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  const int loaded_settings = settingsFlag;
  settingsFlag |= settings;
  LEPUS_SetRuntimeInfo(runtime.get(), info);
  settingsFlag = loaded_settings;
  return runtime;
}

TEST_F(HeapTest, LepusNGHeapSettingsRaiseStartupLimitWithoutMappingIt) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  RuntimePtr plain_rt(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  const size_t default_heap_size = plain_rt->ros_->GetHeapSize();
  const size_t default_group_count =
      plain_rt->ros_->GetPageGroups().GetGroupsNum();
  EXPECT_EQ(NewNamedRuntime("Lynx_LepusNG", 0)->ros_->GetHeapSize(),
            default_heap_size);

  const struct {
    int setting;
    size_t heap_size;
  } kCases[] = {
      {LEPUSNG_HEAP_16, 16 * MB},
      {LEPUSNG_HEAP_24, 24 * MB},
      {LEPUSNG_HEAP_32, 32 * MB},
  };
  for (const auto &test_case : kCases) {
    RuntimePtr rt = NewNamedRuntime("Lynx_LepusNG", test_case.setting);
    EXPECT_EQ(rt->ros_->GetHeapSize(), test_case.heap_size);
    // Mapping the limit up front would slow down creating the runtime.
    EXPECT_EQ(rt->ros_->GetPageGroups().GetGroupsNum(), default_group_count);
  }
}

TEST_F(HeapTest, LepusNGHeapSettingsKeepOtherRuntimesStartupLimit) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  RuntimePtr plain_rt(LEPUS_NewRuntime(), LEPUS_FreeRuntime);
  RuntimePtr js_rt = NewNamedRuntime("Lynx_JS", LEPUSNG_HEAP_32);

  EXPECT_EQ(js_rt->ros_->GetHeapSize(), plain_rt->ros_->GetHeapSize());
}

TEST_F(HeapTest, LepusNGStartupLimitPostponesFirstCollection) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  RuntimePtr default_rt = NewNamedRuntime("Lynx_LepusNG", 0);
  ContextPtr default_ctx(LEPUS_NewContext(default_rt.get()), LEPUS_FreeContext);
  const size_t default_headroom =
      AllocatableBeforeNextCollection(default_rt.get());

  RuntimePtr raised_rt = NewNamedRuntime("Lynx_LepusNG", LEPUSNG_HEAP_32);
  ContextPtr raised_ctx(LEPUS_NewContext(raised_rt.get()), LEPUS_FreeContext);

  // 32MB is four times the default 8MB start-up heap.
  EXPECT_GT(AllocatableBeforeNextCollection(raised_rt.get()),
            3 * default_headroom);
}

TEST_F(HeapTest, MemoryPolicyKeepsLepusNGStartupLimitUntilFirstCollection) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "heap limit policy is specific to tracing GC";
  }
  RuntimePtr rt = NewNamedRuntime("Lynx_LepusNG", LEPUSNG_HEAP_32);
  ContextPtr context(LEPUS_NewContext(rt.get()), LEPUS_FreeContext);

  ASSERT_EQ(
      LEPUS_SetGCMemoryPolicyLevel(rt.get(), LEPUS_GC_MEMORY_POLICY_MIN_MEMORY),
      0);
  EXPECT_EQ(rt->ros_->GetHeapSize(), 32 * MB);

  // From the first collection on, the heap is sized from the live data.
  LEPUS_RunGC(rt.get());
  EXPECT_LT(rt->ros_->GetHeapSize(), 32 * MB);
}

#ifdef ENABLE_COMPATIBLE_MM
constexpr int64_t kExternalMB = 1024 * 1024;

TEST_F(HeapTest, ExternalMemoryQueryPreservesLargeBalance) {
  auto *rt = LEPUS_GetRuntime(ctx);
  constexpr int64_t step = 64 * kExternalMB;
  constexpr int64_t large = INT64_MAX - step;
  EXPECT_EQ(NapiAdjustExternalMemory(rt, large), large);
  const int before = rt->ros_->gc_cnt;
  EXPECT_EQ(NapiAdjustExternalMemory(rt, step), INT64_MAX);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), INT64_MAX);
  EXPECT_EQ(rt->ros_->napi_external_low, large);
  EXPECT_EQ(rt->ros_->gc_cnt, before);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -INT64_MAX), 0);
}

TEST_F(HeapTest, ExternalMemoryGrowthSpansSignedRange) {
  auto *rt = LEPUS_GetRuntime(ctx);
  const int before = rt->ros_->gc_cnt;
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, INT64_MIN), INT64_MIN);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, INT64_MAX), -1);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 0);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), 0);
  EXPECT_EQ(rt->ros_->napi_external_low, INT64_MIN);
  EXPECT_EQ(rt->ros_->gc_cnt, before);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 1);
  EXPECT_EQ(rt->ros_->gc_cnt, before + 1);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -1), 0);
}

TEST_F(HeapTest, ExternalMemoryRefundRestoresPressure) {
  auto *rt = LEPUS_GetRuntime(ctx);
  for (int64_t peak : {INT64_MAX - 1, INT64_MAX}) {
    const int before = rt->ros_->gc_cnt;
    EXPECT_EQ(NapiAdjustExternalMemory(rt, peak), peak);
    for (int i = 0; i < 3; ++i) {
      const int64_t next = peak == INT64_MAX ? INT64_MIN : INT64_MAX;
      EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), next);
      EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), next);
      EXPECT_EQ(NapiAdjustExternalMemory(rt, -1), peak);
    }
    EXPECT_EQ(NapiAdjustExternalMemory(rt, -peak), 0);
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), 0);
    EXPECT_EQ(rt->ros_->gc_cnt, before + 1);
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 1);
    EXPECT_EQ(rt->ros_->gc_cnt, before + 1);
    EXPECT_EQ(NapiAdjustExternalMemory(rt, -1), 0);
  }
}

TEST_F(HeapTest, ExternalMemoryBelowMinimumTracksGrowth) {
  auto *rt = LEPUS_GetRuntime(ctx);
  const int before = rt->ros_->gc_cnt;
  EXPECT_EQ(NapiAdjustExternalMemory(rt, INT64_MIN), INT64_MIN);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(NapiAdjustExternalMemory(rt, -1), INT64_MAX);
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), INT64_MAX);
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), INT64_MIN);
  }
  EXPECT_EQ(rt->ros_->gc_cnt, before);
  constexpr int64_t step = 64 * kExternalMB;
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -step), INT64_MAX - step + 1);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, step), INT64_MIN);
  EXPECT_EQ(rt->ros_->gc_cnt, before + 1);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, INT64_MAX), -1);
  EXPECT_EQ(rt->ros_->gc_cnt, before + 2);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 0);
}

TEST_F(HeapTest, ExternalMemoryAboveMaximumTracksGrowth) {
  auto *rt = LEPUS_GetRuntime(ctx);
  const int before = rt->ros_->gc_cnt;
  EXPECT_EQ(NapiAdjustExternalMemory(rt, INT64_MAX), INT64_MAX);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, INT64_MAX), -2);
  EXPECT_EQ(rt->ros_->gc_cnt, before + 2);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -INT64_MAX), INT64_MAX);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -INT64_MAX), 0);
  EXPECT_EQ(rt->ros_->gc_cnt, before + 2);
}

TEST_F(HeapTest, ExternalMemoryCollectsOnlyAfterEnoughGrowth) {
  LEPUSRuntime *rt = LEPUS_GetRuntime(ctx);
  const int before = rt->ros_->gc_cnt;
  // Balanced reports below the limit do not add up.
  for (int i = 0; i < 1000; ++i) {
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 16 * kExternalMB), 16 * kExternalMB);
    EXPECT_EQ(NapiAdjustExternalMemory(rt, -16 * kExternalMB), 0);
  }
  EXPECT_EQ(rt->ros_->gc_cnt, before);
  // Retained memory raises the limit, so the collections stay rare.
  for (int i = 1; i <= 1024; ++i) {
    EXPECT_EQ(NapiAdjustExternalMemory(rt, kExternalMB), i * kExternalMB);
  }
  EXPECT_GT(rt->ros_->gc_cnt, before);
  EXPECT_LE(rt->ros_->gc_cnt, before + 10);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -1024 * kExternalMB), 0);
}

TEST_F(HeapTest, ExternalMemoryWaitsForGCPauseSuppression) {
  LEPUSRuntime *rt = LEPUS_GetRuntime(ctx);
  const int before = rt->ros_->gc_cnt;
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  NapiAdjustExternalMemory(rt, 256 * kExternalMB);
  EXPECT_EQ(rt->ros_->gc_cnt, before);
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  NapiAdjustExternalMemory(rt, 1);
  EXPECT_EQ(rt->ros_->gc_cnt, before + 1);
}

// The finalizer of the buffer reports each entry of `on_free`. Tests keep
// owners static because a buffer that a failing test leaks is freed with the
// runtime.
struct ExternalOwner {
  std::vector<int64_t> on_free;
  int freed = 0;
  uint8_t data = 0;

  LEPUSValue NewBuffer(LEPUSContext *ctx) {
    return LEPUS_NewArrayBuffer(
        ctx, &data, 1,
        [](LEPUSRuntime *rt, void *opaque, void *) {
          auto *owner = static_cast<ExternalOwner *>(opaque);
          ++owner->freed;
          for (int64_t size : owner->on_free)
            NapiAdjustExternalMemory(rt, size);
        },
        this, false);
  }
};

class ExternalGrowthObserver final : public GCObserver {
 public:
  explicit ExternalGrowthObserver(LEPUSRuntime *runtime) : rt(runtime) {}

  void OnGC(std::string info) override {
    if (info.find("is_full_gc") == std::string::npos) return;
    ++calls;
    if (calls == 1) NapiAdjustExternalMemory(rt, 64 * kExternalMB);
  }

  LEPUSRuntime *rt;
  int calls = 0;
};

static void CheckDeferredExternalReport(LEPUSRuntime *rt, bool explicit_gc) {
  ExternalGrowthObserver observer(rt);
  ScopedGCObserverRegistration registration(rt, &observer);
  const auto total = (explicit_gc ? 64 : 104) * kExternalMB;
  if (explicit_gc) {
    LEPUS_RunGC(rt);
  } else {
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 40 * kExternalMB), total);
  }
  EXPECT_EQ(observer.calls, 1);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), total);
  EXPECT_EQ(observer.calls, 1);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), total + 1);
  EXPECT_EQ(observer.calls, 2);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -total - 1), 0);
}

TEST_F(HeapTest, ExternalMemoryDefersObserverGrowth) {
  CheckDeferredExternalReport(LEPUS_GetRuntime(ctx), false);
}

TEST_F(HeapTest, ExternalMemoryDefersObserverGrowthFromExplicitGC) {
  CheckDeferredExternalReport(LEPUS_GetRuntime(ctx), true);
}

static void StartConcurrentMark(LEPUSRuntime *rt) {
  rt->ros_->GetGCTracer()->SetGCTaskType(ROS_GC::GCTaskType::kDoConMark);
  rt->collector_->RunFullCollection();
}

TEST_F(HeapTest, ExternalMemoryCollectsGarbageCreatedDuringConcurrentMark) {
  static ExternalOwner owner;
  owner = {{-256 * kExternalMB}};
  LEPUSRuntime *rt = LEPUS_GetRuntime(ctx);
  StartConcurrentMark(rt);
  ASSERT_TRUE(rt->ros_->GetConcurrentMarkState());
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  {
    HandleScope scope(rt);
    LEPUSValue owner_buffer = owner.NewBuffer(ctx);
    scope.PushHandle(&owner_buffer, HANDLE_TYPE_LEPUS_VALUE);
    NapiAdjustExternalMemory(rt, 256 * kExternalMB);
  }
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  ASSERT_TRUE(rt->ros_->GetConcurrentMarkState());
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 1);
  EXPECT_EQ(owner.freed, 1);
}

TEST_F(HeapTest, ExternalMemoryCollectsGarbageCreatedDuringConcurrentSweep) {
  static ExternalOwner owner;
  owner = {{-256 * kExternalMB}};
  LEPUSRuntime *rt = LEPUS_GetRuntime(ctx);
  StartConcurrentMark(rt);
  ASSERT_TRUE(rt->collector_->TriggerConcurrentSweep(0));
  LEPUS_SetGCPauseSuppressionMode(rt, true);
  {
    HandleScope scope(rt);
    LEPUSValue owner_buffer = owner.NewBuffer(ctx);
    scope.PushHandle(&owner_buffer, HANDLE_TYPE_LEPUS_VALUE);
    NapiAdjustExternalMemory(rt, 256 * kExternalMB);
  }
  LEPUS_SetGCPauseSuppressionMode(rt, false);
  ASSERT_TRUE(rt->ros_->GetConcurrentSweepState());
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 1);
  EXPECT_EQ(owner.freed, 1);
}

TEST_F(HeapTest, ExternalMemoryRetriesAfterFinalizerReportsGrowth) {
  static ExternalOwner inner;
  inner = {{-256 * kExternalMB}};
  static ExternalOwner outer;
  outer = {{-40 * kExternalMB, 256 * kExternalMB}};
  LEPUSRuntime *rt = LEPUS_GetRuntime(ctx);
  {
    HandleScope inner_scope(rt);
    LEPUSValue inner_buffer = inner.NewBuffer(ctx);
    inner_scope.PushHandle(&inner_buffer, HANDLE_TYPE_LEPUS_VALUE);
    {
      HandleScope outer_scope(rt);
      LEPUSValue outer_buffer = outer.NewBuffer(ctx);
      outer_scope.PushHandle(&outer_buffer, HANDLE_TYPE_LEPUS_VALUE);
    }
    // The finalizer reports the memory that `inner` owns.
    EXPECT_EQ(NapiAdjustExternalMemory(rt, 40 * kExternalMB),
              256 * kExternalMB);
    ASSERT_EQ(outer.freed, 1);
    ASSERT_EQ(inner.freed, 0);
  }
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 1), 1);
  EXPECT_EQ(inner.freed, 1);
}

TEST_F(HeapTest, ExternalMemoryReportDuringTeardownKeepsFinalizers) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "requires tracing GC";
  }
  constexpr int kCount = 100;
  static int freed;
  static uint8_t data[kCount];
  freed = 0;
  LEPUSRuntime *rt = LEPUS_NewRuntime();
  LEPUSContext *context = LEPUS_NewContext(rt);
  for (int i = 0; i < kCount; ++i) {
    LEPUS_NewArrayBuffer(
        context, data + i, 1,
        [](LEPUSRuntime *rt, void *, void *) {
          if (++freed == 1) NapiAdjustExternalMemory(rt, 256 * kExternalMB);
        },
        nullptr, false);
  }
  LEPUS_FreeContext(context);
  LEPUS_FreeRuntime(rt);
  EXPECT_EQ(freed, kCount);
}

TEST_F(HeapTest, ExternalMemoryTotalSurvivesOuterObjectReports) {
  LEPUSRuntime *rt = LEPUS_GetRuntime(ctx);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, kExternalMB), kExternalMB);
  UpdateOuterObjSize(rt, 512 * kExternalMB);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, 0), kExternalMB);
  EXPECT_EQ(NapiAdjustExternalMemory(rt, -kExternalMB), 0);
}
#endif

TEST_F(HeapTest, LoadingBytecodeDoesNotRegisterFunctionsForFinalization) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "finalizer registrations are specific to tracing GC";
  }
  constexpr int kFunctionCount = 2000;

  std::vector<uint8_t> bytecode =
      CompileToBytecode(ctx, MakeScriptWithFunctions(kFunctionCount));
  ASSERT_FALSE(bytecode.empty());

  LEPUSRuntime *rt = LEPUS_NewRuntime();
  LEPUSContext *reader = LEPUS_NewContext(rt);
  const size_t registrations_before = rt->finalizerSet->Size();
  {
    LEPUSValue func = LEPUS_EvalBinary(reader, bytecode.data(), bytecode.size(),
                                       LEPUS_EVAL_BINARY_LOAD_ONLY);
    ASSERT_FALSE(LEPUS_IsException(func));
    HandleScope func_scope(reader, &func, HANDLE_TYPE_LEPUS_VALUE);

    // Function bytecode has no finalizer; the debugger unlinks dead functions
    // in BytecodeListFinalizer. Registering every function read would only
    // slow down each load and each collection.
    EXPECT_LT(rt->finalizerSet->Size() - registrations_before,
              static_cast<size_t>(kFunctionCount));
  }
  LEPUS_FreeContext(reader);
  LEPUS_FreeRuntime(rt);
}

class MemoryLimitTest : public HeapTest {
 protected:
  static constexpr size_t kLimit = 16 * MB;
  int reports = 0;
  LEPUSOutOfMemoryInfo info = {};
  static void Record(LEPUSRuntime *rt, const LEPUSOutOfMemoryInfo *info,
                     void *opaque) {
    auto *test = static_cast<MemoryLimitTest *>(opaque);
    ++test->reports;
    test->info = *info;
    EXPECT_EQ(info->heap_bytes, LEPUS_GetHeapSize(rt));
  }
  void SetUp() override {
    HeapTest::SetUp();
    LEPUS_SetOutOfMemoryCallback(get_rt(), Record, this);
    LEPUS_SetMemoryLimit(get_rt(), kLimit);
  }
  std::string Eval(const std::string &source) {
    LEPUSValue result = LEPUS_Eval(ctx, source.c_str(), source.size(),
                                   "memory_limit.js", LEPUS_EVAL_TYPE_GLOBAL);
    if (LEPUS_IsException(result)) return "<exception>";
    HandleScope scope(ctx, &result, HANDLE_TYPE_LEPUS_VALUE);
    const char *str = LEPUS_ToCString(ctx, result);
    std::string value = str ? str : "<null>";
    if (!ctx->gc_enable) {
      LEPUS_FreeCString(ctx, str);
      LEPUS_FreeValue(ctx, result);
    }
    return value;
  }
};

constexpr char kFillHeapUntilThrow[] = R"(
  var keep = [], error;
  try { for (;;) {
    var chunk = [];
    for (var i = 0; i < 1024; i++) chunk.push({});
    keep.push(chunk);
  } } catch (e) { error = e; }
  keep = null; error instanceof InternalError ? error.message : String(error);
)";

TEST_F(MemoryLimitTest, ReportsOnceAndIgnoresOversizedRequests) {
  EXPECT_EQ(Eval("try { new ArrayBuffer(33554432); } catch(e) { e.message; }"),
            "out of memory");
  if (ctx->gc_enable) {
    LEPUSRuntime *rt = get_rt();
    LEPUS_SetMemoryLimit(rt, SIZE_MAX);
    const int gc_count = rt->ros_->gc_cnt;
    EXPECT_EQ(rt->js_malloc_rt(rt, rt->ros_->GetHeapGrowthLimit() + 1,
                               ALLOC_TAG_WITHOUT_PTR),
              nullptr);
    EXPECT_EQ(rt->ros_->gc_cnt, gc_count);
    LEPUS_SetMemoryLimit(rt, kLimit);
  }
  EXPECT_EQ(reports, 0);
  EXPECT_EQ(Eval(kFillHeapUntilThrow), "out of memory");
  ASSERT_EQ(reports, 1);
  EXPECT_EQ(info.limit_bytes, kLimit);
  // Reference counting admits a request by the size asked for but charges the
  // block malloc returns, so the last admitted request can take the usage past
  // the cap by that block's rounding: a few bytes, or a page for a large block.
  const size_t rounding = ctx->gc_enable ? 0 : 64 * KB;
  EXPECT_LE(info.used_bytes, kLimit + rounding);
  EXPECT_GT(info.used_bytes, kLimit / 2);
  EXPECT_GT(info.request_bytes, 0u);
  EXPECT_LE(info.heap_bytes, info.used_bytes);
  LEPUS_SetOutOfMemoryCallback(get_rt(), Record, this);
  EXPECT_EQ(Eval(kFillHeapUntilThrow), "out of memory");
  EXPECT_EQ(reports, 1);
}

TEST_F(MemoryLimitTest, CollectsCyclesBeforeAndAfterOutOfMemory) {
  LEPUS_SetGCThreshold(get_rt(), 4 * kLimit);
  LEPUS_SetMemoryLimit(get_rt(), kLimit);
  const char *cycles = R"(
    for (var i = 0; i < 32768; i++) {
      var node = {padding: new Array(64).fill(0)}; node.self = node;
    } 'done';
  )";
  EXPECT_EQ(Eval(cycles), "done");
  ASSERT_EQ(Eval(kFillHeapUntilThrow), "out of memory");
  EXPECT_EQ(Eval(cycles), "done");
}

TEST_F(MemoryLimitTest, IgnoresFreePagesOfMappedHeap) {
  if (!ctx->gc_enable) GTEST_SKIP();
  constexpr size_t kMappedLimit = 96 * MB, kHugeBufferSize = 40 * MB;
  auto *rt = get_rt();
  LEPUS_SetMemoryLimit(rt, kMappedLimit);
  ASSERT_EQ(Eval(R"(
    var buffers = [];
    for (var i = 0; i < 960; i++) buffers.push(new ArrayBuffer(65536));
    for (var i = 0; i < buffers.length; i += 2) buffers[i] = null;
    buffers.length;
  )"),
            "960");
  LEPUS_RunGC(rt);
  ASSERT_GT(rt->ros_->GetCurrentSpaceCapacity() + kHugeBufferSize,
            kMappedLimit);
  const std::string size = std::to_string(kHugeBufferSize);
  EXPECT_EQ(Eval("new ArrayBuffer(" + size + ").byteLength"), size);
}

TEST_F(HeapTest, CompactVarRefLayoutPreservesPointer) {
  LEPUSValue first = LEPUS_NewInt32(ctx, 1);
  LEPUSValue second = LEPUS_NewInt32(ctx, 2);
  JSVarRefGC var_ref;

  js_var_ref_gc_init(&var_ref, &first);
  EXPECT_EQ(js_var_ref_gc_pvalue(&var_ref), &first);
  Release_StoreJSVarRefGCPValue(&var_ref, &second);
  EXPECT_EQ(Acquire_LoadJSVarRefGCPValue(&var_ref), &second);
}

TEST_F(HeapTest, CompactPropertyAndObjectLayout) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "compact property layout is specific to tracing GC";
  }

  static_assert(sizeof(JSPropertyGC) == sizeof(LEPUSValue));
  EXPECT_EQ(sizeof(JSPropertyGC), sizeof(LEPUSValue));

  if (sizeof(void *) == 8 && sizeof(LEPUSValue) == 8) {
    EXPECT_EQ(sizeof(JSProperty), 16u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_OBJECT), 64u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_ERROR), 72u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_BOUND_FUNCTION), 72u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_NUMBER), 72u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_C_FUNCTION), 80u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_REGEXP), 80u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_ARRAY), 88u);
    EXPECT_EQ(GetLEPUSObjectAllocSize(JS_CLASS_BYTECODE_FUNCTION), 88u);

    size_t allocated_before = ctx->rt->ros_->GetAllocatedSize();
    void *ordinary_slot = lepus_malloc(
        ctx, GetLEPUSObjectAllocSize(JS_CLASS_OBJECT), ALLOC_TAG_WITHOUT_PTR);
    ASSERT_NE(ordinary_slot, nullptr);
    HandleScope ordinary_slot_scope(ctx, ordinary_slot,
                                    HANDLE_TYPE_DIR_HEAP_OBJ);
    EXPECT_EQ(ctx->rt->ros_->GetAllocatedSize() - allocated_before, 72u);
  }

  LEPUSValue obj = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(obj));
  HandleScope obj_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(obj);

  if (CanInlineLEPUSObjectProperties(JS_CLASS_OBJECT)) {
    EXPECT_EQ(get_obj_size(p), GetLEPUSObjectAllocSize(JS_CLASS_OBJECT));
    EXPECT_TRUE(IS_IN_OBJECT_PROP(p, p->gc_prop));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p->gc_prop) -
                  reinterpret_cast<uintptr_t>(p),
              GetLEPUSObjectInlinePropOffset(JS_CLASS_OBJECT));
  } else {
    EXPECT_EQ(get_obj_size(p), LEPUS_OBJECT_SIZE);
    EXPECT_FALSE(IS_IN_OBJECT_PROP(p, p->gc_prop));
  }

  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, obj, "a", LEPUS_NewInt32(ctx, 1)), 1);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, obj, "b", LEPUS_NewInt32(ctx, 2)), 1);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, obj, "c", LEPUS_NewInt32(ctx, 3)), 1);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, obj, "d", LEPUS_NewInt32(ctx, 4)), 1);
  EXPECT_EQ(IS_IN_OBJECT_PROP(p, p->gc_prop),
            CanInlineLEPUSObjectProperties(JS_CLASS_OBJECT));

  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, obj, "e", LEPUS_NewInt32(ctx, 5)), 1);
  EXPECT_FALSE(IS_IN_OBJECT_PROP(p, p->gc_prop));
  EXPECT_GE(get_obj_size(p->gc_prop),
            p->shape->prop_size * sizeof(JSPropertyGC));

  LEPUS_RunGC(ctx->rt);
  LEPUSValue value = LEPUS_GetPropertyStr(ctx, obj, "e");
  EXPECT_TRUE(LEPUS_IsNumber(value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(value), 5);
}

TEST_F(HeapTest, ShapeStoreMarksTargetDuringConcurrentMark) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "shape barriers are specific to tracing GC";
  }

#ifdef ENABLE_COMPATIBLE_MM
  constexpr char first_setter_source[] =
      "(function(object, value) { object.first = value; })";
  LEPUSValue first_setter =
      LEPUS_Eval(ctx, first_setter_source, sizeof(first_setter_source) - 1,
                 "shape_first_setter.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(first_setter));
  HandleScope scope(ctx, &first_setter, HANDLE_TYPE_LEPUS_VALUE);

  constexpr char second_setter_source[] =
      "(function(object, value) { object.second = value; })";
  LEPUSValue second_setter =
      LEPUS_Eval(ctx, second_setter_source, sizeof(second_setter_source) - 1,
                 "shape_second_setter.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(second_setter));
  scope.PushHandle(&second_setter, HANDLE_TYPE_LEPUS_VALUE);

  LEPUSValue objects[] = {LEPUS_NewObject(ctx), LEPUS_NewObject(ctx),
                          LEPUS_NewObject(ctx)};
  for (LEPUSValue &object : objects) {
    ASSERT_FALSE(LEPUS_IsException(object));
    scope.PushHandle(&object, HANDLE_TYPE_LEPUS_VALUE);
    LEPUSValueConst argv[] = {object, LEPUS_NewInt32(ctx, 1)};
    LEPUSValue result = LEPUS_Call(ctx, first_setter, LEPUS_UNDEFINED, 2, argv);
    ASSERT_FALSE(LEPUS_IsException(result));
  }

  for (int index = 0; index < 2; index++) {
    LEPUSValueConst argv[] = {objects[index], LEPUS_NewInt32(ctx, 2)};
    LEPUSValue result =
        LEPUS_Call(ctx, second_setter, LEPUS_UNDEFINED, 2, argv);
    ASSERT_FALSE(LEPUS_IsException(result));
  }

  LEPUSObject *pending_object = LEPUS_VALUE_GET_OBJ(objects[2]);
  JSShape *shape = LEPUS_VALUE_GET_OBJ(objects[1])->shape;
  ASSERT_EQ(shape->parent, pending_object->shape);
  ASSERT_EQ(pending_object->shape->transition.target, shape);
  address_t shape_addr =
      reinterpret_cast<address_t>(shape) - ROS_GC::kHeaderSize;

  // A real concurrent mark scans every hashed shape as a root, which would
  // hide the barrier, so the store runs under a simulated marking state.
  // Run a GC first: the buffer the barrier records into is set up by the
  // first collection, and without it the recorded page is later unmapped
  // with the wrong size. Then keep the GC from starting a phase: a
  // concurrent sweep would free the shape once it is unmarked.
  LEPUSRuntime *rt = ctx->rt;
  rt->collector_->EnureConcurrentIsCompleted();
  LEPUS_RunGC(rt);
  rt->collector_->SetForbidGC();
  rt->ros_->UnMarkObject(shape_addr);
  bool marked_before_store = rt->ros_->IsObjectMarked(shape_addr);

  ctx->con_mark_state = true;
  rt->con_mark_state = true;
  LEPUSValueConst argv[] = {objects[2], LEPUS_NewInt32(ctx, 3)};
  LEPUSValue result = LEPUS_Call(ctx, second_setter, LEPUS_UNDEFINED, 2, argv);
  rt->con_mark_state = false;
  ctx->con_mark_state = false;
  bool marked_after_store = rt->ros_->IsObjectMarked(shape_addr);

  // Drop what the barrier recorded outside a real cycle. The next cycle would
  // otherwise start with the shape marked, and so not trace from it, and
  // would scan the recorded reference.
  rt->collector_->ResetBitmap();
  rt->ros_->GetPageGroups().ResetPageListIfNeeded();
  rt->collector_->ResetForbidGC();

  ASSERT_FALSE(LEPUS_IsException(result));
  EXPECT_FALSE(marked_before_store);
  EXPECT_TRUE(marked_after_store);
  EXPECT_EQ(pending_object->shape, shape);

  // The shape survives a GC and still describes the object.
  LEPUS_RunGC(rt);
  LEPUSValue value = LEPUS_GetPropertyStr(ctx, objects[2], "second");
  ASSERT_TRUE(LEPUS_VALUE_IS_INT(value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(value), 3);
#endif
}

TEST_F(HeapTest, CompactAccessorAndAutoInitSurviveGC) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "compact property layout is specific to tracing GC";
  }

#ifdef ENABLE_COMPATIBLE_MM
  LEPUSValue native_accessor = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(native_accessor));
  HandleScope native_accessor_scope(ctx, &native_accessor,
                                    HANDLE_TYPE_LEPUS_VALUE);
  JSAtom accessor_atom = LEPUS_NewAtom(ctx, "nativeAccessor");
  native_accessor_scope.PushLEPUSAtom(accessor_atom);
  LEPUSObject *getter_object = nullptr;
  {
    LEPUSValue getter =
        LEPUS_NewCFunction(ctx, ReturnFortyTwo, "returnFortyTwo", 0);
    ASSERT_FALSE(LEPUS_IsException(getter));
    HandleScope getter_scope(ctx, &getter, HANDLE_TYPE_LEPUS_VALUE);
    getter_object = LEPUS_VALUE_GET_OBJ(getter);
    ASSERT_EQ(
        LEPUS_DefinePropertyGetSet(ctx, native_accessor, accessor_atom, getter,
                                   LEPUS_UNDEFINED, LEPUS_PROP_CONFIGURABLE),
        1);
  }

  JSAtom autoinit_atom = LEPUS_NewAtom(ctx, "nativeAutoInit");
  native_accessor_scope.PushLEPUSAtom(autoinit_atom);
  ASSERT_EQ(JS_DefineAutoInitProperty_GC(ctx, native_accessor, autoinit_atom,
                                         InitializeFortyThree, nullptr,
                                         LEPUS_PROP_CONFIGURABLE),
            1);

  JSAtom var_ref_atom = LEPUS_NewAtom(ctx, "nativeVarRef");
  native_accessor_scope.PushLEPUSAtom(var_ref_atom);
  JSVarRef *expected_var_ref = nullptr;
  {
    auto *gc_var_ref = static_cast<JSVarRefGC *>(
        lepus_malloc(ctx, sizeof(JSVarRefGC), ALLOC_TAG_JSVarRef));
    expected_var_ref = reinterpret_cast<JSVarRef *>(gc_var_ref);
    ASSERT_NE(expected_var_ref, nullptr);
    HandleScope var_ref_scope(ctx, expected_var_ref, HANDLE_TYPE_DIR_HEAP_OBJ);
    gc_var_ref->value = LEPUS_NewInt32(ctx, 44);
    js_var_ref_gc_init(gc_var_ref, &gc_var_ref->value);
    JSPropertyGC *var_ref_property =
        add_property_gc(ctx, LEPUS_VALUE_GET_OBJ(native_accessor), var_ref_atom,
                        LEPUS_PROP_C_W_E | LEPUS_PROP_VARREF);
    ASSERT_NE(var_ref_property, nullptr);
    LEPUS_HeapObjStore(ctx, &var_ref_property->u.value,
                       js_property_gc_make_var_ref(expected_var_ref));
  }

  LEPUS_RunGC(ctx->rt);
  LEPUSObject *native_object = LEPUS_VALUE_GET_OBJ(native_accessor);
  JSShapeProperty *accessor_shape_property =
      find_own_property1(native_object, accessor_atom);
  ASSERT_NE(accessor_shape_property, nullptr);
  size_t accessor_index =
      accessor_shape_property - get_shape_prop(native_object->shape);
  JSPropertyGetSet *getset =
      js_property_gc_get_getset(&native_object->gc_prop[accessor_index]);
  ASSERT_NE(getset, nullptr);
  EXPECT_EQ(js_property_gc_get_accessor(getset->getter), getter_object);

  JSShapeProperty *var_ref_shape_property =
      find_own_property1(native_object, var_ref_atom);
  ASSERT_NE(var_ref_shape_property, nullptr);
  size_t var_ref_index =
      var_ref_shape_property - get_shape_prop(native_object->shape);
  EXPECT_EQ(js_property_gc_get_var_ref(&native_object->gc_prop[var_ref_index]),
            expected_var_ref);
  LEPUSValue var_ref_value =
      LEPUS_GetProperty(ctx, native_accessor, var_ref_atom);
  ASSERT_TRUE(LEPUS_IsNumber(var_ref_value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(var_ref_value), 44);

  if (sizeof(LEPUSValue) == 8) {
    LEPUSValue native_value =
        LEPUS_GetProperty(ctx, native_accessor, accessor_atom);
    ASSERT_TRUE(LEPUS_IsNumber(native_value));
    EXPECT_EQ(LEPUS_VALUE_GET_INT(native_value), 42);
  }

  LEPUSValue native_value =
      LEPUS_GetProperty(ctx, native_accessor, autoinit_atom);
  ASSERT_TRUE(LEPUS_IsNumber(native_value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(native_value), 43);

  if (sizeof(LEPUSValue) != 8) {
    return;
  }
#endif

  const char mapped_arguments_source[] =
      "(function(value) { return arguments; })(7)";
  LEPUSValue mapped_arguments = LEPUS_Eval(
      ctx, mapped_arguments_source, sizeof(mapped_arguments_source) - 1,
      "mapped_arguments.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(mapped_arguments));
  HandleScope mapped_arguments_scope(ctx, &mapped_arguments,
                                     HANDLE_TYPE_LEPUS_VALUE);
  LEPUS_RunGC(ctx->rt);
  LEPUSValue mapped_value = LEPUS_GetPropertyUint32(ctx, mapped_arguments, 0);
  ASSERT_TRUE(LEPUS_IsNumber(mapped_value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(mapped_value), 7);

  const char accessor_source[] =
      "(() => {"
      "  let value = 41;"
      "  const object = {};"
      "  Object.defineProperty(object, 'x', {"
      "    get() { return value + 1; },"
      "    set(next) { value = next; },"
      "    configurable: true"
      "  });"
      "  return object;"
      "})()";
  LEPUSValue accessor =
      LEPUS_Eval(ctx, accessor_source, sizeof(accessor_source) - 1,
                 "compact_accessor.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(accessor));
  HandleScope accessor_scope(ctx, &accessor, HANDLE_TYPE_LEPUS_VALUE);

  LEPUSValue value = LEPUS_GetPropertyStr(ctx, accessor, "x");
  ASSERT_TRUE(LEPUS_IsNumber(value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(value), 42);

  LEPUS_RunGC(ctx->rt);
  value = LEPUS_GetPropertyStr(ctx, accessor, "x");
  ASSERT_TRUE(LEPUS_IsNumber(value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(value), 42);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, accessor, "x", LEPUS_NewInt32(ctx, 9)),
            1);
  value = LEPUS_GetPropertyStr(ctx, accessor, "x");
  ASSERT_TRUE(LEPUS_IsNumber(value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(value), 10);

  const char error_source[] =
      "(() => { try { throw new Error('compact'); } catch (error) {"
      "  return error;"
      "} })()";
  LEPUSValue error = LEPUS_Eval(ctx, error_source, sizeof(error_source) - 1,
                                "compact_autoinit.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(error));
  HandleScope error_scope(ctx, &error, HANDLE_TYPE_LEPUS_VALUE);

  LEPUS_RunGC(ctx->rt);
  LEPUSValue stack = LEPUS_GetPropertyStr(ctx, error, "stack");
  EXPECT_FALSE(LEPUS_IsUndefined(stack));
  EXPECT_FALSE(LEPUS_IsException(stack));
}

TEST_F(HeapTest, DeepEqualRejectsNonValueProperties) {
  LEPUSValue accessor_left = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(accessor_left));
  HandleScope scope(ctx, &accessor_left, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue accessor_right = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(accessor_right));
  scope.PushHandle(&accessor_right, HANDLE_TYPE_LEPUS_VALUE);
  JSAtom accessor_atom = LEPUS_NewAtom(ctx, "accessor");
  scope.PushLEPUSAtom(accessor_atom);

  LEPUSValue left_getter =
      LEPUS_NewCFunction(ctx, ReturnFortyTwo, "leftGetter", 0);
  ASSERT_FALSE(LEPUS_IsException(left_getter));
  ASSERT_EQ(LEPUS_DefinePropertyGetSet(
                ctx, accessor_left, accessor_atom, left_getter, LEPUS_UNDEFINED,
                LEPUS_PROP_CONFIGURABLE | LEPUS_PROP_ENUMERABLE),
            1);
  LEPUSValue right_getter =
      LEPUS_NewCFunction(ctx, ReturnFortyTwo, "rightGetter", 0);
  ASSERT_FALSE(LEPUS_IsException(right_getter));
  ASSERT_EQ(
      LEPUS_DefinePropertyGetSet(
          ctx, accessor_right, accessor_atom, right_getter, LEPUS_UNDEFINED,
          LEPUS_PROP_CONFIGURABLE | LEPUS_PROP_ENUMERABLE),
      1);

  LEPUSValue result = LEPUS_DeepEqual(ctx, accessor_left, accessor_right);
  ASSERT_TRUE(LEPUS_IsBool(result));
  EXPECT_FALSE(LEPUS_VALUE_GET_BOOL(result));

  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, accessor_left);
    LEPUS_FreeValue(ctx, accessor_right);
    LEPUS_FreeAtom(ctx, accessor_atom);
    return;
  }

#ifdef ENABLE_COMPATIBLE_MM
  LEPUSValue var_ref_left = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(var_ref_left));
  scope.PushHandle(&var_ref_left, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue var_ref_right = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(var_ref_right));
  scope.PushHandle(&var_ref_right, HANDLE_TYPE_LEPUS_VALUE);
  JSAtom var_ref_atom = LEPUS_NewAtom(ctx, "varRef");
  scope.PushLEPUSAtom(var_ref_atom);

  auto define_var_ref = [&](LEPUSValue owner) {
    JSVarRef *var_ref = static_cast<JSVarRef *>(
        lepus_mallocz(ctx, sizeof(JSVarRef), ALLOC_TAG_JSVarRef));
    ASSERT_NE(var_ref, nullptr);
    HandleScope var_ref_scope(ctx, var_ref, HANDLE_TYPE_DIR_HEAP_OBJ);
    var_ref->is_detached = 1;
    var_ref->value = LEPUS_NewInt32(ctx, 44);
    var_ref->pvalue = &var_ref->value;
    JSPropertyGC *property =
        add_property_gc(ctx, LEPUS_VALUE_GET_OBJ(owner), var_ref_atom,
                        LEPUS_PROP_C_W_E | LEPUS_PROP_VARREF);
    ASSERT_NE(property, nullptr);
    LEPUS_HeapObjStore(ctx, &property->u.value,
                       js_property_gc_make_var_ref(var_ref));
  };
  define_var_ref(var_ref_left);
  define_var_ref(var_ref_right);

  result = LEPUS_DeepEqual(ctx, var_ref_left, var_ref_right);
  ASSERT_TRUE(LEPUS_IsBool(result));
  EXPECT_FALSE(LEPUS_VALUE_GET_BOOL(result));

  LEPUSValue autoinit_left = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(autoinit_left));
  scope.PushHandle(&autoinit_left, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSValue autoinit_right = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(autoinit_right));
  scope.PushHandle(&autoinit_right, HANDLE_TYPE_LEPUS_VALUE);
  JSAtom autoinit_atom = LEPUS_NewAtom(ctx, "autoInit");
  scope.PushLEPUSAtom(autoinit_atom);
  int left_init_calls = 0;
  int right_init_calls = 0;
  ASSERT_EQ(
      JS_DefineAutoInitProperty_GC(
          ctx, autoinit_left, autoinit_atom, CountAutoInitCalls,
          &left_init_calls, LEPUS_PROP_CONFIGURABLE | LEPUS_PROP_ENUMERABLE),
      1);
  ASSERT_EQ(
      JS_DefineAutoInitProperty_GC(
          ctx, autoinit_right, autoinit_atom, CountAutoInitCalls,
          &right_init_calls, LEPUS_PROP_CONFIGURABLE | LEPUS_PROP_ENUMERABLE),
      1);

  result = LEPUS_DeepEqual(ctx, autoinit_left, autoinit_right);
  ASSERT_TRUE(LEPUS_IsBool(result));
  EXPECT_FALSE(LEPUS_VALUE_GET_BOOL(result));
  EXPECT_EQ(left_init_calls, 0);
  EXPECT_EQ(right_init_calls, 0);
#endif
}

TEST_F(HeapTest, DeepEqualResolvesCounterpartThroughAccessors) {
  // Regression for the compact-gc property-layout refactor: the counterpart
  // value on obj2 must be resolved through the normal property path, not read
  // from a raw own slot. A plain data property therefore stays equal to an
  // accessor that yields the same value, identically in RC and GC modes, so
  // DeepEqual results do not depend on how obj2 stores the property.
  LEPUSValue data_obj = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(data_obj));
  HandleScope scope(ctx, &data_obj, HANDLE_TYPE_LEPUS_VALUE);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, data_obj, "x", LEPUS_NewInt32(ctx, 42)),
            1);

  const char accessor_source[] =
      "(() => {"
      "  const o = {};"
      "  Object.defineProperty(o, 'x', {"
      "    get() { return 42; }, enumerable: true, configurable: true"
      "  });"
      "  return o;"
      "})()";
  LEPUSValue accessor_obj =
      LEPUS_Eval(ctx, accessor_source, sizeof(accessor_source) - 1,
                 "deepequal_accessor.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(accessor_obj));
  scope.PushHandle(&accessor_obj, HANDLE_TYPE_LEPUS_VALUE);

  // obj2's accessor yields the same value -> equal.
  LEPUSValue result = LEPUS_DeepEqual(ctx, data_obj, accessor_obj);
  ASSERT_TRUE(LEPUS_IsBool(result));
  EXPECT_TRUE(LEPUS_VALUE_GET_BOOL(result));

  // A different value returned by obj2's accessor -> not equal.
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, data_obj, "x", LEPUS_NewInt32(ctx, 7)),
            1);
  result = LEPUS_DeepEqual(ctx, data_obj, accessor_obj);
  ASSERT_TRUE(LEPUS_IsBool(result));
  EXPECT_FALSE(LEPUS_VALUE_GET_BOOL(result));
  if (!ctx->gc_enable) {
    LEPUS_FreeValue(ctx, data_obj);
    LEPUS_FreeValue(ctx, accessor_obj);
  }
}

TEST_F(HeapTest, ObjectContextCheckHonorsEachObjectLayout) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "compact object allocation is specific to tracing GC";
  }

  LEPUSValue compact_obj = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(compact_obj));
  HandleScope compact_obj_scope(ctx, &compact_obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSObject *compact_p = LEPUS_VALUE_GET_OBJ(compact_obj);
  EXPECT_EQ(LEPUSObjectHasContextFields(ctx->rt, compact_p),
            !CanInlineLEPUSObjectProperties(JS_CLASS_OBJECT));
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, compact_obj, "a", LEPUS_NewInt32(ctx, 1)),
            1);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, compact_obj, "b", LEPUS_NewInt32(ctx, 2)),
            1);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, compact_obj, "c", LEPUS_NewInt32(ctx, 3)),
            1);
  ASSERT_EQ(LEPUS_SetPropertyStr(ctx, compact_obj, "d", LEPUS_NewInt32(ctx, 4)),
            1);

  SetObjectCtxCheckStatus(ctx, true);
  /* Must not interpret the fourth inline property as ctx/tid. */
  CheckObjectCtx(ctx, compact_obj);
  LEPUSValue old_value = LEPUS_GetPropertyStr(ctx, compact_obj, "d");
  ASSERT_TRUE(LEPUS_IsNumber(old_value));
  EXPECT_EQ(LEPUS_VALUE_GET_INT(old_value), 4);

  LEPUSValue obj = LEPUS_NewObject(ctx);
  ASSERT_FALSE(LEPUS_IsException(obj));
  HandleScope obj_scope(ctx, &obj, HANDLE_TYPE_LEPUS_VALUE);
  LEPUSObject *p = LEPUS_VALUE_GET_OBJ(obj);
  EXPECT_EQ(get_obj_size(p), LEPUS_OBJECT_SIZE);
  EXPECT_FALSE(IS_IN_OBJECT_PROP(p, p->gc_prop));
  EXPECT_TRUE(LEPUSObjectHasContextFields(ctx->rt, p));
  EXPECT_EQ(p->ctx, ctx);
  SetObjectCtxCheckStatus(ctx, false);
}

TEST_F(HeapTest, ShrinkingFastArrayReleasesRemovedValues) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "only tracing GC scans fast array slots past the count";
  }

  // The arrays stay reachable. Values moved down by shift and splice are then
  // overwritten, so only a vacated slot could still keep them alive.
  constexpr char setup[] = R"(
    var arrays = [];
    var removed = [];
    var movesKeepOrder = (function() {
      function track(operation) {
        var value = {};
        removed.push({operation: operation, ref: new WeakRef(value)});
        return value;
      }
      var popped = [track("pop")];
      var truncated = [track("length"), track("length")];
      var deleted = [track("delete")];
      var head = {};
      var shiftedTail = track("shift");
      var shifted = [head, shiftedTail];
      var splicedTail = track("splice");
      var spliced = [head, splicedTail];
      arrays.push(popped, truncated, deleted, shifted, spliced);
      popped.pop();
      truncated.length = 0;
      delete deleted[0];
      var ordered = shifted.shift() === head && shifted.length === 1 &&
                    shifted[0] === shiftedTail &&
                    spliced.splice(0, 1)[0] === head && spliced.length === 1 &&
                    spliced[0] === splicedTail;
      shifted[0] = null;
      spliced[0] = null;
      return ordered;
    })();
  )";
  LEPUSValue result =
      LEPUS_Eval(ctx, setup, sizeof(setup) - 1, "shrink_fast_array.js",
                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));

  LEPUS_RunGC(ctx->rt);

  constexpr char check[] = R"(
    removed.filter(function(entry) {
      return entry.ref.deref() !== undefined;
    }).map(function(entry) {
      return entry.operation;
    }).join();
  )";
  result = LEPUS_Eval(ctx, check, sizeof(check) - 1,
                      "shrink_fast_array_check.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(result));
  EXPECT_STREQ("", LEPUS_ToCString(ctx, result));

  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  EXPECT_TRUE(
      LEPUS_ToBool(ctx, LEPUS_GetPropertyStr(ctx, global, "movesKeepOrder")));
}

#ifdef ENABLE_COMPATIBLE_MM
TEST_F(HeapTest, PushObjLEPUSStackFrameSkipsAttachedSyncVarRef) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "concurrent marking visitor is specific to tracing GC";
  }

  constexpr char source[] = R"(
    var syncGen = (function() {
      var captured = { value: 42 };
      function* gen() { yield captured; }
      return gen();
    })();

    var asyncOuter = (function*() {
      var asyncCaptured = { value: 99 };
      function* inner() { yield asyncCaptured; }
      yield inner();
      return asyncCaptured;
    })();
    var asyncInner = asyncOuter.next().value;
  )";
  LEPUSValue eval_res = LEPUS_Eval(ctx, source, sizeof(source) - 1,
                                   "var_ref_visit.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(eval_res));

  LEPUSRuntime *rt = ctx->rt;
  LEPUSValue global = LEPUS_GetGlobalObject(ctx);
  LEPUSValue sync_gen_val = LEPUS_GetPropertyStr(ctx, global, "syncGen");
  LEPUSValue async_inner_val = LEPUS_GetPropertyStr(ctx, global, "asyncInner");
  ASSERT_TRUE(LEPUS_IsObject(sync_gen_val));
  ASSERT_TRUE(LEPUS_IsObject(async_inner_val));
  HandleScope scope(ctx, &sync_gen_val, HANDLE_TYPE_LEPUS_VALUE);
  scope.PushHandle(&async_inner_val, HANDLE_TYPE_LEPUS_VALUE);

  auto *sync_gen = static_cast<JSGeneratorData *>(
      LEPUS_GetOpaque(sync_gen_val, JS_CLASS_GENERATOR));
  ASSERT_NE(sync_gen, nullptr);
  LEPUSObject *sync_func =
      LEPUS_VALUE_GET_OBJ(sync_gen->func_state.frame.cur_func);
  ASSERT_NE(sync_func, nullptr);
  ASSERT_NE(sync_func->u.func.var_refs, nullptr);
  JSVarRefGC *sync_var_ref = js_var_ref_gc(sync_func->u.func.var_refs[0]);
  ASSERT_NE(sync_var_ref, nullptr);
  ASSERT_EQ(get_alloc_tag(sync_var_ref), ALLOC_TAG_JSVarRef);

  auto *async_inner = static_cast<JSGeneratorData *>(
      LEPUS_GetOpaque(async_inner_val, JS_CLASS_GENERATOR));
  ASSERT_NE(async_inner, nullptr);
  LEPUSObject *async_func =
      LEPUS_VALUE_GET_OBJ(async_inner->func_state.frame.cur_func);
  ASSERT_NE(async_func, nullptr);
  ASSERT_NE(async_func->u.func.var_refs, nullptr);
  JSVarRefGC *async_var_ref = js_var_ref_gc(async_func->u.func.var_refs[0]);
  ASSERT_NE(async_var_ref, nullptr);
  ASSERT_EQ(get_alloc_tag(async_var_ref), ALLOC_TAG_JSAsyncVarRef);
  ASSERT_NE(Acquire_LoadJSVarRefGCPValue(async_var_ref), &async_var_ref->value);
  LEPUSValue async_captured = *Acquire_LoadJSVarRefGCPValue(async_var_ref);
  ASSERT_TRUE(LEPUS_IsObject(async_captured));
  address_t async_captured_hdr =
      reinterpret_cast<address_t>(LEPUS_VALUE_GET_OBJ(async_captured)) -
      ROS_GC::kHeaderSize;

  rt->collector_->EnureConcurrentIsCompleted();
  LEPUS_RunGC(rt);
  rt->collector_->SetForbidGC();
  rt->collector_->ResetBitmap();

  GCWorkStack work_stack(rt->ros_->GetPageGroups().GetPageList(), 0);
  work_stack.SetRuntime(rt);
  work_stack.InitNode();

  // Simulate the concurrent-marking race where an attached sync JSVarRefGC
  // still points at a mutator C stack slot now holding a non-GC pointer.
  uintptr_t reused_stack_slot = reinterpret_cast<uintptr_t>(rt->ptr_handles);
  LEPUSValue *orig_pvalue = Acquire_LoadJSVarRefGCPValue(sync_var_ref);
  Release_StoreJSVarRefGCPValue(
      sync_var_ref, reinterpret_cast<LEPUSValue *>(&reused_stack_slot));

  Visitor::VisitJSGeneratorData(sync_gen, work_stack);
  Release_StoreJSVarRefGCPValue(sync_var_ref, orig_pvalue);

  // Attached async var_refs live on the GC heap and must still be traced.
  EXPECT_FALSE(rt->ros_->IsObjectMarked(async_captured_hdr));
  Visitor::VisitJSGeneratorData(async_inner, work_stack);
  EXPECT_TRUE(rt->ros_->IsObjectMarked(async_captured_hdr));

  // DeinitNode() requires an empty stack.
  while (auto *node = work_stack.PopOutNode()) work_stack.FinishNode(node);
  work_stack.DeinitNode();
  rt->collector_->ResetBitmap();
  rt->ros_->GetPageGroups().ResetPageListIfNeeded();
  rt->collector_->ResetForbidGC();

  constexpr char verify[] =
      "syncGen.next().value.value === 42 && "
      "asyncInner.next().value.value === 99";
  LEPUSValue ok = LEPUS_Eval(ctx, verify, sizeof(verify) - 1,
                             "var_ref_verify.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ok));
  EXPECT_TRUE(LEPUS_ToBool(ctx, ok));
}

TEST_F(HeapTest, ConcurrentMarkGeneratorSyncAndAsyncVarRefs) {
  if (!ctx->gc_enable) {
    GTEST_SKIP() << "concurrent marking is specific to tracing GC";
  }

  constexpr char setup[] = R"(
    var savedSyncGens = [];
    var savedAsyncPairs = [];
    function makeSyncGen(i) {
      var localObj = { id: i };
      var siblingObj = { id: i + 1000 };
      var thirdObj = { id: i + 2000 };
      function* gen() {
        var r = localObj.id + siblingObj.id + thirdObj.id;
        yield r;
        localObj = { id: i + 3000 };
        return localObj.id;
      }
      var g = gen();
      return g;
    }
    function* makeAsyncOuter(i) {
      var asyncObj = { id: i + 5000 };
      function* inner() {
        yield asyncObj.id;
        asyncObj = { id: i + 6000 };
        return asyncObj.id;
      }
      yield inner();
      return asyncObj.id;
    }
  )";
  LEPUSValue setup_res =
      LEPUS_Eval(ctx, setup, sizeof(setup) - 1, "conmark_gen_setup.js",
                 LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(setup_res));

  LEPUSRuntime *rt = ctx->rt;
  for (int round = 0; round < 6; ++round) {
    rt->ros_->GetGCTracer()->SetGCTaskType(ROS_GC::GCTaskType::kDoConMark);
    rt->collector_->RunFullCollection();
    ASSERT_TRUE(rt->ros_->GetConcurrentMarkState());

    constexpr char step[] = R"(
      for (var i = 0; i < 64; ++i) {
        var g = makeSyncGen(i);
        if (i % 8 === 0) savedSyncGens.push(g);
        var outer = makeAsyncOuter(i);
        var inner = outer.next().value;
        if (i % 16 === 0) savedAsyncPairs.push([outer, inner, i]);
      }
    )";
    LEPUSValue step_res =
        LEPUS_Eval(ctx, step, sizeof(step) - 1, "conmark_gen_step.js",
                   LEPUS_EVAL_TYPE_GLOBAL);
    ASSERT_FALSE(LEPUS_IsException(step_res));

    // Reuse C stack slots with HandleScopes while concurrent mark runs.
    {
      HandleScope s1(ctx);
      HandleScope s2(ctx);
      HandleScope s3(ctx);
      LEPUSValue tmp = LEPUS_NewObject(ctx);
      s3.PushHandle(&tmp, HANDLE_TYPE_LEPUS_VALUE);
    }

    rt->collector_->EnureConcurrentIsCompleted();
    ASSERT_FALSE(rt->ros_->GetConcurrentMarkState());
    ASSERT_FALSE(rt->ros_->GetConcurrentSweepState());
  }

  constexpr char verify[] = R"(
    (function() {
      for (var k = 0; k < savedSyncGens.length; ++k) {
        var idx = (k % 8) * 8;
        var g = savedSyncGens[k];
        if (g.next().value !== idx + (idx + 1000) + (idx + 2000)) return false;
        if (g.next().value !== idx + 3000) return false;
      }
      for (var k = 0; k < savedAsyncPairs.length; ++k) {
        var outer = savedAsyncPairs[k][0];
        var inner = savedAsyncPairs[k][1];
        var idx = savedAsyncPairs[k][2];
        if (inner.next().value !== idx + 5000) return false;
        if (inner.next().value !== idx + 6000) return false;
        if (outer.next().value !== idx + 6000) return false;
      }
      return true;
    })();
  )";
  LEPUSValue ok = LEPUS_Eval(ctx, verify, sizeof(verify) - 1,
                             "conmark_gen_verify.js", LEPUS_EVAL_TYPE_GLOBAL);
  ASSERT_FALSE(LEPUS_IsException(ok));
  EXPECT_TRUE(LEPUS_ToBool(ctx, ok));
}
#endif
}  // namespace heap_test
