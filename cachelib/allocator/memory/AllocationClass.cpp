/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "cachelib/allocator/memory/AllocationClass.h"

#include <fmt/core.h>
#include <folly/Portability.h>
#include <folly/Try.h>
#include <folly/logging/xlog.h>

#include "cachelib/allocator/memory/SlabAllocator.h"
#include "cachelib/common/Exceptions.h"
#include "cachelib/common/Throttler.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#include <folly/Random.h>
#pragma GCC diagnostic pop

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>

#include "cachelib/allocator/memory/serialize/gen-cpp2/objects_types.h"

using namespace facebook::cachelib;

AllocationClass::AllocationClass(ClassId classId,
                                 PoolId poolId,
                                 uint32_t allocSize,
                                 const SlabAllocator& s)
    : classId_(classId),
      poolId_(poolId),
      allocationSize_(allocSize),
      slabAlloc_(s),
      freedAllocations_{
          slabAlloc_.createPtrCompressor<FreeAlloc, CompressedPtr5B>()
#if FOLLY_SANITIZE_ADDRESS
              ,
          // Only enable ASAN poisoning in the free list if configured
          slabAlloc_.isAsanPoisoningEnabled() ? allocationSize_ : 0
#endif
      } {
  checkState();
}

void AllocationClass::checkState() const {
  // classId_ and allocationSize_ must be valid.
  if (classId_ < 0) {
    throw std::invalid_argument(fmt::format("Invalid Class Id {}", classId_));
  }

  // Check size against FreeAlloc to ensure that we have sufficient memory
  // for the intrusive list's hook.
  if (allocationSize_ < sizeof(FreeAlloc) || allocationSize_ > Slab::kSize) {
    throw std::invalid_argument(
        fmt::format("Invalid alloc size {}", allocationSize_));
  }

  const auto header = slabAlloc_.getSlabHeader(currSlab_);
  if (currSlab_ != nullptr && header == nullptr) {
    throw std::invalid_argument(
        fmt::format("Could not locate header for our current slab {}",
                    fmt::ptr(currSlab_)));
  }

  if (header != nullptr && header->getClassId() != classId_) {
    throw std::invalid_argument(
        fmt::format("ClassId of currSlab {} is not the same as our classId {}",
                    header->getClassId(), classId_));
  }

  if (currSlab_ != nullptr &&
      std::find(allocatedSlabs_.begin(), allocatedSlabs_.end(), currSlab_) ==
          allocatedSlabs_.end()) {
    throw std::invalid_argument(
        fmt::format("Current allocation slab {} is not in allocated slabs list",
                    fmt::ptr(currSlab_)));
  }

  if (slabAlloc_.isAsanPoisoningEnabled() && (allocationSize_ % 8 != 0)) {
    XLOGF(WARN,
          "Slab ASAN poisoning is enabled but allocation class {} has size {}, "
          "which is not a multiple of 8; freed-allocation poisoning will be "
          "imprecise at allocation boundaries.",
          classId_,
          allocationSize_);
  }
}

// TODO(stuclar): Add poolId to the metadata to be serialized when cache shuts
// down.
AllocationClass::AllocationClass(
    const serialization::AllocationClassObject& object,
    PoolId poolId,
    const SlabAllocator& s)
    : classId_(*object.classId()),
      poolId_(poolId),
      allocationSize_(static_cast<uint32_t>(*object.allocationSize())),
      currOffset_(static_cast<uint32_t>(*object.currOffset())),
      currSlab_(s.getSlabForIdx(*object.currSlabIdx())),
      slabAlloc_(s),
      freedAllocations_(
          *object.freedAllocationsObject(),
          slabAlloc_.createPtrCompressor<FreeAlloc, CompressedPtr5B>()
#if FOLLY_SANITIZE_ADDRESS
              ,
          // Only enable ASAN poisoning in the free list if configured
          slabAlloc_.isAsanPoisoningEnabled() ? allocationSize_ : 0
#endif
          ),
      canAllocate_(*object.canAllocate()) {
  if (!slabAlloc_.isRestorable()) {
    throw std::logic_error("The allocation class cannot be restored.");
  }

  for (auto allocatedSlabIdx : *object.allocatedSlabIdxs()) {
    allocatedSlabs_.push_back(slabAlloc_.getSlabForIdx(allocatedSlabIdx));
  }

  for (auto freeSlabIdx : *object.freeSlabIdxs()) {
    freeSlabs_.push_back(slabAlloc_.getSlabForIdx(freeSlabIdx));
  }

  for (const auto& rootObject : *object.roots()) {
    roots_.try_emplace(static_cast<uint64_t>(*rootObject.rootHash()),
                       slabAlloc_, allocationSize_, rootObject);
  }
  for (auto* slab : allocatedSlabs_) {
    const auto rootHash = slabAlloc_.getSlabHeader(slab)->getRootHash();
    if (rootHash == kNoRootHash) {
      continue;
    }
    auto it = roots_.find(rootHash);
    if (it == roots_.end()) {
      throw std::invalid_argument(fmt::format(
          "Slab {} belongs to root {} with no state", fmt::ptr(slab), rootHash));
    }
    ++it->second.numSlabs;
    it->second.slabs.push_back(slab);
  }
  // before the per-root state below, which divides by the allocation size
  checkState();

  // no slab is being released when the state is saved, so every allocation
  // of a root's slabs is either freed, not carved yet, or active.
  const uint64_t perSlab = getAllocsPerSlab();
  for (auto& [rootHash, st] : roots_) {
    const uint64_t uncarved =
        st.currSlab == nullptr ? 0 : perSlab - st.currOffset / allocationSize_;
    const uint64_t total = st.slabs.size() * perSlab;
    const uint64_t idle = st.freed.size() + uncarved;
    if (idle > total) {
      throw std::invalid_argument(fmt::format(
          "Root {} has {} free allocations in {} allocations of its slabs",
          rootHash, idle, total));
    }
    st.activeAllocs = total - idle;
    if (folly::kIsDebug) {
      // the slab headers, restored with the slabs, count the same allocations
      uint64_t inHeaders = 0;
      for (const auto* slab : st.slabs) {
        inHeaders += slabAlloc_.getSlabHeader(slab)->getRootActiveAllocs();
      }
      XDCHECK_EQ(st.activeAllocs, inHeaders);
    }
    refreshRootSpaceLocked(st);
  }

  // The slot of a root is in the headers of its slabs, which came back with
  // them; the MM container shards of its items depend on it.
  std::set<uint32_t> usedSlots;
  for (auto& [rootHash, st] : roots_) {
    if (st.slabs.empty()) {
      throw std::invalid_argument(
          fmt::format("Root {} has state but no slab", rootHash));
    }
    st.slot = slabAlloc_.getSlabHeader(st.slabs.front())->getRootSlot();
    for (const auto* slab : st.slabs) {
      if (slabAlloc_.getSlabHeader(slab)->getRootSlot() != st.slot) {
        throw std::invalid_argument(fmt::format(
            "Slabs of root {} have different root slots", rootHash));
      }
    }
    if (!usedSlots.insert(st.slot).second) {
      throw std::invalid_argument(
          fmt::format("Root slot {} is used by two roots", st.slot));
    }
  }
  nextRootSlot_ = usedSlots.empty() ? 0 : *usedSlots.rbegin() + 1;
  for (uint32_t slot = 0; slot < nextRootSlot_; ++slot) {
    if (usedSlots.count(slot) == 0) {
      freeRootSlots_.insert(slot);
    }
  }


  // Poison slab regions that are not allocated. Tests depend on this running
  // after checkState().

  // Free slabs are entirely unused
  for (auto* slab : freeSlabs_) {
    slabAlloc_.asanPoisonMemoryRegion(slab->memoryAtOffset(0), Slab::kSize);
  }

  // Poison the internal fragmentation at the tail of fully allocated slabs
  const uint32_t usableSize = getAllocsPerSlab() * allocationSize_;
  if (usableSize < Slab::kSize) {
    for (auto* slab : allocatedSlabs_) {
      slabAlloc_.asanPoisonMemoryRegion(slab->memoryAtOffset(usableSize),
                                        Slab::kSize - usableSize);
    }
  }

  // Poison the uncarved region of currSlab_
  if (currSlab_ != nullptr && currOffset_ < Slab::kSize) {
    slabAlloc_.asanPoisonMemoryRegion(currSlab_->memoryAtOffset(currOffset_),
                                      Slab::kSize - currOffset_);
  }
  for (const auto& entry : roots_) {
    const auto& st = entry.second;
    if (st.currSlab != nullptr && st.currOffset < Slab::kSize) {
      slabAlloc_.asanPoisonMemoryRegion(st.currSlab->memoryAtOffset(st.currOffset),
                                        Slab::kSize - st.currOffset);
    }
  }
}

void AllocationClass::addSlabLocked(Slab* slab) {
  XDCHECK(std::find(freeSlabs_.begin(), freeSlabs_.end(), slab) ==
          freeSlabs_.end());
  XDCHECK(std::find(allocatedSlabs_.begin(), allocatedSlabs_.end(), slab) ==
          allocatedSlabs_.end());
  canAllocate_ = true;
  auto header = slabAlloc_.getSlabHeader(slab);
  header->assignToClass(classId_, allocationSize_);
  freeSlabs_.push_back(slab);
}

void AllocationClass::addSlab(Slab* slab) {
  XDCHECK_NE(nullptr, slab);
  lock_->lock_combine([this, slab]() { addSlabLocked(slab); });
}

bool AllocationClass::addSlabForRoot(Slab* slab, uint64_t root) {
  XDCHECK_NE(nullptr, slab);
  return lock_->lock_combine([this, slab, root]() {
    addSlabLocked(slab);
    if (root == kNoRootHash) {
      return false;
    }
    auto it = roots_.find(root);
    const bool created = it == roots_.end();
    if (created) {
      it = roots_.try_emplace(root, slabAlloc_, allocationSize_).first;
      it->second.slot = assignRootSlotLocked();
    }
    auto& st = it->second;
    if (!st.freed.empty() || canAllocateFromRootSlabLocked(st, allocationSize_)) {
      // the root found room meanwhile: the slab stays free for anyone
      if (created) {
        releaseRootSlotLocked(st.slot);
        roots_.erase(it);
      }
      refreshCanAllocateLocked();
      return false;
    }
    // addSlabLocked() put the slab at the back of freeSlabs_, where
    // setupRootSlabLocked() takes it from
    XDCHECK_EQ(slab, freeSlabs_.back());
    setupRootSlabLocked(root, st);
    refreshRootSpaceLocked(st);
    refreshCanAllocateLocked();
    return true;
  });
}

bool AllocationClass::rootHasSpace(uint64_t root) const {
  return lock_->lock_combine([this, root]() {
    auto it = roots_.find(root);
    return it != roots_.end() && it->second.hasSpace;
  });
}

void* AllocationClass::addSlabAndAllocate(Slab* slab, uint64_t rootHash) {
  XDCHECK_NE(nullptr, slab);
  return lock_->lock_combine([this, slab, rootHash]() {
    addSlabLocked(slab);
    return allocateLocked(rootHash);
  });
}

void* AllocationClass::allocateFromCurrentSlabLocked() noexcept {
  XDCHECK(canAllocateFromCurrentSlabLocked());
  void* ret = currSlab_->memoryAtOffset(currOffset_);
  currOffset_ += allocationSize_;
  slabAlloc_.asanUnpoisonMemoryRegion(ret, allocationSize_);
  return ret;
}

bool AllocationClass::canAllocateFromCurrentSlabLocked() const noexcept {
  return (currSlab_ != nullptr) &&
         ((currOffset_ + allocationSize_) <= Slab::kSize);
}

void* AllocationClass::allocate(uint64_t rootHash) {
  if (!canAllocate_) {
    return nullptr;
  }
  return lock_->lock_combine(
      [this, rootHash]() -> void* { return allocateLocked(rootHash); });
}

void* AllocationClass::allocateLocked(uint64_t rootHash) {
  if (rootHash != kNoRootHash) {
    return allocateForRootLocked(rootHash);
  }

  // fast path for case when the cache is mostly full.
  if (freedAllocations_.empty() && freeSlabs_.empty() &&
      !canAllocateFromCurrentSlabLocked()) {
    canAllocate_ = rootsWithSpace_ > 0;
    return nullptr;
  }

  XDCHECK(canAllocate_);

  // grab from the free list if possible.
  if (!freedAllocations_.empty()) {
    FreeAlloc* ret = freedAllocations_.getHead();
    XDCHECK(ret != nullptr);
    freedAllocations_.pop();
    slabAlloc_.asanUnpoisonMemoryRegion(ret, allocationSize_);
    return reinterpret_cast<void*>(ret);
  }

  // see if we have an active slab that is being used to carve the
  // allocations.
  if (canAllocateFromCurrentSlabLocked()) {
    return allocateFromCurrentSlabLocked();
  }

  XDCHECK(canAllocate_);
  XDCHECK(!freeSlabs_.empty());
  setupCurrentSlabLocked();
  // grab a free slab and make it current.
  return allocateFromCurrentSlabLocked();
}

void* AllocationClass::allocateForRootLocked(uint64_t rootHash) {
  auto it = roots_.find(rootHash);
  if (it == roots_.end()) {
    // a root without a slab can only start from a free slab.
    if (freeSlabs_.empty()) {
      refreshCanAllocateLocked();
      return nullptr;
    }
    it = roots_.try_emplace(rootHash, slabAlloc_, allocationSize_).first;
    it->second.slot = assignRootSlotLocked();
  }
  auto& st = it->second;

  void* ret = nullptr;
  if (!st.freed.empty()) {
    FreeAlloc* freed = st.freed.getHead();
    XDCHECK(freed != nullptr);
    st.freed.pop();
    ret = reinterpret_cast<void*>(freed);
  } else {
    if (!canAllocateFromRootSlabLocked(st, allocationSize_)) {
      if (freeSlabs_.empty()) {
        refreshRootSpaceLocked(st);
        refreshCanAllocateLocked();
        return nullptr;
      }
      setupRootSlabLocked(rootHash, st);
    }
    ret = st.currSlab->memoryAtOffset(st.currOffset);
    st.currOffset += allocationSize_;
  }
  ++st.activeAllocs;
  XDCHECK_EQ(rootHash, slabAlloc_.getSlabHeader(ret)->getRootHash());
  slabAlloc_.getSlabHeader(ret)->incRootActiveAllocs();
  slabAlloc_.asanUnpoisonMemoryRegion(ret, allocationSize_);

  refreshRootSpaceLocked(st);
  refreshCanAllocateLocked();
  return ret;
}

void AllocationClass::refreshRootSpaceLocked(RootState& st) noexcept {
  const bool hasSpace =
      !st.freed.empty() || canAllocateFromRootSlabLocked(st, allocationSize_);
  if (hasSpace != st.hasSpace) {
    st.hasSpace = hasSpace;
    if (hasSpace) {
      ++rootsWithSpace_;
    } else {
      --rootsWithSpace_;
    }
  }
}

void AllocationClass::refreshCanAllocateLocked() noexcept {
  canAllocate_ = !freeSlabs_.empty() || !freedAllocations_.empty() ||
                 canAllocateFromCurrentSlabLocked() || rootsWithSpace_ > 0;
}

void AllocationClass::setupRootSlabLocked(uint64_t rootHash, RootState& st) {
  XDCHECK(!freeSlabs_.empty());
  auto slab = freeSlabs_.back();
  freeSlabs_.pop_back();
  XDCHECK(std::find(allocatedSlabs_.begin(), allocatedSlabs_.end(), slab) ==
          allocatedSlabs_.end())
      << "free slab is also allocated";
  XDCHECK(std::find(freeSlabs_.begin(), freeSlabs_.end(), slab) ==
          freeSlabs_.end())
      << "slab is in the free list twice";
  auto* header = slabAlloc_.getSlabHeader(slab);
  header->setRootHash(rootHash);
  header->setRootSlot(st.slot);
  st.currSlab = slab;
  st.currOffset = 0;
  ++st.numSlabs;
  st.lastSlabAtMs = nowMs();
  st.slabs.push_back(slab);
  allocatedSlabs_.push_back(slab);
}

void AllocationClass::restoreRootSlabLocked(Slab* slab) {
  const auto rootHash = slabAlloc_.getSlabHeader(slab)->getRootHash();
  if (rootHash != kNoRootHash) {
    auto& st = roots_.at(rootHash);
    st.slabs.push_back(slab);
    // its allocations may all have been freed while the release ran
    reclaimIdleRootLocked(rootHash, st);
  }
}

bool AllocationClass::reclaimIdleRootLocked(uint64_t rootHash,
                                            RootState& st) {
  if (st.activeAllocs != 0 || st.slabs.size() != st.numSlabs) {
    return false;
  }
  for (auto* slab : st.slabs) {
    XDCHECK_EQ(0u, slabAlloc_.getSlabHeader(slab)->getRootActiveAllocs())
        << "root " << rootHash << " is idle but its slab has live items";
    auto it = std::find(allocatedSlabs_.begin(), allocatedSlabs_.end(), slab);
    XDCHECK(it != allocatedSlabs_.end());
    if (it != allocatedSlabs_.end()) {
      *it = allocatedSlabs_.back();
      allocatedSlabs_.pop_back();
    }
    slabAlloc_.getSlabHeader(slab)->setRootHash(kNoRootHash);
    slabAlloc_.asanPoisonMemoryRegion(slab->memoryAtOffset(0), Slab::kSize);
    freeSlabs_.push_back(slab);
  }
  if (st.hasSpace) {
    --rootsWithSpace_;
  }
  releaseRootSlotLocked(st.slot);
  roots_.erase(rootHash);
  refreshCanAllocateLocked();
  return true;
}

void AllocationClass::releaseRootSlabLocked(uint64_t rootHash) {
  auto it = roots_.find(rootHash);
  if (it == roots_.end()) {
    return;
  }
  auto& st = it->second;
  XDCHECK_GT(st.numSlabs, 0u);
  if (--st.numSlabs > 0) {
    // the slab that left may have been the last one with active allocations
    reclaimIdleRootLocked(rootHash, st);
    return;
  }
  // the last slab is gone; its freed allocations were pruned with it.
  XDCHECK(st.freed.empty());
  XDCHECK(st.currSlab == nullptr);
  if (st.hasSpace) {
    --rootsWithSpace_;
  }
  releaseRootSlotLocked(st.slot);
  roots_.erase(it);
}

AllocationClass::FreeList& AllocationClass::freeListLocked(uint64_t rootHash) {
  if (rootHash == kNoRootHash) {
    return freedAllocations_;
  }
  auto it = roots_.find(rootHash);
  if (it == roots_.end()) {
    throw std::runtime_error(fmt::format(
        "Root {} has no state in allocation class {}", rootHash, classId_));
  }
  return it->second.freed;
}

void AllocationClass::setupCurrentSlabLocked() {
  XDCHECK(!freeSlabs_.empty());
  auto slab = freeSlabs_.back();
  freeSlabs_.pop_back();
  XDCHECK(std::find(allocatedSlabs_.begin(), allocatedSlabs_.end(), slab) ==
          allocatedSlabs_.end())
      << "free slab is also allocated";
  XDCHECK(std::find(freeSlabs_.begin(), freeSlabs_.end(), slab) ==
          freeSlabs_.end())
      << "slab is in the free list twice";
  currSlab_ = slab;
  currOffset_ = 0;
  allocatedSlabs_.push_back(slab);
}

const Slab* AllocationClass::getSlabForReleaseLocked() const noexcept {
  if (!freeSlabs_.empty()) {
    return freeSlabs_.front();
  } else if (!allocatedSlabs_.empty()) {
    auto idx =
        folly::Random::rand32(static_cast<uint32_t>(allocatedSlabs_.size()));
    return allocatedSlabs_[idx];
  }
  return nullptr;
}

SlabReleaseContext AllocationClass::startSlabRelease(
    SlabReleaseMode mode, const void* hint, SlabReleaseAbortFn shouldAbortFn) {
  using LockHolder = std::unique_lock<std::mutex>;
  LockHolder startSlabReleaseLockHolder(startSlabReleaseLock_);
  const auto* hintSlab = slabAlloc_.getSlabForMemory(hint);
  if (hint != nullptr && !slabAlloc_.isValidSlab(hintSlab)) {
    throw std::invalid_argument(fmt::format(
        "Invalid hint {} for slab release {}", hint, fmt::ptr(hintSlab)));
  }

  const Slab* slab;
  SlabHeader* header;
  {
    std::unique_lock<folly::DistributedMutex> l(*lock_);
    // if a hint is provided, use it. If not, try to get a free/allocated slab.
    slab = hint == nullptr ? getSlabForReleaseLocked() : hintSlab;
    if (slab == nullptr) {
      throw std::invalid_argument("Can not figure out a slab for release");
    }

    header = slabAlloc_.getSlabHeader(slab);
    // slab header must be valid and NOT marked for release
    if (header == nullptr || header->getClassId() != getId() ||
        header->getPoolId() != getPoolId() || header->isMarkedForRelease()) {
      throw std::invalid_argument(fmt::format(
          "Slab Header {} is in invalid state for release. id = {}, "
          "markedForRelease = {}, classId = {}",
          fmt::ptr(header),
          header == nullptr ? Slab::kInvalidClassId : header->getClassId(),
          header == nullptr ? false : header->isMarkedForRelease(),
          getId()));
    }

    // if its is a free slab, get it off the freeSlabs_ and return context
    auto freeIt = std::find(freeSlabs_.begin(), freeSlabs_.end(), slab);
    if (freeIt != freeSlabs_.end()) {
      *freeIt = freeSlabs_.back();
      freeSlabs_.pop_back();
      header->assignToClass(Slab::kInvalidClassId, 0);
      return SlabReleaseContext{slab, header->getPoolId(), header->getClassId(),
                                mode};
    }

    // The slab is actively used, so we create a new release alloc map
    // and mark the slab for release
    header->setMarkedForRelease(true);
    auto slabReleaseIt = createSlabReleaseAllocMapLocked(slab);

    // remove this slab from the allocatedSlab_ if it exists.
    auto allocIt =
        std::find(allocatedSlabs_.begin(), allocatedSlabs_.end(), slab);
    if (allocIt == allocatedSlabs_.end()) {
      // not a part of free slabs and not part of allocated slab. This is an
      // error, return to caller. This should not happen. throw a run time
      // error.
      throw std::runtime_error(
          fmt::format("Slab {} belongs to class {}. But its not present in "
                      "the free list or allocated list.",
                      fmt::ptr(slab), getId()));
    }
    *allocIt = allocatedSlabs_.back();
    allocatedSlabs_.pop_back();

    // if slab is being carved currently, then update slabReleaseAllocMap
    // allocState with free Allocs info, and then reset it
    const auto rootHash = header->getRootHash();
    RootState* rootSt =
        rootHash == kNoRootHash ? nullptr : &roots_.at(rootHash);
    if (rootSt) {
      auto& slabs = rootSt->slabs;
      slabs.erase(std::remove(slabs.begin(), slabs.end(), slab), slabs.end());
    }
    Slab*& currSlab = rootSt ? rootSt->currSlab : currSlab_;
    uint32_t& currOffset = rootSt ? rootSt->currOffset : currOffset_;
    if (currSlab == slab) {
      auto& allocState = slabReleaseIt->second;
      XDCHECK_EQ(allocState.size(), getAllocsPerSlab());
      for (size_t i = currOffset / allocationSize_; i < allocState.size();
           i++) {
        allocState[i] = true;
      }

      currSlab = nullptr;
      currOffset = 0;
      if (rootSt) {
        refreshRootSpaceLocked(*rootSt);
      }
    }
  } // alloc lock scope

  auto results = pruneFreeAllocs(slab, std::move(shouldAbortFn));
  if (results.first) {
    lock_->lock_combine([&]() {
      restoreFreedAllocsLocked(slab);
      slabReleaseAllocMap_.erase(getSlabPtrValue(slab));
      allocatedSlabs_.push_back(const_cast<Slab*>(slab));
      restoreRootSlabLocked(const_cast<Slab*>(slab));
      header->setMarkedForRelease(false);
    });
    throw exception::SlabReleaseAborted(
        fmt::format("Slab Release aborted "
                    "during pruning free allocs. Slab address: {}",
                    fmt::ptr(slab)));
  }
  std::vector<void*> activeAllocations = std::move(results.second);
  return lock_->lock_combine([&]() {
    if (activeAllocations.empty()) {
      const auto rootHash = header->getRootHash();
      header->clearClassAndUnmark();
      if (rootHash != kNoRootHash) {
        releaseRootSlabLocked(rootHash);
      }
      // no active allocations to be freed back. We can consider this slab as
      // released from this AllocationClass. This means we also do not need
      // to keep the slabFreeState
      slabReleaseAllocMap_.erase(getSlabPtrValue(slab));
      return SlabReleaseContext{slab, header->getPoolId(), header->getClassId(),
                                mode};
    } else {
      ++activeReleases_;
      return SlabReleaseContext{slab, header->getPoolId(), header->getClassId(),
                                std::move(activeAllocations), mode};
    }
  });
}

void* AllocationClass::getAllocForIdx(const Slab* slab, size_t idx) const {
  if (idx >= getAllocsPerSlab()) {
    throw std::invalid_argument(fmt::format("Invalid index {}", idx));
  }
  return slab->memoryAtOffset(idx * allocationSize_);
}

size_t AllocationClass::getAllocIdx(const Slab* slab,
                                    void* alloc) const noexcept {
  const size_t offset = reinterpret_cast<uintptr_t>(alloc) -
                        reinterpret_cast<uintptr_t>(slab->memoryAtOffset(0));
  XDCHECK_EQ(0u, offset % allocationSize_);
  XDCHECK_LT(offset, Slab::kSize);
  return offset / allocationSize_;
}

void AllocationClass::partitionFreeAllocs(const Slab* slab,
                                          FreeList& freeAllocs,
                                          FreeList& inSlab,
                                          FreeList& notInSlab) {
  for (unsigned int i = 0; i < kFreeAllocsPruneLimit && !freeAllocs.empty();
       ++i) {
    auto alloc = freeAllocs.getHead();
    freeAllocs.pop();
    if (slabAlloc_.isMemoryInSlab(reinterpret_cast<void*>(alloc), slab)) {
      inSlab.insert(*alloc);
    } else {
      notInSlab.insert(*alloc);
    }
  }
}

std::pair<bool, std::vector<void*>> AllocationClass::pruneFreeAllocs(
    const Slab* slab, SlabReleaseAbortFn shouldAbortFn) {
  // Find free allocations that belong to this active slab. If part of
  // allocated slab, release any freed allocations belonging to this slab.
  // Set the bit to true if the corresponding allocation is freed, false
  // otherwise.
  FreeList freeAllocs{
      slabAlloc_.createPtrCompressor<FreeAlloc, CompressedPtr5B>()};
  FreeList notInSlab{
      slabAlloc_.createPtrCompressor<FreeAlloc, CompressedPtr5B>()};
  FreeList inSlab{slabAlloc_.createPtrCompressor<FreeAlloc, CompressedPtr5B>()};
  const auto rootHash = slabAlloc_.getSlabHeader(slab)->getRootHash();

  lock_->lock_combine([&]() {
    // Take the allocation class free list offline
    // This is because we need to process this free list in batches
    // in order not to stall threads that need to allocate memory
    std::swap(freeAllocs, freeListLocked(rootHash));

    // Check up to kFreeAllocsPruneLimit while holding the lock. This limits
    // the amount of time we hold the lock while also having a good chance
    // of the free list not being completely empty once we unlock.
    partitionFreeAllocs(slab, freeAllocs, inSlab, notInSlab);
  });

  bool shouldAbort = false;
  do {
    if (shouldAbortFn()) {
      shouldAbort = true;
      break;
    }
    lock_->lock_combine([&]() {
      // Put back allocs we checked while not holding the lock.
      if (!notInSlab.empty()) {
        freeListLocked(rootHash).splice(std::move(notInSlab));
        canAllocate_ = true;
        if (rootHash != kNoRootHash) {
          refreshRootSpaceLocked(roots_.at(rootHash));
        }
      }

      auto& allocState = getSlabReleaseAllocMapLocked(slab);
      // Mark allocs we found while not holding the lock as freed.
      while (!inSlab.empty()) {
        auto alloc = inSlab.getHead();
        inSlab.pop();
        XDCHECK(
            slabAlloc_.isMemoryInSlab(reinterpret_cast<void*>(alloc), slab));
        const auto idx = getAllocIdx(slab, reinterpret_cast<void*>(alloc));
        XDCHECK_LT(idx, allocState.size());
        allocState[idx] = true;
      }
    }); // alloc lock scope

    if (freeAllocs.empty()) {
      XDCHECK(notInSlab.empty());
      XDCHECK(inSlab.empty());
      break;
    }

    // Scan the copied free list outside of lock. We place allocs into either
    // 'inSlab' or 'notInSlab' to be dealt with next time we have the lock.
    // NOTE: we limit to kFreeAllocsPruneLimit iterations so we can periodically
    // return allocs from 'notInSlab' to 'freedAllocations_'.
    partitionFreeAllocs(slab, freeAllocs, inSlab, notInSlab);

    // Let other threads do some work since we will process lots of batches
    /* sleep override */ std::this_thread::sleep_for(
        std::chrono::microseconds(kFreeAllocsPruneSleepMicroSecs));
  } while (true);

  // Collect the list of active allocations
  std::vector<void*> activeAllocations;

  // If shutdown is in progress, undo everything we did above and return
  // empty active allocations
  if (shouldAbort) {
    lock_->lock_combine([&]() {
      if (!notInSlab.empty()) {
        freeAllocs.splice(std::move(notInSlab));
      }
      if (!inSlab.empty()) {
        freeAllocs.splice(std::move(inSlab));
      }
      freeListLocked(rootHash).splice(std::move(freeAllocs));
      if (rootHash != kNoRootHash) {
        refreshRootSpaceLocked(roots_.at(rootHash));
      }
    });
    return {shouldAbort, activeAllocations};
  }

  // reserve the maximum space for active allocations so we don't
  // malloc under the lock later
  activeAllocations.reserve(Slab::kSize / allocationSize_);
  lock_->lock_combine([&]() {
    const auto& allocState = getSlabReleaseAllocMapLocked(slab);

    // Iterating through a vector<bool>. Up to 65K iterations if
    // the alloc size is 64 bytes in a 4MB slab. This should be
    // done fast enough since we're iterating a vector.
    size_t offset = 0;
    for (const auto freed : allocState) {
      if (!freed) {
        activeAllocations.push_back(slab->memoryAtOffset(offset));
      }
      offset += allocationSize_;
    }
  }); // alloc lock scope

  return {shouldAbort, activeAllocations};
}

bool AllocationClass::allFreed(const Slab* slab) const {
  return lock_->lock_combine([this, slab]() {
    const auto it = slabReleaseAllocMap_.find(getSlabPtrValue(slab));
    if (it == slabReleaseAllocMap_.end()) {
      throw std::runtime_error(fmt::format(
          "Slab {} is not in the active slab release allocation map.",
          fmt::ptr(slab)));
    }

    const auto& allocState = it->second;
    for (const auto freed : allocState) {
      if (!freed) {
        return false;
      }
    }
    return true;
  });
}

void AllocationClass::waitUntilAllFreed(const Slab* slab) {
  util::Throttler t{util::Throttler::Config{
      1000, /* sleepTime. milliseconds */
      10,   /* sleepInterval. milliseconds */
  }};
  while (!allFreed(slab)) {
    if (t.throttle() && t.numThrottles() % 128) {
      XLOG(WARN, "still waiting for all slabs released");
    }
  }
}

void AllocationClass::restoreFreedAllocsLocked(const Slab* slab) {
  // The release alloc map is created unconditionally in startSlabRelease before
  // pruning and only erased on terminal paths, so it must exist while unwinding
  // an abort. getSlabReleaseAllocMapLocked throws if it is missing, surfacing a
  // corrupt release state rather than silently leaking the slab's freed allocs.
  const auto& allocState = getSlabReleaseAllocMapLocked(slab);
  const auto rootHash = slabAlloc_.getSlabHeader(slab)->getRootHash();
  auto& freeList = freeListLocked(rootHash);
  bool inserted = false;
  for (size_t idx = 0; idx < allocState.size(); idx++) {
    if (allocState[idx]) {
      auto alloc = getAllocForIdx(slab, idx);
      freeList.insert(*reinterpret_cast<FreeAlloc*>(alloc));
      inserted = true;
    }
  }
  if (inserted) {
    canAllocate_ = true;
    if (rootHash != kNoRootHash) {
      refreshRootSpaceLocked(roots_.at(rootHash));
    }
  }
}

void AllocationClass::abortSlabRelease(const SlabReleaseContext& context) {
  if (context.isReleased()) {
    throw std::invalid_argument(fmt::format("context is already released"));
  }
  auto slab = context.getSlab();
  const auto slabPtrVal = getSlabPtrValue(slab);
  auto header = slabAlloc_.getSlabHeader(slab);

  lock_->lock_combine([&]() {
    restoreFreedAllocsLocked(slab);
    slabReleaseAllocMap_.erase(slabPtrVal);
    allocatedSlabs_.push_back(const_cast<Slab*>(slab));
    restoreRootSlabLocked(const_cast<Slab*>(slab));
    // restore the classId and allocSize
    header->restoreClassAndUnmark(classId_, allocationSize_);
    --activeReleases_;
  });
}

void AllocationClass::completeSlabRelease(const SlabReleaseContext& context) {
  if (context.isReleased()) {
    // nothing to be done here since the slab is already released
    return;
  }

  auto slab = context.getSlab();
  auto header = slabAlloc_.getSlabHeader(slab);

  lock_->lock_combine([&]() {
    // slab header must be valid and marked for release
    if (header == nullptr || header->getClassId() != getId() ||
        !header->isMarkedForRelease()) {
      throw std::runtime_error(
          fmt::format("The slab at {} with header at {} is invalid",
                      fmt::ptr(slab), fmt::ptr(header)));
    }
  });

  // release the lock and check that all the allocs are freed back to the
  // allocator for this slab.
  // TODO consider completeSlabRelease not sleep forever and provide the
  // context back to the caller for the list of non-free allocations after
  // waiting for a while.
  waitUntilAllFreed(slab);

  const auto slabPtrVal = getSlabPtrValue(slab);
  lock_->lock_combine([&]() {
    slabReleaseAllocMap_.erase(slabPtrVal);

    const auto rootHash = header->getRootHash();
    header->clearClassAndUnmark();
    if (rootHash != kNoRootHash) {
      releaseRootSlabLocked(rootHash);
    }
    --activeReleases_;
    XDCHECK_GE(activeReleases_.load(), 0);
  });
}

void AllocationClass::checkSlabInRelease(const SlabReleaseContext& ctx,
                                         const void* memory) const {
  const auto* header = slabAlloc_.getSlabHeader(memory);
  if (header == nullptr || header->getClassId() != classId_) {
    throw std::invalid_argument(fmt::format(
        "trying to check memory {} (with ClassId {}), not belonging to this "
        "AllocationClass (ClassID {})",
        memory,
        header ? header->getClassId() : Slab::kInvalidClassId,
        classId_));
  }
  if (!header->isMarkedForRelease()) {
    throw std::invalid_argument(fmt::format(
        "trying whether memory at {} (with ClassID {}) is freed, but header is "
        "not marked for release",
        memory,
        header->getClassId()));
  }
  const auto* slab = slabAlloc_.getSlabForMemory(memory);
  if (slab != ctx.getSlab()) {
    throw std::invalid_argument(fmt::format(
        "trying to check memory {} (with ClassId {}), against an invalid slab "
        "release context (ClassID {})",
        memory,
        header ? header->getClassId() : Slab::kInvalidClassId,
        ctx.getClassId()));
  }
}

bool AllocationClass::isAllocFreedLocked(const SlabReleaseContext& /*ctx*/,
                                         void* memory) const {
  const auto* slab = slabAlloc_.getSlabForMemory(memory);
  const auto slabPtrVal = getSlabPtrValue(slab);
  const auto it = slabReleaseAllocMap_.find(slabPtrVal);

  // this should not happen
  if (it == slabReleaseAllocMap_.end()) {
    throw std::runtime_error(
        fmt::format("Invalid slabReleaseAllocMap "
                    "state when checking if memory is freed. Memory: {}",
                    memory));
  }

  const auto& allocState = it->second;
  const auto idx = getAllocIdx(slab, memory);
  return allocState[idx];
}

bool AllocationClass::isAllocFreed(const SlabReleaseContext& ctx,
                                   void* memory) const {
  checkSlabInRelease(ctx, memory);
  return lock_->lock_combine(
      [this, &ctx, memory]() { return isAllocFreedLocked(ctx, memory); });
}

void AllocationClass::processAllocForRelease(
    const SlabReleaseContext& ctx,
    void* memory,
    const std::function<void(void*)>& callback) const {
  checkSlabInRelease(ctx, memory);
  lock_->lock_combine([this, &ctx, memory, &callback]() {
    if (!isAllocFreedLocked(ctx, memory)) {
      callback(memory);
    }
  });
}

void AllocationClass::free(void* memory) {
  auto* header = slabAlloc_.getSlabHeader(memory);
  auto* slab = slabAlloc_.getSlabForMemory(memory);
  if (header == nullptr || header->getClassId() != classId_) {
    throw std::invalid_argument(fmt::format(
        "trying to free memory {} (with ClassId {}), not belonging to this "
        "AllocationClass (ClassId {})",
        memory, header ? header->getClassId() : Slab::kInvalidClassId,
        classId_));
  }

  const auto slabPtrVal = getSlabPtrValue(slab);
  lock_->lock_combine([this, header, slab, memory, slabPtrVal]() {
    // check under the lock we actually add the allocation back to the free list
    if (header->isMarkedForRelease()) {
      auto it = slabReleaseAllocMap_.find(slabPtrVal);

      // this should not happen.
      if (it == slabReleaseAllocMap_.end()) {
        throw std::runtime_error(fmt::format(
            "Invalid slabReleaseAllocMap "
            "state when attempting to free an allocation. Memory: {}",
            memory));
      }

      auto& allocState = it->second;
      const auto idx = getAllocIdx(slab, memory);
      if (allocState[idx]) {
        throw std::invalid_argument(
            fmt::format("Allocation {} is already marked as free", memory));
      }
      slabAlloc_.asanPoisonMemoryRegion(memory, allocationSize_);
      allocState[idx] = true;
      // the slab keeps its root until the release completes
      const auto releasingRoot = header->getRootHash();
      if (releasingRoot != kNoRootHash) {
        auto& st = roots_.at(releasingRoot);
        XDCHECK_GT(st.activeAllocs, 0u);
        --st.activeAllocs;
        XDCHECK_GT(header->getRootActiveAllocs(), 0u);
        header->decRootActiveAllocs();
      }
      return;
    }

    // TODO add checks here to ensure that we dont double free in debug mode.
    const auto rootHash = header->getRootHash();
    if (rootHash == kNoRootHash) {
      freedAllocations_.insert(*reinterpret_cast<FreeAlloc*>(memory));
    } else {
      auto& st = roots_.at(rootHash);
      st.freed.insert(*reinterpret_cast<FreeAlloc*>(memory));
      XDCHECK_GT(st.activeAllocs, 0u);
      --st.activeAllocs;
      XDCHECK_GT(header->getRootActiveAllocs(), 0u);
      header->decRootActiveAllocs();
      if (!reclaimIdleRootLocked(rootHash, st)) {
        refreshRootSpaceLocked(st);
      }
    }
    canAllocate_ = true;
  });
}

serialization::AllocationClassObject AllocationClass::saveState() const {
  if (!slabAlloc_.isRestorable()) {
    throw std::logic_error("The allocation class cannot be restored.");
  }
  if (activeReleases_ > 0) {
    throw std::logic_error(
        "Can not save state when there are active slab releases happening");
  }

  serialization::AllocationClassObject object;
  *object.classId() = classId_;
  *object.allocationSize() = allocationSize_;
  *object.currSlabIdx() = slabAlloc_.slabIdx(currSlab_);
  *object.currOffset() = currOffset_;
  for (auto slab : allocatedSlabs_) {
    object.allocatedSlabIdxs()->push_back(slabAlloc_.slabIdx(slab));
  }
  for (auto slab : freeSlabs_) {
    object.freeSlabIdxs()->push_back(slabAlloc_.slabIdx(slab));
  }
  *object.freedAllocationsObject() = freedAllocations_.saveState();
  *object.canAllocate() = canAllocate_;
  for (const auto& [rootHash, st] : roots_) {
    serialization::AllocationClassRootObject rootObject;
    *rootObject.rootHash() = static_cast<int64_t>(rootHash);
    *rootObject.currSlabIdx() = slabAlloc_.slabIdx(st.currSlab);
    *rootObject.currOffset() = st.currOffset;
    *rootObject.freedAllocationsObject() = st.freed.saveState();
    object.roots()->push_back(std::move(rootObject));
  }
  return object;
}

std::vector<AllocationClass::RootSlab> AllocationClass::getRootSlabs() const {
  return lock_->lock_combine([this]() {
    std::vector<RootSlab> slabs;
    slabs.reserve(roots_.size());
    for (const auto& [rootHash, st] : roots_) {
      if (!st.slabs.empty()) {
        slabs.push_back(
            RootSlab{rootHash, st.slabs.back(), st.numSlabs, st.lastSlabAtMs});
      }
    }
    return slabs;
  });
}

uint32_t AllocationClass::assignRootSlotLocked() {
  if (!freeRootSlots_.empty()) {
    const auto slot = *freeRootSlots_.begin();
    freeRootSlots_.erase(freeRootSlots_.begin());
    return slot;
  }
  return nextRootSlot_++;
}

void AllocationClass::releaseRootSlotLocked(uint32_t slot) {
  if (slot + 1 == nextRootSlot_) {
    // shrink past the free slots at the end, so the set stays small
    --nextRootSlot_;
    while (nextRootSlot_ > 0 && freeRootSlots_.erase(nextRootSlot_ - 1) > 0) {
      --nextRootSlot_;
    }
    return;
  }
  freeRootSlots_.insert(slot);
}

std::optional<uint32_t> AllocationClass::getRootSlot(uint64_t root) const {
  return lock_->lock_combine([this, root]() -> std::optional<uint32_t> {
    auto it = roots_.find(root);
    if (it == roots_.end()) {
      return std::nullopt;
    }
    return it->second.slot;
  });
}

Slab* AllocationClass::getRootSlabForRelease(uint64_t root) const {
  return lock_->lock_combine([this, root]() -> Slab* {
    auto it = roots_.find(root);
    if (it == roots_.end()) {
      return nullptr;
    }
    const auto& st = it->second;
    Slab* best = nullptr;
    uint32_t bestActive = 0;
    for (auto* slab : st.slabs) {
      if (slab == st.currSlab) {
        continue;
      }
      const auto active = slabAlloc_.getSlabHeader(slab)->getRootActiveAllocs();
      if (best == nullptr || active < bestActive) {
        best = slab;
        bestActive = active;
      }
    }
    if (best == nullptr && !st.slabs.empty()) {
      // only the slab it is carving from is left
      best = st.slabs.front();
    }
    return best;
  });
}

ACStats AllocationClass::getStats() const {
  return lock_->lock_combine([this]() -> ACStats {
    unsigned long long freeAllocsInCurrSlab =
        canAllocateFromCurrentSlabLocked()
            ? (Slab::kSize - currOffset_) / allocationSize_
            : 0;
    unsigned long long nFreedAllocs = freedAllocations_.size();
    for (const auto& [rootHash, st] : roots_) {
      nFreedAllocs += st.freed.size();
      if (canAllocateFromRootSlabLocked(st, allocationSize_)) {
        freeAllocsInCurrSlab += (Slab::kSize - st.currOffset) / allocationSize_;
      }
    }
    const unsigned long long perSlab = getAllocsPerSlab();
    const unsigned long long nSlabsAllocated = allocatedSlabs_.size();
    const unsigned long long nActiveAllocs =
        nSlabsAllocated * perSlab - nFreedAllocs - freeAllocsInCurrSlab;
    return {allocationSize_, perSlab,       nSlabsAllocated, freeSlabs_.size(),
            nFreedAllocs,    nActiveAllocs, isFull()};
  });
}

decltype(AllocationClass::slabReleaseAllocMap_)::iterator
AllocationClass::createSlabReleaseAllocMapLocked(const Slab* slab) {
  // Initialize slab free state
  // Each bit represents whether or not an alloc has already been freed
  const auto slabPtrVal = getSlabPtrValue(slab);
  std::vector<bool> allocState(getAllocsPerSlab(), false);
  const auto res =
      slabReleaseAllocMap_.insert({slabPtrVal, std::move(allocState)});
  if (!res.second) {
    // this should never happen. we must always be able to insert.
    throw std::runtime_error(fmt::format(
        "failed to insert allocState map for slab {}", fmt::ptr(slab)));
  }
  return res.first;
}

std::vector<bool>& AllocationClass::getSlabReleaseAllocMapLocked(
    const Slab* slab) {
  const auto slabPtrVal = getSlabPtrValue(slab);
  return slabReleaseAllocMap_.at(slabPtrVal);
}
