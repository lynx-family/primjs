// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Copyright 2024 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#if !defined(_WIN32) && defined(ENABLE_QUICKJS_DEBUGGER)
#include "inspector/cpuprofiler/profiler_sampling.h"

#include <algorithm>

#include "inspector/cpuprofiler/cpu_profiler.h"
#include "inspector/cpuprofiler/profile_generator.h"
#include "inspector/cpuprofiler/profiler_time.h"
#include "inspector/cpuprofiler/tracing_cpu_profiler.h"
#include "inspector/debugger/debugger.h"
#include "inspector/interface.h"
#include "quickjs/include/quickjs-inner.h"
#include "quickjs/include/quickjs.h"

#if defined(ANDROID) || defined(__ANDROID__)
#include <android/log.h>
#endif

namespace primjs {
namespace CpuProfiler {

void SignalHandler::Install() {
  struct sigaction sa;
  // register profiler singal function
  sa.sa_sigaction = &HandleCpuProfilerSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART | SA_SIGINFO;
  signal_handler_installed_ = !sigaction(SIGPROF, &sa, &old_signal_handler_);
  return;
}

void SignalHandler::Restore() {
  if (signal_handler_installed_) {
    sigaction(SIGPROF, &old_signal_handler_, nullptr);
    signal_handler_installed_ = false;
  }
  return;
}

void SignalHandler::IncreaseClientCount() {
  std::lock_guard<std::mutex> lck{mtx};
  if (++client_count_ == 1) Install();
}

void SignalHandler::DecreaseClientCount() {
  std::lock_guard<std::mutex> lck{mtx};
  if (--client_count_ == 0) Restore();
}

void SignalHandler::HandleCpuProfilerSignal(int signal, siginfo_t* info,
                                            void* context) {
  if (signal != SIGPROF) return;
  SamplerManager::DoSample();
}

// ProfilerSampling
ProfilerSampling::ProfilerSampling(LEPUSContext* ctx,
                                   ProfileGenerator* generator, uint32_t period)
    : ctx_{ctx}, generator_(generator), period_(period) {
  return;
}

ProfilerSampling::~ProfilerSampling() {
  if (sampler_) sampler_->UnRegisterProcessor(ctx_);
}

namespace {
thread_local CpuSampler* g_tls_current_sampler = nullptr;

// Async-signal-safe bounded copy of a NUL-terminated C string.
void CopyCStringSafe(const char* src, char* dst, size_t dst_cap) {
  if (dst_cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t i = 0;
  for (; i + 1 < dst_cap && src[i] != '\0'; ++i) {
    dst[i] = src[i];
  }
  dst[i] = '\0';
}

// Async-signal-safe conversion of a flat JSString into a fixed UTF-8 buffer.
void CopyJSStringSafe(const JSString* str, char* dst, size_t dst_cap) {
  if (dst_cap == 0) return;
  dst[0] = '\0';
  if (!str) return;
  bool is_wide_char = str->is_wide_char;
  size_t out_pos = 0;
  for (uint32_t i = 0; i < str->len; ++i) {
    uint32_t c = is_wide_char ? str->u.str16[i] : str->u.str8[i];
    if (c < 0x80) {
      if (out_pos + 1 >= dst_cap) break;
      dst[out_pos++] = static_cast<char>(c);
    } else {
      if (out_pos + UTF8_CHAR_LEN_MAX >= dst_cap) break;
      out_pos += unicode_to_utf8(reinterpret_cast<uint8_t*>(dst + out_pos), c);
    }
  }
  dst[out_pos] = '\0';
}

void CopyAtomSafe(LEPUSRuntime* rt, JSAtom atom, char* dst, size_t dst_cap) {
  if (dst_cap == 0) return;
  dst[0] = '\0';
  if (!rt || atom == JS_ATOM_NULL || __JS_AtomIsTaggedInt(atom)) return;
  if (static_cast<uint32_t>(atom) >= static_cast<uint32_t>(rt->atom_size) ||
      !rt->atom_array) {
    return;
  }
  JSAtomStruct* p = rt->atom_array[atom];
  if (!p || (reinterpret_cast<uintptr_t>(p) & 1) != 0) return;
  CopyJSStringSafe(p, dst, dst_cap);
}

// Async-signal-safe function name lookup: never calls LEPUS_GetProperty, never
// invokes getters/Proxy traps, and never allocates or mutates
// refcounts/handles. When `tables_stable` is false, the atom table or an
// object's shape/property array may be mid-reallocation, so only strings
// referenced directly by the bytecode are read.
void CopyFunctionNameSafe(LEPUSContext* ctx, LEPUSValue func_obj,
                          LEPUSFunctionBytecode* b, bool tables_stable,
                          char* dst, size_t dst_cap) {
  if (dst_cap == 0) return;
  dst[0] = '\0';
  if (b) {
    if (b->has_debug && b->debug.func_name) {
      CopyJSStringSafe(b->debug.func_name, dst, dst_cap);
      if (dst[0] != '\0') return;
    }
    if (tables_stable && b->func_name != JS_ATOM_NULL) {
      CopyAtomSafe(ctx->rt, b->func_name, dst, dst_cap);
      if (dst[0] != '\0') return;
    }
  }
  if (!tables_stable || !LEPUS_VALUE_IS_OBJECT(func_obj)) return;
  LEPUSObject* p = LEPUS_VALUE_GET_OBJ(func_obj);
  if (!p || !p->shape) return;
  JSShape* sh = p->shape;
  int prop_limit = sh->prop_count < 16 ? sh->prop_count : 16;
  JSShapeProperty* pr = get_shape_prop(sh);
  for (int i = 0; i < prop_limit; ++i) {
    if (pr[i].atom == JS_ATOM_name &&
        (pr[i].flags & LEPUS_PROP_TMASK) == LEPUS_PROP_NORMAL) {
      LEPUSValue name_val = LEPUS_UNDEFINED;
      if (ctx->gc_enable) {
        if (p->gc_prop) name_val = p->gc_prop[i].u.value;
      } else {
        if (p->prop) name_val = p->prop[i].u.value;
      }
      if (LEPUS_VALUE_IS_STRING(name_val)) {
        CopyJSStringSafe(LEPUS_VALUE_GET_STRING(name_val), dst, dst_cap);
      }
      return;
    }
  }
}
}  // namespace

static void GetRecordInfo(LEPUSContext* ctx, TickSampleEventRecord& record) {
  // Async-signal-safe stack walk: only reads plain frame/bytecode fields into
  // self-contained buffers in TickSampleEventRecord.
  record.ctx_ = ctx;
  record.timestamp_ = TimeTicks::Now();
  // The signal interrupts this thread, so the counter cannot change while the
  // handler runs; the fence keeps the table reads below after this check.
  bool tables_stable = true;
#ifdef ENABLE_QUICKJS_DEBUGGER
  tables_stable = ctx->rt->profiler_unsafe_depth == 0;
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
  int32_t level = 0;
  for (auto* sf = ctx->rt->current_stack_frame; sf; sf = sf->prev_frame) {
    auto& cur_data = record.stack_meta_info_[level];
    auto& cur_func = sf->cur_func;
    cur_data.pc_ = sf->cur_pc;
    cur_data.func_name_[0] = '\0';
    cur_data.url_[0] = '\0';
    auto* b = JS_GetFunctionBytecode(cur_func);
    if (b && b->has_debug) {
      cur_data.line_ = b->debug.line_num - 1;
      cur_data.col_ = b->debug.column_num;
      if (b->script) {
        cur_data.script_id_ = b->script->id;
        CopyCStringSafe(b->script->url, cur_data.url_, sizeof(cur_data.url_));
      } else {
        cur_data.script_id_ = -1;
        if (b->debug.file_name) {
          CopyJSStringSafe(b->debug.file_name, cur_data.url_,
                           sizeof(cur_data.url_));
        } else if (tables_stable && b->debug.filename != JS_ATOM_NULL) {
          CopyAtomSafe(ctx->rt, b->debug.filename, cur_data.url_,
                       sizeof(cur_data.url_));
        }
      }
      CopyFunctionNameSafe(ctx, cur_func, b, tables_stable, cur_data.func_name_,
                           sizeof(cur_data.func_name_));
    } else {
      cur_data.line_ = -1;
      cur_data.col_ = -1;
      cur_data.script_id_ = -1;
      CopyFunctionNameSafe(ctx, cur_func, b, tables_stable, cur_data.func_name_,
                           sizeof(cur_data.func_name_));
    }

    if (++level == TickSampleEventRecord::kMaxFramesCount) {
      break;
    }
  }

  record.frames_count_ = level;
  return;
}

// get info needed by cpuprofiler thread
// ref:
// https://chromedevtools.github.io/devtools-protocol/tot/Runtime/#type-CallFrame
void ProfilerSampling::AddCurrentStack() {
  GetRecordInfo(ctx_, *record_);
  ProcessOneSample();
  return;
}

void ProfilerSampling::Run() {
  if (sampler_) return;
  sampler_ = SamplerManager::GetCurrentThreadSampler();
  sampler_->SetInterval(period_);
  sampler_->RegisterProcessor(ctx_, this);
  return;
}

void ProfilerSampling::StopSynchronously() {
  if (!sampler_) return;
  sampler_->UnRegisterProcessor(ctx_);
  return;
}

void ProfilerSampling::ProcessOneSample() {
  if (generator_ && record_->ctx_) {
    generator_->RecordTickSample(*record_);
  }
}

SampleProcessState CpuSampler::DoSample() {
  // send signal to target thread
  sample_stack_finish_.store(false, std::memory_order_relaxed);
  pthread_kill(platform_data().thread_id(), SIGPROF);

  return SUCCESS;
}

// CpuSampler

void CpuSampler::Install() {
  SignalHandler::GetInstance().IncreaseClientCount();
  return;
}

void CpuSampler::Restore() {
  SignalHandler::GetInstance().DecreaseClientCount();
  return;
}

void CpuSampler::RegisterProcessor(LEPUSContext* ctx,
                                   ProfilerSampling* processor) {
  size_t count = 0;
  {
    // running in the js thread.
    std::lock_guard<SpinLock> lck{lock_};
    profilers_.try_emplace(ctx, processor);
    count = profilers_.size();
    for (size_t i = 0; i < kMaxActiveProfilers; ++i) {
      LEPUSContext* existing =
          active_slots_[i].ctx.load(std::memory_order_relaxed);
      if (existing == ctx || existing == nullptr) {
        active_slots_[i].record.store(&processor->GetRecord(),
                                      std::memory_order_release);
        active_slots_[i].ctx.store(ctx, std::memory_order_release);
        break;
      }
    }
  }
  if (count == 1) {
    StartSampler();
  }
  return;
}

void CpuSampler::UnRegisterProcessor(LEPUSContext* ctx) {
  // running in the js thread.
  size_t count = 0;
  {
    std::lock_guard<SpinLock> lck{lock_};
    for (size_t i = 0; i < kMaxActiveProfilers; ++i) {
      if (active_slots_[i].ctx.load(std::memory_order_relaxed) == ctx) {
        active_slots_[i].ctx.store(nullptr, std::memory_order_release);
        active_slots_[i].record.store(nullptr, std::memory_order_release);
      }
    }
    if (auto iter = profilers_.find(ctx); iter != profilers_.end()) {
      profilers_.erase(iter);
    }
    count = profilers_.size();
  }
  if (count == 0) {
    StopSampler();
  }
  return;
}

void CpuSampler::RunThread() {
  // sampler thread begin to run
  uint64_t nextSampleTime = 0;
  while (true) {
    while (TimeTicks::Now() < nextSampleTime) {
    }
    nextSampleTime = TimeTicks::Now() + interval_;
    DoSample();
    // wait Js thread sample stack finished.
    while (!sample_stack_finish_.load(std::memory_order_acquire) &&
           running_.load(std::memory_order_relaxed)) {
    }
    if (!running_.load(std::memory_order_relaxed)) break;
    {
      // running in the sampler thread, the js thread may insert/erase profile,
      // so lock.
      std::lock_guard<SpinLock> lck{lock_};
      for (auto& [ctx, profiler] : profilers_) {
        // copy the record
        profiler->ProcessOneSample();
      }
    }
  }
}

void CpuSampler::SampleStack() {
  // Running inside SIGPROF handler on the JS thread: iterate lock-free slots.
  for (size_t i = 0; i < kMaxActiveProfilers; ++i) {
    LEPUSContext* ctx = active_slots_[i].ctx.load(std::memory_order_acquire);
    TickSampleEventRecord* rec =
        active_slots_[i].record.load(std::memory_order_acquire);
    if (ctx && rec) {
      GetRecordInfo(ctx, *rec);
    }
  }
  sample_stack_finish_.store(true, std::memory_order_release);
  return;
}

// SamplerManager
std::shared_ptr<CpuSampler> SamplerManager::GetCurrentThreadSampler() {
  thread_local std::shared_ptr<CpuSampler> sampler{
      std::make_shared<CpuSampler>()};
  g_tls_current_sampler = sampler.get();
  return sampler;
}

void SamplerManager::DoSample() {
  CpuSampler* sampler = g_tls_current_sampler;
  if (sampler) {
    sampler->SampleStack();
  }
  return;
}

}  // namespace CpuProfiler
}  // namespace primjs
#endif
