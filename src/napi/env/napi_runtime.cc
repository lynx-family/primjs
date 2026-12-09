/**
 * Copyright (c) 2017 Node.js API collaborators. All Rights Reserved.
 *
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file in the root of the source tree.
 */

// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.
#include "napi_runtime.h"

#if defined(OS_WIN)
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "napi.h"
#include "napi/common/napi_state.h"

#ifdef ENABLE_CODECACHE
#include "napi/common/code_cache.h"
#endif  // ENABLE_CODECACHE
#ifdef USE_PRIMJS_NAPI
#include "primjs_napi_defines.h"
#endif
namespace {
class WorkerThread {
 public:
  using Task = std::function<void()>;

  WorkerThread(napi_worker_lifecycle_callback on_worker_start,
               napi_worker_lifecycle_callback on_worker_stop,
               napi_worker_task_handler task_handler, void* worker_ctx,
               size_t stack_size)
      : stopped_(false),
        on_worker_start_(on_worker_start),
        on_worker_stop_(on_worker_stop),
        task_handler_(task_handler),
        worker_ctx_(worker_ctx) {
#if defined(OS_WIN)
    assert(stack_size <= std::numeric_limits<unsigned>::max());
    thread_ = _beginthreadex(
        nullptr, static_cast<unsigned>(stack_size),
        [](void* data) -> unsigned {
          static_cast<WorkerThread*>(data)->Run();
          return 0;
        },
        this, 0, nullptr);
    assert(thread_ != 0);
#else
    thread_ = (pthread_t)((unsigned long long)0);
    pthread_attr_t thread_attr;
    pthread_attr_init(&thread_attr);

    if (stack_size) {
      pthread_attr_setstacksize(&thread_attr, stack_size);
    }

    int ret = pthread_create(
        &thread_, &thread_attr,
        [](void* data) -> void* {
#if defined(OS_IOS)
          int ret = pthread_setname_np("napi_js_worker");
          (void)ret;
#endif
          static_cast<WorkerThread*>(data)->Run();
          return nullptr;
        },
        this);
    (void)ret;
    assert(ret == 0);
#if defined(ANDROID) || defined(__ANDROID__)
    ret = pthread_setname_np(thread_, "napi_js_worker");
    (void)ret;
#endif
    pthread_attr_destroy(&thread_attr);
#endif
  }

  ~WorkerThread() { Stop(); }

  void Stop() {
#if defined(OS_WIN)
    if (thread_ != 0) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        cond_.notify_one();
      }
      HANDLE thread_handle = reinterpret_cast<HANDLE>(thread_);
      DWORD result = WaitForSingleObject(thread_handle, INFINITE);
      (void)result;
      assert(result == WAIT_OBJECT_0);
      CloseHandle(thread_handle);
      thread_ = 0;
    }
#else
    if ((pthread_t)((unsigned long long)0) != thread_) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        cond_.notify_one();
      }
      ::pthread_join(thread_, nullptr);
      thread_ = (pthread_t)((unsigned long long)0);
    }
#endif
  }

  void PostTask(Task task) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool empty = queue_.empty();
    queue_.push(std::move(task));
    if (empty) {
      cond_.notify_one();
    }
  }

 private:
  void Run() {
    if (on_worker_start_) {
      on_worker_start_(worker_ctx_);
    }
    while (true) {
      Task task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cond_.wait(lock, [this] { return !queue_.empty() || stopped_; });
        if (stopped_) {
          break;
        }
        task = std::move(queue_.front());
        queue_.pop();
      }
      if (task_handler_) {
        task_handler_([](void* task) { (*reinterpret_cast<Task*>(task))(); },
                      &task, worker_ctx_);
      } else {
        task();
      }
    }
    if (on_worker_stop_) {
      on_worker_stop_(worker_ctx_);
    }
  }

#if defined(OS_WIN)
  uintptr_t thread_{0};
#else
  pthread_t thread_;
#endif
  std::mutex mutex_;
  std::condition_variable cond_;
  std::queue<Task> queue_;
  bool stopped_;

  napi_worker_lifecycle_callback on_worker_start_;
  napi_worker_lifecycle_callback on_worker_stop_;
  napi_worker_task_handler task_handler_;
  void* worker_ctx_;
};

class AutoCloseable {
 public:
  explicit AutoCloseable(napi_runtime rt);

  virtual ~AutoCloseable();

  virtual void onBeforeClose() {}

  virtual void onClose() { delete this; }

 protected:
  napi_runtime rt_;
};
}  // namespace

struct napi_runtime_configuration__ {
  napi_foreground_handler task_handler{};
  void* task_ctx{};

  napi_uncaught_exception_handler uncaught_handler{};
  void* uncaught_ctx{};

  napi_worker_lifecycle_callback on_worker_start{};
  napi_worker_lifecycle_callback on_worker_stop{};
  napi_worker_task_handler worker_task_handler{};
  void* worker_ctx{};

  size_t worker_stack_size = 0;  //
};

struct napi_runtime__ {
  napi_runtime__(napi_env env, napi_runtime_configuration conf)
      : env_(env), conf_(*conf) {}

  ~napi_runtime__() {
    closing_ = true;
    // Wake TSFN producers before joining workers that may be blocked on them.
    for (AutoCloseable* closeable : closeables_) closeable->onBeforeClose();
    if (worker_) {
      // must stop worker first to prevent data racing
      worker_->Stop();
    }

    while (!closeables_.empty()) {
      auto it = closeables_.begin();
      AutoCloseable* p = *it;
      p->onClose();
    }
  }

  napi_env Env() { return env_; }

  void RegisterCloseable(AutoCloseable* closeable) {
    closeables_.insert(closeable);
  }

  void RemoveCloseable(AutoCloseable* closeable) {
    closeables_.erase(closeable);
  }

  template <typename Cb>
  void CallIntoModule(Cb cb) {
    Napi::Env env(env_);
    Napi::HandleScope hscope(env_);
    Napi::ContextScope cscope(env_);
    Napi::ErrorScope escope(env_);
    cb(env);
  }

  void ReportUncaught(napi_value exc) {
    if (conf_.uncaught_handler) {
      conf_.uncaught_handler(env_, exc, conf_.uncaught_ctx);
    }
  }

  napi_status ReportFatalException(napi_value exc) {
    // Teardown callbacks cannot dispatch new JavaScript exceptions. Keep this
    // check separate from the legacy ErrorScope reporting path.
    if (closing_) {
      return napi_set_last_error(env_, napi_generic_failure);
    }
    bool pending = false;
    napi_status status = env_->napi_is_exception_pending(env_, &pending);
    if (status != napi_ok) {
      return status;
    }
    if (pending) {
      return napi_set_last_error(env_, napi_pending_exception);
    }
    if (exc == nullptr) {
      return napi_set_last_error(env_, napi_invalid_arg);
    }
    if (!conf_.uncaught_handler || reporting_fatal_exception_) {
      // The embedding owns termination policy. Do not silently drop an
      // explicit report or recursively invoke a failing handler.
      return napi_set_last_error(env_, napi_generic_failure);
    }

    struct DispatchGuard {
      explicit DispatchGuard(bool& active) : active_(active) { active_ = true; }
      ~DispatchGuard() { active_ = false; }
      bool& active_;
    } guard(reporting_fatal_exception_);

    status = [&]() {
      Napi::HandleScope hscope(env_);
      Napi::ContextScope cscope(env_);

      // Some backends have stub handle scopes and references only support
      // objects. Root a private holder so all exception values, including
      // strings and symbols, survive JavaScript execution and GC in the
      // handler.
      napi_value holder;
      napi_status result = env_->napi_create_object(env_, &holder);
      if (result != napi_ok) {
        return result;
      }
      napi_property_descriptor property = {"exception",  nullptr, nullptr,
                                           nullptr,      nullptr, exc,
                                           napi_default, nullptr};
      result = env_->napi_define_properties(env_, holder, 1, &property);
      if (result != napi_ok) {
        return result;
      }
      napi_ref root;
      result = env_->napi_create_reference(env_, holder, 1, &root);
      if (result != napi_ok) {
        return result;
      }

      auto handler = conf_.uncaught_handler;
      void* data = conf_.uncaught_ctx;
      // No ErrorScope here: the supplied error is reported immediately and is
      // never made pending. A new exception from the handler stays pending.
      handler(env_, exc, data);
      result = env_->napi_delete_reference(env_, root);
      if (result != napi_ok) {
        return result;
      }
      return env_->napi_is_exception_pending(env_, &pending);
    }();

    if (status == napi_ok && pending) {
      status = napi_pending_exception;
    }
    return status == napi_ok ? napi_clear_last_error(env_)
                             : napi_set_last_error(env_, status);
  }

  template <typename T>
  using JSCallback = void (*)(T*);

  // no way to destruct js task certainly, so we use pointers
  template <typename T>
  void PostJSTask(T* data, JSCallback<T> callback) {
    assert(conf_.task_handler);
    conf_.task_handler(reinterpret_cast<JSCallback<void>>(callback), data,
                       conf_.task_ctx);
  }

  // called in JS thread only
  void PostWorkerTask(WorkerThread::Task task) {
    if (!worker_) {
      // lazy create worker thread
      worker_ = std::make_unique<WorkerThread>(
          conf_.on_worker_start, conf_.on_worker_stop,
          conf_.worker_task_handler, conf_.worker_ctx, conf_.worker_stack_size);
    }
    worker_->PostTask(std::move(task));
  }

#ifdef ENABLE_CODECACHE
  bool StoreCodeCache(const std::string& filename, uint64_t source_hash,
                      const uint8_t* data, int length) {
    return blob_ != nullptr &&
           blob_->insert(filename, source_hash, data, length);
  }

  bool GetCodeCache(const std::string& filename, uint64_t source_hash,
                    std::vector<uint8_t>* data) {
    return blob_ != nullptr && blob_->find(filename, source_hash, data);
  }

  bool WriteCache() { return blob_ != nullptr && blob_->output(); }

  bool ReadCache() { return blob_ != nullptr && blob_->input(); }

  void InitCacheBlob(const std::string& cache_path, int max_cap) {
    blob_ = CacheBlob::Open(cache_path, max_cap);
  }

#ifdef PROFILE_CODECACHE
  void DumpCacheStatus(void* dump_vec) {
    if (blob_ != nullptr) {
      blob_->dump_status(
          static_cast<std::vector<std::pair<std::string, int>>*>(dump_vec));
    }
  }
#endif  // PROFILE_CODECACHE
#endif  // ENABLE_CODECACHE

 private:
#ifdef ENABLE_CODECACHE
  std::shared_ptr<CacheBlob> blob_;
#endif  // ENABLE_CODECACHE
  std::unique_ptr<WorkerThread> worker_;
  napi_env env_;

  napi_runtime_configuration__ conf_{};
  std::unordered_set<AutoCloseable*> closeables_;
  bool closing_{false};
  bool reporting_fatal_exception_{false};
};

namespace {
AutoCloseable::AutoCloseable(napi_runtime rt) : rt_(rt) {
  rt_->RegisterCloseable(this);
}

AutoCloseable::~AutoCloseable() { rt_->RemoveCloseable(this); }
}  // namespace

namespace {
class Work : AutoCloseable {
 public:
  enum class State {
    kCreated,
    kQueued,
    kRunning,
    kCompleted,
    kCancelled,
  };

  void onClose() override {
    // no need to lock, since the worker thread is stopped
    State state = state_.load();
    if (state == State::kCreated || state == State::kQueued) {
      state_.store(State::kCancelled);
    }
    CancelCompletionTask();
    // A completion callback may delete this work. Also reclaim work with no
    // callback (or one that leaves deletion to shutdown) without double-free.
    auto deleted = std::make_shared<bool>(false);
    closing_deleted_ = deleted;
    Complete(this);
    if (!*deleted) Delete(this);
  }

  static Work* New(napi_runtime rt, napi_async_execute_callback execute,
                   napi_async_complete_callback complete, void* data) {
    return new Work(rt, execute, complete, data);
  }

  static void Delete(Work* w) { delete w; }

  bool HasExecuteCallback() const { return execute_ != nullptr; }

  bool ScheduleWork() {
    State expected = State::kCreated;
    if (!state_.compare_exchange_strong(expected, State::kQueued)) return false;

    rt_->PostWorkerTask([this] {
      State expected = State::kQueued;
      if (state_.compare_exchange_strong(expected, State::kRunning)) {
        execute_(rt_->Env(), data_);
        state_.store(State::kCompleted);
      } else {
        assert(expected == State::kCancelled);
      }
      PostCompletionTask();
    });
    return true;
  }

  bool CancelWork() {
    State expected = State::kQueued;
    return state_.compare_exchange_strong(expected, State::kCancelled);
  }

 private:
  Work(napi_runtime rt, napi_async_execute_callback execute,
       napi_async_complete_callback complete, void* data)
      : AutoCloseable(rt),
        execute_(execute),
        complete_(complete),
        data_(data) {}

  ~Work() override {
    CancelCompletionTask();
    if (closing_deleted_) *closing_deleted_ = true;
  }

  struct CompletionTasks {
    std::mutex mutex;
    uintptr_t next_id = 1;
    std::unordered_map<uintptr_t, Work*> pending;
  };

  static CompletionTasks& Tasks() {
    // Keep the broker alive through process teardown: global environments may
    // shut down after function-local static destructors, and hosts may retain
    // opaque delivery IDs. Individual work entries are still removed on close.
    static auto* tasks = new CompletionTasks;
    return *tasks;
  }

  void CancelCompletionTask() {
    auto& tasks = Tasks();
    std::lock_guard<std::mutex> lock(tasks.mutex);
    if (completion_task_id_) {
      tasks.pending.erase(completion_task_id_);
      completion_task_id_ = 0;
    }
  }

  void PostCompletionTask() {
    // The host owns only an opaque ID. Work deletion/teardown removes the
    // registry entry, making delayed delivery harmless and dropped tasks free
    // of heap-allocated payloads that the host cannot dispose of.
    auto& tasks = Tasks();
    uintptr_t id;
    {
      std::lock_guard<std::mutex> lock(tasks.mutex);
      do {
        id = tasks.next_id++;
      } while (!id || tasks.pending.count(id));
      completion_task_id_ = id;
      tasks.pending.emplace(id, this);
    }
    rt_->PostJSTask<void>(reinterpret_cast<void*>(id), [](void* data) {
      auto& tasks = Tasks();
      Work* work;
      {
        std::lock_guard<std::mutex> lock(tasks.mutex);
        auto it = tasks.pending.find(reinterpret_cast<uintptr_t>(data));
        if (it == tasks.pending.end()) return;
        work = it->second;
        tasks.pending.erase(it);
        work->completion_task_id_ = 0;
      }
      Complete(work);
    });
  }

  static void Complete(Work* work) {
    // Node-API permits an omitted completion callback. The caller can still
    // delete completed work; shutdown reclaims it if it remains registered.
    if (work->completion_called_) return;
    work->completion_called_ = true;
    if (!work->complete_) return;
    work->rt_->CallIntoModule([&](Napi::Env env) {
      napi_status status =
          work->state_.load() == State::kCompleted ? napi_ok : napi_cancelled;
      work->complete_(env, status,
                      work->data_);  // deleted during complete
    });
  }

  napi_async_execute_callback execute_;
  napi_async_complete_callback complete_;
  void* data_;
  std::atomic<State> state_{State::kCreated};
  uintptr_t completion_task_id_ = 0;
  bool completion_called_ = false;
  std::shared_ptr<bool> closing_deleted_;
};

napi_status napi_runtime_create_async_work(
    napi_env env, napi_value async_resource, napi_value async_resource_name,
    napi_async_execute_callback execute, napi_async_complete_callback complete,
    void* data, napi_async_work* result) {
  if (!env) return napi_invalid_arg;
  if (!env->rt || !result) return napi_set_last_error(env, napi_invalid_arg);
  // Preserve legacy creation with empty names and callbacks; an omitted
  // execute callback is rejected only when the work is actually queued.
  *result = reinterpret_cast<napi_async_work>(
      Work::New(env->rt, execute, complete, data));
  return napi_clear_last_error(env);
}

napi_status napi_runtime_delete_async_work(napi_env env, napi_async_work work) {
  if (!env) return napi_invalid_arg;
  Work::Delete(reinterpret_cast<Work*>(work));

  return napi_clear_last_error(env);
}

napi_status napi_runtime_queue_async_work(napi_env env, napi_async_work work) {
  if (!env) return napi_invalid_arg;
  if (!work) return napi_set_last_error(env, napi_invalid_arg);
  Work* w = reinterpret_cast<Work*>(work);

  if (!w->HasExecuteCallback()) {
    return napi_set_last_error(env, napi_invalid_arg);
  }
  if (!w->ScheduleWork()) {
    return napi_set_last_error(env, napi_generic_failure);
  }

  return napi_clear_last_error(env);
}

napi_status napi_runtime_cancel_async_work(napi_env env, napi_async_work work) {
  if (!env) return napi_invalid_arg;
  if (!work) return napi_set_last_error(env, napi_invalid_arg);
  Work* w = reinterpret_cast<Work*>(work);

  if (!w->CancelWork()) {
    return napi_set_last_error(env, napi_generic_failure);
  }

  return napi_clear_last_error(env);
}

class ThreadSafeFunction;

namespace {
struct PendingTask {
  std::unique_ptr<std::promise<void>> blocking_promise;
  void* data;

  PendingTask() : blocking_promise(), data(nullptr) {}

  PendingTask(std::unique_ptr<std::promise<void>> blocking_promise, void* data)
      : blocking_promise(std::move(blocking_promise)), data(data) {}

  PendingTask& operator=(PendingTask&& other) {
    blocking_promise = std::move(other.blocking_promise);
    data = other.data;
    return *this;
  }
};

// Rust is better
template <typename T>
class MutexGuard {
 public:
  T* operator->() { return &val_; }

  void lock() { mutex_.lock(); }
  void unlock() { mutex_.unlock(); }

  MutexGuard(T& val, std::recursive_mutex& mutex) : val_(val), mutex_(mutex) {
    mutex_.lock();
  }

  ~MutexGuard() { mutex_.unlock(); }

 private:
  T& val_;
  std::recursive_mutex& mutex_;
};

template <typename T>
class Mutex {
 public:
  template <typename... Args>
  explicit Mutex(Args&&... args) : val_(std::forward(args)...) {}

  MutexGuard<T> Lock() { return MutexGuard<T>(val_, mutex_); }

 private:
  T val_;

  // tsfn may be called in JS thread, a recursive
  // mutex is necessary to prevent dead lock
  std::recursive_mutex mutex_;
};

class ThreadSafeJSRunner;

struct SharedState {
  std::queue<PendingTask> queue;
  ThreadSafeJSRunner* runner = nullptr;
  ThreadSafeFunction* function = nullptr;
  std::condition_variable_any condition;
  size_t thread_count = 0;
  bool spec_compliant = false;
  bool closing = false;
  bool aborted = false;
  bool close_requested = false;
  bool finalized = false;
};

void MaybeDeleteThreadSafeFunction(
    const std::shared_ptr<Mutex<SharedState>>& state);

struct ThreadSafeDispatch {
  std::weak_ptr<Mutex<SharedState>> state;
  void (*callback)(ThreadSafeJSRunner*) = nullptr;
};

std::mutex dispatch_mutex;
std::unordered_map<uintptr_t, ThreadSafeDispatch> dispatches;
uintptr_t next_dispatch_id = 0;

// JS thread only
class ThreadSafeJSRunner : public AutoCloseable {
 public:
  ThreadSafeJSRunner(napi_runtime rt, napi_finalize finalize,
                     void* finalize_data,
                     napi_threadsafe_function_call_js call_js, void* context,
                     std::shared_ptr<Mutex<SharedState>> state)
      : AutoCloseable(rt),
        thread_finalize_cb_(finalize),
        thread_finalize_data_(finalize_data),
        call_js_cb_(call_js),
        context_(context),
        state_(std::move(state)) {}

  void DispatchWork() {
    Dispatch([](ThreadSafeJSRunner* self) { self->DoWork(); });
  }

  void DispatchClose() {
    Dispatch([](ThreadSafeJSRunner* self) { self->Finalize(); });
  }

 protected:
  void onBeforeClose() override {
    auto state = state_->Lock();
    // Legacy callbacks may still enqueue work while the worker is stopping.
    if (!state->spec_compliant) return;
    state->closing = true;
    if (state->spec_compliant) state->aborted = true;
    state->condition.notify_all();
  }

  void onClose() override { Finalize(true); }

 private:
  void Dispatch(void (*callback)(ThreadSafeJSRunner*)) {
    uintptr_t id;
    {
      // Callers hold the state lock while registering and posting the task.
      std::lock_guard<std::mutex> lock(dispatch_mutex);
      do {
        id = ++next_dispatch_id;
      } while (
          id == 0 ||
          !dispatches.emplace(id, ThreadSafeDispatch{state_, callback}).second);
    }
    // Only the ID crosses the host scheduler boundary. A host may drop its
    // pending tasks at teardown without invoking or disposing their data.
    rt_->PostJSTask<void>(reinterpret_cast<void*>(id), [](void* data) {
      uintptr_t id = reinterpret_cast<uintptr_t>(data);
      std::shared_ptr<Mutex<SharedState>> shared_state;
      void (*dispatch_callback)(ThreadSafeJSRunner*);
      {
        std::lock_guard<std::mutex> lock(dispatch_mutex);
        auto it = dispatches.find(id);
        if (it == dispatches.end()) return;
        shared_state = it->second.state.lock();
        dispatch_callback = it->second.callback;
        dispatches.erase(it);
      }
      if (!shared_state) return;
      ThreadSafeJSRunner* runner;
      {
        auto state = shared_state->Lock();
        runner = state->runner;
      }
      // The runtime may have finalized the runner before this posted task ran.
      if (runner) dispatch_callback(runner);
    });
  }

  void DoWork() {
    std::queue<PendingTask> tasks;

    {
      auto state = state_->Lock();
      tasks = std::move(state->queue);
      state->condition.notify_all();
    }

    DrainTasks(tasks);
  }

  void DrainTasks(std::queue<PendingTask>& tasks) {
    while (!tasks.empty()) {
      DoTask(tasks.front());
      tasks.pop();
    }
  }

  // only in JS thread
  void DoTask(PendingTask& task) {
    bool aborted;
    {
      auto state = state_->Lock();
      aborted = state->aborted;
    }
    if (aborted) {
      call_js_cb_(nullptr, context_, task.data);
    } else {
      rt_->CallIntoModule(
          [&](Napi::Env env) { call_js_cb_(env, context_, task.data); });
    }

    if (task.blocking_promise) {
      task.blocking_promise->set_value();
    }
  }

  void Finalize(bool env_teardown = false) {
    std::queue<PendingTask> tasks;

    {
      auto state = state_->Lock();
      state->closing = true;
      if (env_teardown && state->spec_compliant) state->aborted = true;
      state->runner = nullptr;
      {
        std::lock_guard<std::mutex> lock(dispatch_mutex);
        // Cancel this runner's IDs in the registry itself, avoiding a second
        // hash table for the same pending dispatches. Shared ownership is the
        // identity key; callbacks still use the weak state lifetime guard.
        for (auto it = dispatches.begin(); it != dispatches.end();) {
          if (!it->second.state.owner_before(state_) &&
              !state_.owner_before(it->second.state)) {
            it = dispatches.erase(it);
          } else {
            ++it;
          }
        }
      }
      tasks = std::move(state->queue);
      state->condition.notify_all();
    }

    DrainTasks(tasks);

    if (thread_finalize_cb_) {
      rt_->CallIntoModule([&](Napi::Env env) {
        thread_finalize_cb_(env, thread_finalize_data_, context_);
      });
    }

    {
      auto state = state_->Lock();
      state->finalized = true;
    }
    MaybeDeleteThreadSafeFunction(state_);
    delete this;
  }

  ~ThreadSafeJSRunner() override = default;

  napi_finalize thread_finalize_cb_;
  void* thread_finalize_data_;
  napi_threadsafe_function_call_js call_js_cb_;
  void* context_;
  std::shared_ptr<Mutex<SharedState>> state_;
};

}  // namespace

class ThreadSafeFunction {
 public:
  ThreadSafeFunction(napi_runtime rt, void* context, napi_finalize finalize,
                     void* finalize_data,
                     napi_threadsafe_function_call_js call_js,
                     size_t max_queue_size, size_t init_thread_count,
                     bool spec_compliant = false)
      : context_(context),
        state_(std::make_shared<Mutex<SharedState>>()),
        max_queue_size_(max_queue_size) {
    auto state = state_->Lock();
    state->thread_count = init_thread_count;
    state->spec_compliant = spec_compliant;
    state->function = spec_compliant ? this : nullptr;
    state->runner = new ThreadSafeJSRunner(rt, finalize, finalize_data, call_js,
                                           context, state_);
  }

  // can be called in any thread
  inline void* Context() const { return context_; }
  inline void SetContext(void* context) { context_ = context; }

  // can be called in any thread
  napi_status Call(void* data, napi_threadsafe_function_call_mode mode) {
    std::future<void> f;
    auto shared_state = state_;
    bool closing = false;

    {
      auto state = shared_state->Lock();
      while (state->spec_compliant && mode == napi_tsfn_blocking &&
             max_queue_size_ > 0 && state->queue.size() >= max_queue_size_ &&
             !state->closing) {
        state->condition.wait(state);
      }
      if (state->closing) {
        if (state->spec_compliant) {
          if (state->thread_count == 0) return napi_invalid_arg;
          --state->thread_count;
        }
        closing = true;
      } else {
        // max_queue_size_ is 0 means no limit
        if (mode == napi_tsfn_nonblocking && max_queue_size_ > 0 &&
            state->queue.size() >= max_queue_size_) {
          return napi_queue_full;
        }

        std::unique_ptr<std::promise<void>> blocking_promise;
        if (mode == napi_tsfn_blocking && !state->spec_compliant) {
          blocking_promise = std::make_unique<std::promise<void>>();
          f = blocking_promise->get_future();
        }
        state->queue.emplace(std::move(blocking_promise), data);
        if (state->queue.size() == 1) {
          state->runner->DispatchWork();
        }
      }
    }

    if (closing) {
      MaybeDeleteThreadSafeFunction(shared_state);
      return napi_closing;
    }

    if (f.valid()) {
      f.wait();
    }

    return napi_ok;
  }

  static void Delete(ThreadSafeFunction* fun) {
    auto shared_state = fun->state_;
    {
      auto state = shared_state->Lock();
      state->function = nullptr;
      state->closing = true;
      state->condition.notify_all();
      if (state->runner && !state->close_requested) {
        state->close_requested = true;
        state->runner->DispatchClose();
      }
    }
    delete fun;
  }

  static napi_status Acquire(ThreadSafeFunction* fun) {
    auto state = fun->state_->Lock();
    if (state->closing) return napi_closing;
    ++state->thread_count;
    return napi_ok;
  }

  static napi_status Release(ThreadSafeFunction* fun,
                             napi_threadsafe_function_release_mode mode) {
    auto shared_state = fun->state_;
    {
      auto state = shared_state->Lock();
      if (!state->spec_compliant && state->closing) return napi_invalid_arg;
      if (state->thread_count == 0) return napi_invalid_arg;
      --state->thread_count;
      if (state->thread_count == 0 || mode == napi_tsfn_abort) {
        state->closing = true;
        if (mode == napi_tsfn_abort && state->spec_compliant) {
          state->aborted = true;
        }
        state->condition.notify_all();
        if (state->runner && !state->close_requested) {
          state->close_requested = true;
          state->runner->DispatchClose();
        }
      }
    }
    MaybeDeleteThreadSafeFunction(shared_state);
    return napi_ok;
  }

 private:
  void* context_;
  std::shared_ptr<Mutex<SharedState>> state_;
  // max_queue_size_ is 0 means no limit
  size_t max_queue_size_{0};
};

namespace {
void MaybeDeleteThreadSafeFunction(
    const std::shared_ptr<Mutex<SharedState>>& shared_state) {
  ThreadSafeFunction* function = nullptr;
  {
    auto state = shared_state->Lock();
    if (state->finalized && state->thread_count == 0) {
      function = state->function;
      state->function = nullptr;
    }
  }
  delete function;
}
}  // namespace

napi_status napi_runtime_create_threadsafe_function(
    napi_env env, void* thread_finalize_data, napi_finalize thread_finalize_cb,
    void* context, napi_threadsafe_function_call_js call_js_cb,
    napi_threadsafe_function* result) {
  ThreadSafeFunction* tsfn =
      new ThreadSafeFunction(env->rt, context, thread_finalize_cb,
                             thread_finalize_data, call_js_cb, 0, 1);

  *result = reinterpret_cast<napi_threadsafe_function>(tsfn);

  return napi_clear_last_error(env);
}

napi_status napi_runtime_create_threadsafe_function_spec_compliant(
    napi_env env, void* thread_finalize_data, napi_finalize thread_finalize_cb,
    void* context, napi_threadsafe_function_call_js call_js_cb,
    size_t max_queue_size, size_t thread_count,
    napi_threadsafe_function* result) {
  ThreadSafeFunction* tsfn = new ThreadSafeFunction(
      env->rt, context, thread_finalize_cb, thread_finalize_data, call_js_cb,
      max_queue_size, thread_count, true);

  *result = reinterpret_cast<napi_threadsafe_function>(tsfn);

  return napi_clear_last_error(env);
}

class ErrorScope {
 public:
  explicit ErrorScope(napi_env env) : env_(env) {}

  ~ErrorScope() {
    Napi::Env env(env_);
    if (env.IsExceptionPending()) {
      Napi::Value error = env.GetAndClearPendingException();
      env_->rt->ReportUncaught(error);
    }
  }

  NAPI_DISALLOW_ASSIGN_COPY(ErrorScope)

 private:
  napi_env env_;
};

napi_status napi_runtime_open_error_scope(napi_env env,
                                          napi_error_scope* result) {
  *result = reinterpret_cast<napi_error_scope>(new ErrorScope(env));
  return napi_ok;
}

napi_status napi_runtime_close_error_scope(napi_env env,
                                           napi_error_scope scope) {
  delete reinterpret_cast<ErrorScope*>(scope);
  return napi_ok;
}

#ifdef ENABLE_CODECACHE
napi_status napi_post_worker_task(napi_env env, std::function<void()> task) {
  env->rt->PostWorkerTask(std::move(task));
  return napi_ok;
}

static uint64_t SourceHash(const char* script, size_t length) {
  if (length == NAPI_AUTO_LENGTH) {
    length = strlen(script);
  }
  return CacheBlob::HashSource(script, length);
}

napi_status napi_store_script_cache(napi_env env, const std::string& filename,
                                    const char* script, size_t script_length,
                                    const uint8_t* data, int length) {
  bool stored = env->rt->StoreCodeCache(
      filename, SourceHash(script, script_length), data, length);
  return stored ? napi_ok : napi_generic_failure;
}

napi_status napi_get_script_cache(napi_env env, const std::string& filename,
                                  const char* script, size_t script_length,
                                  std::vector<uint8_t>* data) {
  env->rt->GetCodeCache(filename, SourceHash(script, script_length), data);
  return napi_ok;
}

// Callers built against these two slots (an older libnapi_v8.so, say) get a
// miss they will not try to fill, so they run uncached.
napi_status napi_store_code_cache(napi_env env, const std::string& filename,
                                  const uint8_t* data, int length) {
  return napi_generic_failure;
}

napi_status napi_get_code_cache(napi_env env, const std::string& filename,
                                const uint8_t** data, int* length) {
  *data = nullptr;
  *length = -1;
  return napi_ok;
}

napi_status napi_init_code_cache(napi_env env, int capacity,
                                 const std::string& cache_file,
                                 std::function<void(bool)> callback) {
  env->rt->InitCacheBlob(cache_file, capacity);
  env->rt->PostWorkerTask([env, callback] {
    LOG_TIME_START();
    callback(env->rt->ReadCache());
    LOG_TIME_END("----- ReadCache time consumption -----");
  });
  return napi_ok;
}

napi_status napi_open_code_cache(napi_env env, int capacity,
                                 const std::string& cache_file, bool* loaded) {
  // Read synchronously so a script evaluated right after runtime creation
  // already sees the entries.
  env->rt->InitCacheBlob(cache_file, capacity);
  LOG_TIME_START();
  *loaded = env->rt->ReadCache();
  LOG_TIME_END("----- ReadCache time consumption -----");
  return napi_ok;
}

napi_status napi_output_code_cache(napi_env env, unsigned int place_holder) {
  // Considering that with very very small possibility that this task be
  // completed if it's posted to napi's worker thread, A synchonous file
  // operation is performed.
  LOG_TIME_START();
  bool written = env->rt->WriteCache();
  LOG_TIME_END("----- WriteCache time consumption -----");
  return written ? napi_ok : napi_generic_failure;
}

napi_status napi_dump_code_cache_status(napi_env env, void* dump_vec) {
#ifdef PROFILE_CODECACHE
  env->rt->DumpCacheStatus(dump_vec);
#endif  // PROFILE_CODECACHE
  return napi_ok;
}
#endif  // ENABLE_CODECACHE

}  // namespace

napi_status napi_runtime_get_threadsafe_function_context(
    napi_threadsafe_function func, void** result) {
  *result = reinterpret_cast<ThreadSafeFunction*>(func)->Context();
  return napi_ok;
}

void napi_runtime_set_threadsafe_function_context(napi_threadsafe_function func,
                                                  void* context) {
  reinterpret_cast<ThreadSafeFunction*>(func)->SetContext(context);
}

napi_status napi_runtime_call_threadsafe_function(
    napi_threadsafe_function func, void* data,
    napi_threadsafe_function_call_mode is_blocking) {
  return reinterpret_cast<ThreadSafeFunction*>(func)->Call(data, is_blocking);
}

napi_status napi_runtime_delete_threadsafe_function(
    napi_threadsafe_function func) {
  ThreadSafeFunction::Delete(reinterpret_cast<ThreadSafeFunction*>(func));
  return napi_ok;
}

napi_status napi_runtime_acquire_threadsafe_function(
    napi_threadsafe_function func) {
  return ThreadSafeFunction::Acquire(
      reinterpret_cast<ThreadSafeFunction*>(func));
}

napi_status napi_runtime_release_threadsafe_function(
    napi_threadsafe_function func, napi_threadsafe_function_release_mode mode) {
  return ThreadSafeFunction::Release(
      reinterpret_cast<ThreadSafeFunction*>(func), mode);
}

napi_runtime_configuration napi_create_runtime_configuration() {
  return new napi_runtime_configuration__{};
}

void napi_delete_runtime_configuration(napi_runtime_configuration conf) {
  delete conf;
}

void napi_runtime_config_foreground_handler(
    napi_runtime_configuration configuration,
    napi_foreground_handler task_handler, void* task_ctx) {
  configuration->task_handler = task_handler;
  configuration->task_ctx = task_ctx;
}

void napi_runtime_config_uncaught_handler(
    napi_runtime_configuration configuration,
    napi_uncaught_exception_handler task_handler, void* uncaught_ctx) {
  configuration->uncaught_handler = task_handler;
  configuration->uncaught_ctx = uncaught_ctx;
}

void napi_runtime_config_worker_handler(
    napi_runtime_configuration configuration,
    napi_worker_lifecycle_callback on_worker_start,
    napi_worker_lifecycle_callback on_worker_stop,
    napi_worker_task_handler worker_task_handler, void* worker_ctx) {
  configuration->on_worker_start = on_worker_start;
  configuration->on_worker_stop = on_worker_stop;
  configuration->worker_task_handler = worker_task_handler;
  configuration->worker_ctx = worker_ctx;
}

void napi_runtime_config_worker_stack_size(
    napi_runtime_configuration configuration, size_t stack_size) {
  configuration->worker_stack_size = stack_size;
}

void napi_attach_runtime_with_configuration(
    napi_env env, napi_runtime_configuration configuration) {
  env->rt = new napi_runtime__(env, configuration);

#define SET_INTERNAL_METHOD(API) env->napi_##API = napi_runtime_##API;

  FOR_EACH_NAPI_RUNTIME_CALL(SET_INTERNAL_METHOD)

#undef SET_INTERNAL_METHOD

#define SET_METHOD(API) env->napi_##API = napi_##API;

  NAPI_RUNTIME_CODECACHE_CALL(SET_METHOD)

#undef SET_METHOD
}

void napi_attach_runtime(napi_env env, napi_foreground_handler task_handler,
                         void* task_ctx,
                         napi_uncaught_exception_handler uncaught_handler,
                         void* uncaught_ctx) {
  napi_runtime_configuration__ conf{};
  conf.task_handler = task_handler;
  conf.task_ctx = task_ctx;
  conf.uncaught_handler = uncaught_handler;
  conf.uncaught_ctx = uncaught_ctx;
  napi_attach_runtime_with_configuration(env, &conf);
}

void napi_detach_runtime(napi_env env) {
  delete env->rt;
  env->rt = nullptr;
}

napi_status napi_runtime_report_fatal_exception(napi_env env,
                                                napi_value error) {
  if (env == nullptr || env->state == nullptr) {
    return napi_invalid_arg;
  }
  if (env->ctx == nullptr || env->rt == nullptr) {
    return napi_set_last_error(env, napi_generic_failure);
  }
  return env->rt->ReportFatalException(error);
}
