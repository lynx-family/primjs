// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#include "common/wasm_c_api_dispatch.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/wasm_log.h"
#include "common/wasm_store_owner.h"
#include "common/wasm_type.h"
#include "common/wasm_utils.h"
#if __has_include("quickjs/include/primjs_monitor.h")
#include "quickjs/include/primjs_monitor.h"
#define PRIMJS_HAS_MONITOR_HEADER 1
#endif

namespace primjs {

WASM_MINSIZE bool WasmSignature::EnsureSlow(const wasm_func_t* func) {
  if (!func) return false;
  wasm_functype_t* type = wasm_func_type(func);
  if (!type) return false;
  const wasm_valtype_vec_t* params = wasm_functype_params(type);
  const wasm_valtype_vec_t* results = wasm_functype_results(type);
  if (!params || !results || params->size > UINT16_MAX ||
      results->size > UINT16_MAX) {
    wasm_functype_delete(type);
    return false;
  }
  const size_t total = params->size + results->size;
  wasm_valkind_t* dst = inline_kinds_;
  if (total > kInlineCap) {
    dst = static_cast<wasm_valkind_t*>(std::malloc(total));
    if (!dst) {
      wasm_functype_delete(type);
      return false;
    }
    std::free(heap_kinds_);
    heap_kinds_ = dst;
  }
  param_count_ = static_cast<uint16_t>(params->size);
  result_count_ = static_cast<uint16_t>(results->size);
  bool any_ref_param = false;
  bool any_ref_result = false;
  for (size_t i = 0; i < params->size; ++i) {
    const wasm_valkind_t pk = wasm_valtype_kind(params->data[i]);
    dst[i] = pk;
    any_ref_param |= wasm_valkind_is_ref(pk);
  }
  for (size_t i = 0; i < results->size; ++i) {
    const wasm_valkind_t rk = wasm_valtype_kind(results->data[i]);
    dst[params->size + i] = rk;
    any_ref_result |= wasm_valkind_is_ref(rk);
  }
  has_ref_param_ = any_ref_param;
  has_ref_result_ = any_ref_result;
  wasm_functype_delete(type);
  ready_ = true;
  return true;
}

WASM_MINSIZE bool WasmSignature::Matches(
    const wasm_functype_t* expected) const {
  if (!expected || !ready_) return false;
  const wasm_valtype_vec_t* params = wasm_functype_params(expected);
  const wasm_valtype_vec_t* results = wasm_functype_results(expected);
  if (!params || !results || params->size != param_count_ ||
      results->size != result_count_) {
    return false;
  }
  const wasm_valkind_t* p = param_kinds();
  const wasm_valkind_t* r = result_kinds();
  for (size_t i = 0; i < param_count_; ++i) {
    if (wasm_valtype_kind(params->data[i]) != p[i]) return false;
  }
  for (size_t i = 0; i < result_count_; ++i) {
    if (wasm_valtype_kind(results->data[i]) != r[i]) return false;
  }
  return true;
}

namespace wasm {

#if defined(PRIMJS_WASM_DYNAMIC_C_API)
WasmCApiTable g_wasm_c_api = {};

namespace {
constexpr char kWasmCApiSymbolSuffixes[] =
#define PRIMJS_ENCODE_SUFFIX(unused, suffix) #suffix "\0"
    PRIMJS_WASM_C_API_SUFFIX_LIST(PRIMJS_ENCODE_SUFFIX, 0)
#undef PRIMJS_ENCODE_SUFFIX
    ;
}  // namespace

WASM_MINSIZE bool BindWasmCApiFromLibrary(void* library_handle,
                                          WasmCApiSymbolResolver resolve_symbol,
                                          const char** missing_symbol) {
  static char s_missing_name[64];
  if (missing_symbol) *missing_symbol = nullptr;
  if (!library_handle || !resolve_symbol) return false;
  void* slots[kWasmCApiSymbolCount] = {};
  const char* cursor = kWasmCApiSymbolSuffixes;
  char full_name[64] = {'w', 'a', 's', 'm', '_'};
  for (size_t i = 0; i < kWasmCApiSymbolCount; ++i) {
    const size_t suffix_len = std::strlen(cursor);
    std::memcpy(full_name + 5, cursor, suffix_len + 1);
    void* symbol = resolve_symbol(library_handle, full_name);
    if (symbol == nullptr) {
      if (missing_symbol) {
        std::memcpy(s_missing_name, full_name, suffix_len + 6);
        *missing_symbol = s_missing_name;
      }
      return false;
    }
    slots[i] = symbol;
    cursor += suffix_len + 1;
  }
  static_assert(sizeof(slots) == sizeof(g_wasm_c_api), "C API table size");
  std::memcpy(&g_wasm_c_api, slots, sizeof(g_wasm_c_api));
  return true;
}

WASM_MINSIZE bool BindWasmCApiFromTable(const void* const* symbol_table,
                                        size_t symbol_count) {
  if (!symbol_table || symbol_count != kWasmCApiSymbolCount) {
    return false;
  }
  for (size_t i = 0; i < kWasmCApiSymbolCount; ++i) {
    if (symbol_table[i] == nullptr) {
      return false;
    }
  }
  std::memcpy(&g_wasm_c_api, symbol_table, sizeof(g_wasm_c_api));
  return true;
}

bool IsWasmCApiBound() { return g_wasm_c_api.fn_wasm_engine_new != nullptr; }

void ResetWasmCApiForTesting() {
  std::memset(&g_wasm_c_api, 0, sizeof(g_wasm_c_api));
}
#endif  // defined(PRIMJS_WASM_DYNAMIC_C_API)

namespace {
inline int DecodeBase64Sextet(uint8_t c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
}  // namespace

WASM_MINSIZE_HOT bool DecodeBase64(const uint8_t* src, size_t len,
                                   uint8_t** out_data, size_t* out_len) {
  if (len == 0) {
    auto* empty = static_cast<uint8_t*>(std::malloc(1));
    if (!empty) return false;
    *out_data = empty;
    *out_len = 0;
    return true;
  }
  if (len < 4 || (len & 3u) != 0) return false;
  size_t pad = 0;
  if (src[len - 1] == '=') {
    pad = 1;
    if (src[len - 2] == '=') pad = 2;
  }
  const size_t decoded_len = (len >> 2) * 3 - pad;
  auto* dst = static_cast<uint8_t*>(std::malloc(decoded_len ? decoded_len : 1));
  if (!dst) return false;

  const size_t quads = len >> 2;
  size_t out_idx = 0;
  for (size_t q = 0; q < quads; ++q) {
    const uint8_t* p = src + (q << 2);
    const bool tail = (q + 1 == quads && pad != 0);
    const int a = DecodeBase64Sextet(p[0]);
    const int b = DecodeBase64Sextet(p[1]);
    const int c = (tail && pad == 2) ? 0 : DecodeBase64Sextet(p[2]);
    const int d = tail ? 0 : DecodeBase64Sextet(p[3]);
    if (wasm_unlikely((a | b | c | d) < 0)) {
      std::free(dst);
      return false;
    }
    const uint32_t v =
        (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
        (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
    dst[out_idx++] = static_cast<uint8_t>(v >> 16);
    if (tail && pad == 2) break;
    dst[out_idx++] = static_cast<uint8_t>(v >> 8);
    if (tail) break;
    dst[out_idx++] = static_cast<uint8_t>(v);
  }
  *out_data = dst;
  *out_len = out_idx;
  return true;
}

WasmStoreOwner::WasmStoreOwner() {
  pthread_mutex_init(&tracked_mutex_, nullptr);
  pthread_cond_init(&tracked_cv_, nullptr);
  head_.prev = &head_;
  head_.next = &head_;
#if defined(QJS_UNITTEST)
  creator_tid_ = pthread_self();
#endif
}

WasmStoreOwner::~WasmStoreOwner() {
  ReleaseStore();
  pthread_cond_destroy(&tracked_cv_);
  pthread_mutex_destroy(&tracked_mutex_);
}

WASM_MINSIZE WasmStoreOwner* WasmStoreOwner::Create() {
  auto* owner = new WasmStoreOwner();
  if (!owner->Init()) {
    delete owner;
    return nullptr;
  }
#if defined(PRIMJS_HAS_MONITOR_HEADER) && \
    (defined(JS_ENGINE_QJS) || defined(JS_ENGINE_JSC))
  MonitorEvent(MODULE_WASM, DEFAULT_BIZ_NAME, "PrismRuntime", "true");
#endif
  return owner;
}

WASM_MINSIZE bool WasmStoreOwner::Init() {
#if defined(QJS_UNITTEST)
  if (wasm_unlikely(fail_store_init_for_testing_)) return false;
#endif
#if defined(PRIMJS_WASM_DYNAMIC_C_API)
  if (wasm_unlikely(!IsWasmCApiBound())) return false;
#endif
  engine_ = wasm_engine_new();
  if (wasm_unlikely(!engine_)) return false;
  store_ = wasm_store_new(engine_);
  if (wasm_unlikely(!store_)) {
    wasm_engine_delete(engine_);
    engine_ = nullptr;
    return false;
  }
  return true;
}

WASM_MINSIZE void WasmStoreOwner::ReleaseStore() {
  // Every queued WasmBufferKeep holds a WasmStoreOwner::Retain reference, so
  // ref_count_ cannot reach zero while deferred_keeps_ is non-empty.
  WASM_DCHECK(deferred_keeps_.load(std::memory_order_acquire) == nullptr);
  if (store_) {
    wasm_store_delete(store_);
    store_ = nullptr;
  }
  if (engine_) {
    wasm_engine_delete(engine_);
    engine_ = nullptr;
  }
}

WASM_MINSIZE void WasmStoreOwner::LinkHandle(
    WasmTrackedHandle* handle, void* owner_object,
    WasmTrackedHandle::DetachCallback detach_fn, bool priority_buffer_phase) {
  if (wasm_unlikely(!handle || !detach_fn)) return;
  pthread_mutex_lock(&tracked_mutex_);
  handle->owner_object = owner_object;
  handle->detach_fn = detach_fn;
  handle->priority_buffer_phase = priority_buffer_phase;
  handle->prev = head_.prev;
  handle->next = &head_;
  head_.prev->next = handle;
  head_.prev = handle;
  pthread_mutex_unlock(&tracked_mutex_);
}

WASM_MINSIZE bool WasmStoreOwner::UnlinkHandle(WasmTrackedHandle* handle) {
  if (wasm_unlikely(!handle)) return false;
  const pthread_t self_tid = pthread_self();
  pthread_mutex_lock(&tracked_mutex_);
  bool waited = false;
  while (detaching_ == handle && detaching_active_ &&
         !pthread_equal(detaching_tid_, self_tid)) {
    waited = true;
    pthread_cond_wait(&tracked_cv_, &tracked_mutex_);
  }
  if (waited || !handle->prev) {
    pthread_mutex_unlock(&tracked_mutex_);
    return false;
  }
  handle->prev->next = handle->next;
  handle->next->prev = handle->prev;
  handle->prev = nullptr;
  handle->next = nullptr;
  pthread_mutex_unlock(&tracked_mutex_);
  return true;
}

WASM_MINSIZE WasmTrackedHandle* WasmStoreOwner::PopOneHandleForDetach(
    bool priority_buffer_phase, pthread_t tid) {
  pthread_mutex_lock(&tracked_mutex_);
  for (WasmTrackedHandle* cur = head_.next; cur != &head_; cur = cur->next) {
    if (cur->priority_buffer_phase == priority_buffer_phase) {
      cur->prev->next = cur->next;
      cur->next->prev = cur->prev;
      cur->prev = nullptr;
      cur->next = nullptr;
      detaching_ = cur;
      detaching_tid_ = tid;
      detaching_active_ = true;
      pthread_mutex_unlock(&tracked_mutex_);
      return cur;
    }
  }
  pthread_mutex_unlock(&tracked_mutex_);
  return nullptr;
}

WASM_MINSIZE void WasmStoreOwner::FinishHandleDetach() {
  pthread_mutex_lock(&tracked_mutex_);
  detaching_ = nullptr;
  detaching_active_ = false;
  pthread_mutex_unlock(&tracked_mutex_);
  pthread_cond_broadcast(&tracked_cv_);
}

WASM_MINSIZE void WasmStoreOwner::DrainMatchingHandles(
    void* exit_ctx, bool priority_buffer_phase) {
  const pthread_t tid = pthread_self();
  while (WasmTrackedHandle* handle =
             PopOneHandleForDetach(priority_buffer_phase, tid)) {
    handle->detach_fn(handle, exit_ctx);
    FinishHandleDetach();
  }
}

WASM_MINSIZE void WasmStoreOwner::DrainHandlesOnExit(void* exit_ctx) {
  DrainMatchingHandles(exit_ctx, true);
  DrainMatchingHandles(exit_ctx, false);
  DrainDeferredKeepsOnJSThread();
}

void WasmStoreOwner::PushDeferredKeep(WasmBufferKeep* keep) {
  WasmBufferKeep* head = deferred_keeps_.load(std::memory_order_relaxed);
  do {
    keep->next_deferred = head;
  } while (!deferred_keeps_.compare_exchange_weak(
      head, keep, std::memory_order_seq_cst, std::memory_order_relaxed));
}

WASM_MINSIZE void WasmStoreOwner::DrainDeferredList(WasmBufferKeep* list,
                                                    bool check_js_thread) {
#if defined(QJS_UNITTEST)
  if (check_js_thread && !pthread_equal(pthread_self(), creator_tid_)) {
    off_thread_live_drains_for_testing_.fetch_add(1, std::memory_order_relaxed);
  }
#else
  (void)check_js_thread;
#endif
  while (list) {
    WasmBufferKeep* next = list->next_deferred;
    list->next_deferred = nullptr;
    WasmStoreOwner* keep_owner = list->owner;
    list->owner = nullptr;
    if (list->memory) {
      wasm_memory_delete(list->memory);
      list->memory = nullptr;
    }
    delete list;
    WasmStoreOwner::Release(keep_owner);
    list = next;
  }
}

void WasmStoreOwner::DrainDeferredKeepsOnJSThread() {
  if (executor_gate_.load(std::memory_order_acquire) != kGateJSOwned) {
    return;
  }
  while (WasmBufferKeep* list =
             deferred_keeps_.exchange(nullptr, std::memory_order_seq_cst)) {
    DrainDeferredList(list, true);
  }
}

WASM_MINSIZE void WasmStoreOwner::DrainDeferredAsOrphanCombiner() {
  for (;;) {
    uint8_t expected = kGateOrphaned;
    if (!executor_gate_.compare_exchange_strong(expected, kGateOrphanDraining,
                                                std::memory_order_seq_cst,
                                                std::memory_order_seq_cst)) {
      return;
    }
    while (WasmBufferKeep* list =
               deferred_keeps_.exchange(nullptr, std::memory_order_seq_cst)) {
      DrainDeferredList(list, false);
    }
    executor_gate_.store(kGateOrphaned, std::memory_order_seq_cst);
    if (deferred_keeps_.load(std::memory_order_seq_cst) == nullptr) {
      return;
    }
  }
}

void WasmStoreOwner::OrphanJSThread() {
  if (executor_gate_.load(std::memory_order_acquire) != kGateJSOwned) {
    return;
  }
  DrainDeferredKeepsOnJSThread();
  executor_gate_.store(kGateOrphaned, std::memory_order_seq_cst);
  if (deferred_keeps_.load(std::memory_order_seq_cst) != nullptr) {
    DrainDeferredAsOrphanCombiner();
  }
}

void WasmStoreOwner::EnterJSCall() { ++js_call_depth_; }

void WasmStoreOwner::LeaveJSCall() {
  WASM_DCHECK(js_call_depth_ > 0);
  if (--js_call_depth_ == 0 && js_detach_pending_) {
    OrphanJSThread();
  }
}

WASM_MINSIZE void WasmStoreOwner::DetachJSThread() {
  js_detach_pending_ = true;
  if (js_call_depth_ == 0) {
    OrphanJSThread();
  } else {
    DrainDeferredKeepsOnJSThread();
  }
}

#if defined(QJS_UNITTEST)
size_t WasmStoreOwner::PendingDeferredKeepsForTesting() const {
  size_t n = 0;
  for (WasmBufferKeep* cur = deferred_keeps_.load(std::memory_order_acquire);
       cur != nullptr; cur = cur->next_deferred) {
    ++n;
  }
  return n;
}
#endif

WASM_MINSIZE bool WasmStoreOwner::TryRetain(WasmStoreOwner* owner) {
  if (wasm_unlikely(!owner)) return false;
  int cur = owner->ref_count_.load(std::memory_order_acquire);
  while (cur > 0) {
    if (owner->ref_count_.compare_exchange_weak(cur, cur + 1,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
      return true;
    }
  }
  return false;
}

WASM_MINSIZE_HOT void WasmStoreOwner::Release(WasmStoreOwner*& owner) {
  auto* target = owner;
  owner = nullptr;
  if (wasm_unlikely(!target)) return;
  WASM_DCHECK(target->ref_count_.load(std::memory_order_acquire) > 0);
  const int remaining =
      target->ref_count_.fetch_sub(1, std::memory_order_seq_cst) - 1;
  if (wasm_unlikely(remaining == 0)) {
    MaybeFinishRelease(target);
  }
}

WASM_MINSIZE void WasmStoreOwner::RequestRelease(WasmStoreOwner* owner) {
  if (wasm_unlikely(!owner)) return;
  owner->release_requested_.store(true, std::memory_order_seq_cst);
  if (owner->ref_count_.load(std::memory_order_seq_cst) == 0) {
    MaybeFinishRelease(owner);
  }
}

WASM_MINSIZE void WasmStoreOwner::RequestReleaseAndConsumeRef(
    WasmStoreOwner*& owner) {
  auto* target = owner;
  owner = nullptr;
  if (wasm_unlikely(!target)) return;
  target->release_requested_.store(true, std::memory_order_seq_cst);
  Release(target);
}

WASM_MINSIZE void WasmStoreOwner::MaybeFinishRelease(WasmStoreOwner* owner) {
  if (!owner || !owner->release_requested_.load(std::memory_order_seq_cst) ||
      owner->ref_count_.load(std::memory_order_seq_cst) != 0) {
    return;
  }
  if (owner->release_claimed_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (BeforeDeleteCallback cb = owner->before_delete_cb_.exchange(
          nullptr, std::memory_order_acq_rel)) {
    cb(owner);
  }
  if (auto* count = owner->release_count_for_testing_) {
    count->fetch_add(1, std::memory_order_acq_rel);
  }
  owner->ReleaseStore();
  delete owner;
}

WASM_MINSIZE WasmBufferKeep* WasmBufferKeep::Create(
    WasmStoreOwner* store_owner, wasm_memory_t* source_memory,
    WasmTrackedHandle::DetachCallback exit_detach) {
  if (!store_owner || !source_memory) return nullptr;
  wasm_memory_t* copy = wasm_memory_copy(source_memory);
  if (!copy) return nullptr;
  WasmStoreOwner::Retain(store_owner);
  auto* keep = new WasmBufferKeep();
  keep->owner = store_owner;
  keep->memory = copy;
  if (exit_detach) {
    store_owner->LinkHandle(&keep->tracked, keep, exit_detach, true);
  }
  return keep;
}

WASM_MINSIZE bool WasmBufferKeep::DropOnce() {
  if (dropped.exchange(true, std::memory_order_acq_rel)) {
    return false;
  }
  const bool unlinked = owner && owner->UnlinkHandle(&tracked);
  if (memory) {
    wasm_memory_delete(memory);
    memory = nullptr;
  }
  if (owner) {
    WasmStoreOwner::Release(owner);
  }
  return unlinked;
}

WASM_MINSIZE void WasmBufferKeep::DeferDrop(WasmBufferKeep* keep) {
  if (!keep) return;
  if (keep->dropped.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  WasmStoreOwner* owner = keep->owner;
  if (!owner) {
    if (keep->memory) {
      wasm_memory_delete(keep->memory);
      keep->memory = nullptr;
    }
    delete keep;
    return;
  }
  WasmStoreOwner::Retain(owner);
  owner->PushDeferredKeep(keep);
  owner->DrainDeferredAsOrphanCombiner();
  WasmStoreOwner::Release(owner);
}

void WasmLogPrint(int level, const char* format, ...) {
  char buf[256];
  va_list args;
  va_start(args, format);
  std::vsnprintf(buf, sizeof(buf), format, args);
  va_end(args);

#if defined(OS_ANDROID)
  int prio = ANDROID_LOG_INFO;
  const char* tag = "WasmInfo";
  if (level <= LOG_LEVEL_ERROR) {
    prio = ANDROID_LOG_ERROR;
    tag = "WasmError";
  } else if (level == LOG_LEVEL_DEBUG || level == LOG_LEVEL_VERBOSE) {
    prio = ANDROID_LOG_DEBUG;
    tag = "WasmDebug";
  }
  __android_log_write(prio, tag, buf);
#elif defined(OS_IOS) || defined(OS_HARMONY)
  if (level <= LOG_LEVEL_ERROR) {
    LOGE(buf);
  } else if (level == LOG_LEVEL_INFO) {
    LOGI(buf);
  } else {
    LOGV(buf);
  }
#else
  if (level <= LOG_LEVEL_ERROR) {
    std::fprintf(stderr, "[WasmError] %s\n", buf);
  }
#endif
}

}  // namespace wasm
}  // namespace primjs
