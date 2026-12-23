// Copyright 2025 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#ifdef ENABLE_COMPATIBLE_MM
#include "gc/gc_tracer.h"

#include <algorithm>

#include "gc/alloc_utils.h"
#include "gc/collector_ms.h"
#include "gc/logger.h"
#include "gc/ros_allocator.h"

namespace ROS_GC {

void GCTracer::Start(GCEventType type, size_t alloc_size) {
  ROSIMPL_ASSERT(!gc_event_is_running_, "nested GC events are not supported");
  gc_event_is_running_ = true;
  previousRecord_ = currentRecord_;
  gcStartCount_++;

  bool is_first_gc = previousRecord_.endTime == previousRecord_.startTime;
  currentRecord_.type_ = type;
  currentRecord_.startTime = std::chrono::steady_clock::now();
  originAllocatedInternalSize_ = ros_->GetAllocatedInternalSize();
  currentRecord_.startAllocationInBytes_ = originAllocatedInternalSize_;
  currentAllocSize_ = alloc_size;

  if (!is_first_gc) {
    auto duration = std::chrono::duration<double, std::milli>(
        currentRecord_.startTime - previousRecord_.endTime);
    allocationDurationSinceGc_ += duration.count();
  } else {
    allocationDurationSinceGc_ = 0.1;
  }
  allocationInBytesSinceGc_ = currentRecord_.startAllocationInBytes_ -
                              previousRecord_.endAllocationInBytes_;
  originUsedHeapSize_ = space_->usedHeapSize;
  if (currentRecord_.type_ == GCEventType::kEventParallel) {
    heapSizeConfigured_ = false;
  }
}

void GCTracer::Stop() {
  currentRecord_.endTime = std::chrono::steady_clock::now();
  currentRecord_.endAllocationInBytes_ = ros_->GetAllocatedInternalSize();

  if (allocationInBytesSinceGc_ > 0) {
    allocationRecordBuffer_.Push(allocationInBytesSinceGc_,
                                 allocationDurationSinceGc_);
    allocationSpeedCache_ = 0.0;
  }
  allocationInBytesSinceGc_ = 0;
  allocationDurationSinceGc_ = 0.0;

  double gc_duration = 0.0;
  bool is_parallel = currentRecord_.type_ == GCEventType::kEventParallel;
  if (is_parallel) {
    gc_duration = std::chrono::duration<double, std::milli>(
                      currentRecord_.endTime - currentRecord_.startTime)
                      .count();
    parallelGC_.count++;
    parallelGC_.time += gc_duration;
    heapSizeConfigured_ = originUsedHeapSize_ > space_->usedHeapSize;
    last_para_gc_duration_ = gc_duration;
  } else {
    gc_duration = std::chrono::duration<double, std::milli>(
                      currentSweepingRecord_.endTime - currentRecord_.startTime)
                      .count();
    cmsGC_.count++;
    cmsGC_.time += gc_duration;
  }
  lastAllocatedInternalSize_ = ros_->GetAllocatedInternalSize();
  gcRecordBuffer_.Push(currentRecord_.startAllocationInBytes_, gc_duration);
  survivalRateRecordBuffer_.Push(lastAllocatedInternalSize_,
                                 (double)originAllocatedInternalSize_);
  gcSpeedCache_ = 0.0;
  survivalRateCache_ = 0.0;
  UpdateHeapSizeLimit();
  if (policy_recompute_pending_) {
    RecomputeHeapSizeLimitForPolicyChange();
    policy_recompute_pending_ = false;
  }
  allocated_page_size_at_gc_stop_ = space_->allocatedPageSize;
  gc_stop_count_++;
  gc_event_is_running_ = false;
}

void GCTracer::StartCmsGC() { Start(GCEventType::kEventCms); }
void GCTracer::StopCmsGC() {
  if (currentRecord_.type_ == GCEventType::kEventCms && gc_event_is_running_) {
    Stop();
  }
}

bool GCTracer::CanTriggerConcurrentMarking() {
  static constexpr int kCmsGCReachLimitCountLimit = 8;
  auto heapSize = space_->heapSize;
  return (heapCompactCounter_ < kHeapCompactThreshold) &&
         (heapSize <= kConcurrentThreshold * kGCPolicyThreshold) &&
         (cmsGCReachLimitCount_ < kCmsGCReachLimitCountLimit);
}

bool GCTracer::TriggerConcurrentMarking() {
  if (!CanTriggerConcurrentMarking()) {
    return false;
  }
  auto usedHeapSize = space_->usedHeapSize;
  // What the mutator can still allocate while the concurrent phases run.
  const size_t free_page_size = space_->usedMemSize - space_->allocatedPageSize;
  const size_t allocatable = space_->GetHeapHeadroom() + free_page_size;
  if (allocatable < kRosDefaultPageGroupSize) {
    return false;
  }
  constexpr double kSurvivalRateThreshold = 0.93;
  if (SurvivalRateCache() >= kSurvivalRateThreshold) {
    return false;
  }
  auto alloc_speed = AllocationSpeed();
  if (alloc_speed == 0) {
    return true;
  }
  auto marking_speed = CurrentMarkSpeed();
  auto sweeping_speed = CurrentSweepSpeed();

  auto alloc_duration = allocatable / alloc_speed;
  // The marking speed is measured over all allocated bytes, not only the live
  // ones, so the estimate has to start from the same size. Marking that starts
  // too late runs out of headroom and has to finish in a pause.
  auto mark_duration1 = ros_->GetAllocatedInternalSize() / marking_speed;
  auto mark_duration2 = usedHeapSize / sweeping_speed;

  double remain_size =
      (alloc_duration - mark_duration1 - mark_duration2) * alloc_speed;

  return remain_size < (double)kPageSize;
}

bool GCTracer::TryTriggerEarlyConcurrentMarking() {
  // Before the first concurrent marking its speed is a guess, which would start
  // a collection right after the previous one.
  if (cms_gc_is_running_ || concurrentMark_.count == 0) return false;
  // Collections are postponed in this mode, so asking for one while there are
  // free pages would only raise the heap limit.
  if (ros_->InGCPauseSuppressionMode()) return false;
  return TryTriggerConcurrentPhases();
}

bool GCTracer::TryTriggerConcurrentPhases() {
  if (NeedTriggerConcurrentSweep()) {
    gc_task_type_ = GCTaskType::kDoConSweep;
    return true;
  }
  if (cms_gc_is_running_ || !ros_ || !ros_->GetCollector() ||
      ros_->GetCollector()->IsForbidGC()) {
    return false;
  }
  if (TriggerConcurrentMarking()) {
    gc_task_type_ = GCTaskType::kDoConMark;
    return true;
  }
  return false;
}

size_t GCTracer::ScaleByQuarters(size_t value, uint8_t units) {
  ROSIMPL_ASSERT(units >= 1 && units <= 8,
                 "invalid GC headroom scale quarters");
  const size_t quotient = value / 4;
  const size_t remainder = value % 4;
  return SaturatingAdd(SaturatingMultiply(quotient, units),
                       (remainder * units) / 4);
}

size_t GCTracer::CalculateBaseHeapSizeLimit() {
  auto growingFactor = HeapGrowingFactor();
  size_t oldHeapSize = space_->usedHeapSize;
  size_t heapSize = oldHeapSize;

  heapSize *= growingFactor;

  size_t halfToMaxSize =
      (static_cast<size_t>(oldHeapSize) + kGCPolicyThreshold) / 2;
  heapSize = std::min(halfToMaxSize, heapSize);
  heapSize = std::min(space_->heapGrowthLimit, heapSize);
  heapSize = std::max(heapSize, kRosDefaultPageGroupSize);
  return heapSize;
}

size_t GCTracer::ApplyGCMemoryPolicy(size_t base_target,
                                     uint8_t headroom_scale_quarters) const {
  const size_t used_heap_size = space_->usedHeapSize;
  if (base_target <= used_heap_size) {
    return base_target;
  }

  const size_t base_headroom = base_target - used_heap_size;
  const size_t scaled_headroom =
      ScaleByQuarters(base_headroom, headroom_scale_quarters);
  return std::min(SaturatingAdd(used_heap_size, scaled_headroom),
                  space_->heapGrowthLimit);
}

size_t GCTracer::CalculateHeapSizeLimit() {
  return ApplyGCMemoryPolicy(CalculateBaseHeapSizeLimit(),
                             headroom_scale_quarters_);
}

void GCTracer::SetHeadroomScaleQuarters(uint8_t quarters) {
  ROSIMPL_ASSERT(quarters >= 1 && quarters <= 8,
                 "invalid GC headroom scale quarters");
  headroom_scale_quarters_ = quarters;
  if (gc_event_is_running_) {
    policy_recompute_pending_ = true;
    return;
  }

  RecomputeHeapSizeLimitForPolicyChange();
}

GCTracer::BulkLoadMark GCTracer::MarkBulkLoadStart() const {
  return {space_->allocatedPageSize, gc_stop_count_};
}

void GCTracer::ReserveHeadroomAfterBulkLoad(const BulkLoadMark &mark) {
  // A running collection sizes the limit from the live data when it stops.
  if (gc_event_is_running_) return;
  // A collection that stopped during the load has already set the headroom
  // for the pages loaded before it, so only the pages loaded after it count.
  const size_t load_start_page_size = gc_stop_count_ == mark.gc_stop_count
                                          ? mark.allocated_page_size
                                          : allocated_page_size_at_gc_stop_;
  if (space_->usedMemSize == 0 ||
      space_->allocatedPageSize <= load_start_page_size) {
    return;
  }

  // Bulk-loaded bytecode usually survives every collection, so letting it
  // consume the headroom would only force a full GC soon after, e.g. during
  // the first render. Only the pages added by this load are reserved:
  // reserving above all allocated pages would count garbage as well. A load
  // that its caller drops becomes garbage too, so the reservations of all loads
  // stop at one start-up heap; otherwise repeated loads would keep postponing
  // collection. The memory-saving policy levels lower that bound as they lower
  // the headroom. The limit is compared against mapped page groups, which
  // include metadata, so the pages are scaled to the same unit.
  const size_t loaded_page_size =
      space_->allocatedPageSize - load_start_page_size;
  const size_t loaded_heap_size =
      static_cast<size_t>(static_cast<double>(loaded_page_size) *
                          space_->usedHeapSize / space_->usedMemSize);
  const size_t reservation_limit = ScaleByQuarters(
      space_->heapStartSize,
      std::min(headroom_scale_quarters_, kDefaultHeadroomScaleQuarters));
  const size_t reservable_size =
      reservation_limit > bulk_load_reserved_size_
          ? reservation_limit - bulk_load_reserved_size_
          : 0;
  const size_t new_heap_size =
      std::min(SaturatingAdd(space_->heapSize,
                             std::min(loaded_heap_size, reservable_size)),
               space_->heapGrowthLimit);
  if (new_heap_size <= space_->heapSize) return;

  bulk_load_reserved_size_ += new_heap_size - space_->heapSize;
  space_->UpdateHeapSizeLimit(kPolicyChange, 0,
                              ros_->GetAllocatedInternalSize(), new_heap_size);
}

void GCTracer::RaiseStartupHeapLimit(size_t limit) {
  if (gcStartCount_ != 0) return;
  startup_heap_limit_ = std::max(startup_heap_limit_, limit);
  if (startup_heap_limit_ <= space_->heapSize) return;
  space_->UpdateHeapSizeLimit(
      kPolicyChange, 0, ros_->GetAllocatedInternalSize(), startup_heap_limit_);
}

void GCTracer::RecomputeHeapSizeLimitForPolicyChange() {
  size_t new_heap_size = CalculateHeapSizeLimit();
  // Before the first collection the policy can only scale the headroom of the
  // mapped heap, which would undo a raised start-up limit.
  if (gcStartCount_ == 0) {
    new_heap_size = std::max(new_heap_size, startup_heap_limit_);
  }
  space_->UpdateHeapSizeLimit(kPolicyChange, 0,
                              ros_->GetAllocatedInternalSize(), new_heap_size);
}

void GCTracer::UpdateHeapSizeLimit() {
  bool is_parallel = currentRecord_.type_ == GCEventType::kEventParallel;
  size_t oldHeapSize = space_->heapSize;
  size_t newHeapSize = 0;
  if (is_parallel) {
    newHeapSize = CalculateHeapSizeLimit();
  } else if (!HasLowAllocationRate()) {
    cmsGCReachLimitCount_++;
    return;
  } else {
    newHeapSize = CalculateHeapSizeLimit();
    if (newHeapSize >= oldHeapSize) {
      return;
    }
  }
  cmsGCReachLimitCount_ = 0;
  originHeapSize_ = space_->heapSize;
  heapSizeUpdateCnt_++;
  space_->UpdateHeapSizeLimit(is_parallel ? kParallel : kConSweep,
                              currentAllocSize_, lastAllocatedInternalSize_,
                              newHeapSize);
  policy_recompute_pending_ = false;

  if (is_parallel) {
    heapCompactCounter_ = 0;
  } else if (originHeapSize_ < newHeapSize) {
    heapCompactCounter_ += 2;
  } else if (originHeapSize_ == newHeapSize) {
    heapCompactCounter_++;
  }
#ifdef ENABLE_GC_LOG
  Dump();
#endif
}

bool GCTracer::HasLowAllocationRate() {
  auto gc_speed = GetGcSpeed();
  auto alloc_speed = AllocationSpeed();
  if (alloc_speed == 0) return false;
  if (gc_speed == 0) {
    gc_speed = 200000;
  }
  auto mu = gc_speed / (alloc_speed + gc_speed);
  constexpr double kMutatorUtilization = 0.99;
  return mu > kMutatorUtilization;
}

void GCTracer::Dump() {
  std::stringstream stream;
  stream << "----------------------------------" << std::endl;
  stream << "gcStartCount_: " << gcStartCount_ << std::endl;
  stream << "parallelGC_.count: " << parallelGC_.count
         << "  parallelGC_.time: " << parallelGC_.time
         << "ms, avg: " << parallelGC_.time / parallelGC_.count << "ms"
         << std::endl;
  stream << "cmsGC_.count: " << cmsGC_.count << "  cmsGC_.time: " << cmsGC_.time
         << "ms, avg: " << cmsGC_.time / cmsGC_.count << "ms" << std::endl;
  stream << "concurrentMark_.count: " << concurrentMark_.count
         << "  concurrentMark_.time: " << concurrentMark_.time
         << "ms, avg: " << concurrentMark_.time / concurrentMark_.count << "ms"
         << std::endl;
  stream << "concurrentSweep_.count: " << concurrentSweep_.count
         << "  concurrentSweep_.time: " << concurrentSweep_.time
         << "ms, avg: " << concurrentSweep_.time / concurrentSweep_.count
         << "ms" << std::endl;
  stream << "waitMarking_.count: " << waitMarking_.count
         << "  waitMarking_.time: " << waitMarking_.time
         << "us, avg: " << waitMarking_.time / waitMarking_.count << "us"
         << std::endl;
  stream << "waitSweeping_.count: " << waitSweeping_.count
         << "  waitSweeping_.time: " << waitSweeping_.time
         << "us, avg: " << waitSweeping_.time / waitSweeping_.count << "us"
         << std::endl;

  stream << "markRoots_.count: " << markRoots_.count
         << "  markRoots_.time: " << markRoots_.time
         << "us, avg: " << markRoots_.time / markRoots_.count << "us"
         << std::endl;
  stream << "reMarkRoots_.count: " << reMarkRoots_.count
         << "  reMarkRoots_.time: " << reMarkRoots_.time
         << "us, avg: " << reMarkRoots_.time / reMarkRoots_.count << "us"
         << std::endl;
  stream << "finializer_.count: " << finializer_.count
         << "  finializer_.time: " << finializer_.time
         << "us, avg: " << finializer_.time / finializer_.count << "us"
         << std::endl;

  auto allocatedInternalSize = ros_->GetAllocatedInternalSize();
  auto growingFactor = HeapGrowingFactor();
  auto usedMemSize = space_->usedMemSize;
  auto usedHeapSize = space_->usedHeapSize;
  auto heapSize = space_->heapSize;
  auto originHeapSize = originHeapSize_;
  stream << "idx: " << heapSizeUpdateCnt_ << ", ros_log UpdateHeapSizeLimit"
         << " , growing_factor: " << growingFactor
         << " , newHeapSize: " << (double)heapSize / MB
         << "(MB) , origin_heap_size: " << (double)originHeapSize / MB
         << "(MB) , allocatedInternalSize: "
         << (double)allocatedInternalSize / MB
         << "(MB) , usedMemSize:" << (double)usedMemSize / MB
         << "(MB) , usedHeapSize:" << usedHeapSize / MB << "(MB)" << std::endl;
  stream << "----------------------------------" << std::endl;

  LOG(LEVEL_0) << stream.str();
}

void GCTracer::Log(GCEventType type, size_t durationInMs) {
  switch (type) {
    case GCEventType::kWaitMarkingFinish:
      waitMarking_.count++;
      waitMarking_.time += durationInMs;
      break;
    case GCEventType::kWaitSweepingFinish:
      waitSweeping_.count++;
      waitSweeping_.time += durationInMs;
      break;
    case GCEventType::kMarkRoots:
      markRoots_.count++;
      markRoots_.time += durationInMs;
      break;
    case GCEventType::kReMarkRoots:
      reMarkRoots_.count++;
      reMarkRoots_.time += durationInMs;
      break;
    case GCEventType::kDoFinalizer:
      finializer_.count++;
      finializer_.time += durationInMs;
      break;
    default:
      break;
  }
  // #ifdef ENABLE_GC_LOG
  //   Dump();
  // #endif
}

void GCTracer::StartCurrentMarking() {
  currentMarkingRecord_.startTime = std::chrono::steady_clock::now();
  currentMarkingRecord_.endTime = currentMarkingRecord_.startTime;
  concurrent_mark_is_running_ = true;
  cms_gc_is_running_ = true;
  StartCmsGC();
}

void GCTracer::StopCurrentMarking(bool form_mutator) {
  if (!concurrent_mark_is_running_) return;
  if (!form_mutator) {
    triggerConcurrentSweep_ = true;
    return;
  }

  if (currentMarkingRecord_.endTime == currentMarkingRecord_.startTime) {
    currentMarkingRecord_.endTime = std::chrono::steady_clock::now();
  }
  auto gc_duration = std::chrono::duration<double, std::milli>(
      currentMarkingRecord_.endTime - currentMarkingRecord_.startTime);
  auto bytes = ros_->GetAllocatedInternalSize();
  currentMarkingBuffer_.Push(bytes, gc_duration.count());
  concurrent_mark_is_running_ = false;
  triggerConcurrentSweep_ = true;
  concurrentMark_.count++;
  concurrentMark_.time += gc_duration.count();
}

void GCTracer::StartCurrentSweeping() {
  concurrent_sweep_is_running_ = true;
  triggerConcurrentSweep_ = false;
  currentSweepingRecord_.startTime = std::chrono::steady_clock::now();
  currentSweepingRecord_.endTime = currentSweepingRecord_.startTime;
  currentSweepingRecord_.startAllocationInBytes_ =
      ros_->GetAllocatedInternalSize();
  originAllocatedInternalSize_ = currentSweepingRecord_.startAllocationInBytes_;
}

void GCTracer::StopCurrentSweeping(bool form_mutator) {
  if (!concurrent_sweep_is_running_) return;
  if (!form_mutator) {
    cms_gc_is_running_ = false;
    currentSweepingRecord_.endTime = std::chrono::steady_clock::now();
    return;
  }
  if (currentSweepingRecord_.endTime == currentSweepingRecord_.startTime) {
    currentSweepingRecord_.endTime = std::chrono::steady_clock::now();
  }
  concurrent_sweep_is_running_ = false;
  cms_gc_is_running_ = false;
  auto gc_duration = std::chrono::duration<double, std::milli>(
      currentSweepingRecord_.endTime - currentSweepingRecord_.startTime);
  int sweep_bytes = space_->usedHeapSize;
  sweep_bytes = std::max(sweep_bytes, 0);
  currentSweepBuffer_.Push(sweep_bytes, gc_duration.count());
  currentMarkSpeedCache_ = 0.0;
  currentSweepSpeedCache_ = 0.0;
  concurrentSweep_.count++;
  concurrentSweep_.time += gc_duration.count();
}

double GCTracer::HeapGrowingFactor() {
  auto gc_speed = GetGcSpeed();
  auto alloc_speed = AllocationSpeed();
  if (gc_speed == 0 || alloc_speed == 0) return kMinHeapGrowingFactor;

  double ut = kRosimplDefaultHeapTargetUtilization;
  auto ro = gc_speed / alloc_speed;
  double l = ro * (1 - ut);
  double r = ro * (1 - ut) - ut;
  double factor =
      (l < r * kMaxHeapGrowingFactor) ? l / r : kMaxHeapGrowingFactor;
  factor = std::min(factor, kMaxHeapGrowingFactor);
  factor = std::max(factor, kMinHeapGrowingFactor);

  return factor;
}

double GCTracer::AverageSpeed(const RecordBuffer &buffer,
                              const RecordBuffer::ValueType &initial,
                              double timeInMs) {
  RecordBuffer::ValueType sum = buffer.Sum(
      [timeInMs](RecordBuffer::ValueType a, RecordBuffer::ValueType b) {
        if (timeInMs != 0 && a.second >= timeInMs) return a;
        return std::make_pair(a.first + b.first, a.second + b.second);
      },
      initial);
  uint64_t bytes = sum.first;
  double durations = sum.second;
  if (durations == 0.0) return 0;
  double speed = bytes / durations;
  speed = std::min(speed, static_cast<double>(1000 * MB));
  return speed;
}

}  // namespace ROS_GC
#endif  // ENABLE_COMPATIBLE_MM
