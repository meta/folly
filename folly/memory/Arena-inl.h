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

#ifndef FOLLY_ARENA_H_
#error This file may only be included from Arena.h
#endif

// Implementation of Arena.h functions

#include <folly/lang/SafeAssert.h>

namespace folly {

template <class Alloc>
void* Arena<Alloc>::allocateSlow(size_t size) {
  char* start;

  const bool large = size > minBlockSize();
  size_t allocSize;
  if (large) {
    if (!checked_add(&allocSize, size, headerSize<LargeBlock>())) {
      throw_exception<std::bad_alloc>();
    }
  } else {
    allocSize = blockGoodAllocSize();
  }
  if (sizeLimit_ != kNoSizeLimit &&
      (totalAllocatedSize_ >= sizeLimit_ ||
       allocSize > sizeLimit_ - totalAllocatedSize_)) {
    throw_exception<std::bad_alloc>();
  }

  if (large) {
    // Allocate a large block for this chunk only; don't change ptr_ and end_,
    // let them point into a normal block (or none, if they're null)
    void* mem = AllocTraits::allocate(alloc(), allocSize);
    auto blk = new (mem) LargeBlock(allocSize);
    start = align(blk->start());
    append(firstLargeBlock_, lastLargeBlock_, blk, blk);
  } else {
    // Allocate a normal sized block and carve out size bytes from it
    // Will allocate more than size bytes if convenient
    // (via ArenaAllocatorTraits::goodSize()) as we'll try to pack small
    // allocations in this block.
    void* mem = AllocTraits::allocate(alloc(), allocSize);
    auto blk = new (mem) Block();
    start = align(blk->start());
    append(firstBlock_, lastBlock_, blk, blk);
    currentBlock_ = blk;
    ptr_ = start + size;
    end_ = static_cast<char*>(mem) + allocSize;
    assert(ptr_ <= end_);
  }

  totalAllocatedSize_ += allocSize;
  return start;
}

template <class Alloc>
void Arena<Alloc>::merge(Arena<Alloc>&& other) {
  FOLLY_SAFE_CHECK(
      blockGoodAllocSize() == other.blockGoodAllocSize(),
      "cannot merge arenas of different minBlockSize");
  // The blocks move to this arena, which later frees them through its own
  // allocator. That is only the allocator they came from when the two
  // allocators are equal.
  FOLLY_SAFE_CHECK(
      alloc() == other.alloc(), "cannot merge arenas of different allocators");
  // Put the other arena's blocks in front of ours, which keeps them out of
  // reach of canReuseExistingBlock(). Without blocks of our own, they are all
  // in use, so the last one becomes current.
  if (other.firstBlock_) {
    append(other.firstBlock_, other.lastBlock_, firstBlock_, lastBlock_);
    firstBlock_ = other.firstBlock_;
    lastBlock_ = other.lastBlock_;
    if (!currentBlock_) {
      currentBlock_ = lastBlock_;
    }
  }
  append(
      other.firstLargeBlock_,
      other.lastLargeBlock_,
      firstLargeBlock_,
      lastLargeBlock_);
  firstLargeBlock_ = other.firstLargeBlock_;
  lastLargeBlock_ = other.lastLargeBlock_;
  other.firstBlock_ = other.lastBlock_ = other.currentBlock_ = nullptr;
  other.firstLargeBlock_ = other.lastLargeBlock_ = nullptr;
  other.ptr_ = other.end_ = nullptr;
  totalAllocatedSize_ += other.totalAllocatedSize_;
  other.totalAllocatedSize_ = 0;
  bytesUsed_ += other.bytesUsed_;
  other.bytesUsed_ = 0;
}
} // namespace folly
