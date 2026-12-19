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

#pragma once

#include <atomic>
#include <cstring>
#include <new>
#include <type_traits>

#include <folly/lang/Bits.h>
#include <folly/synchronization/AtomicRef.h>

#include <glog/logging.h>

namespace folly {

/// SingleWriterFixedHashMap:
///
/// Minimal single-writer fixed hash map implementation that supports:
/// - Copy construction with optional capacity expansion.
/// - Concurrent read-only lookup.
/// - Concurrent read-only iteration.
///
/// Assumes that higher level code:
/// - Checks availability of empty slots before calling insert
/// - Manages expansion and/or cleanup of tombstones
/// - Ensures no concurrent mutations to the copy constructor argument
///
/// Notes on algorithm:
/// - Tombstones are used to mark previously occupied slots.
/// - A slot with a tombstone can only be reused for the same key. The
///   reason for that is to enforce that once a key occupies a slot,
///   that key cannot use any other slot for the lifetime of the
///   map. This is to guarantee that when readers iterate over the map
///   they do not encounter any key more than once.
///
/// Writer-only operations:
/// - insert()
/// - erase()
/// - used()
/// - available()
///
/// This implementation guarantees that a copy from a map with
/// tombstones will have at least one available empty element.
///
template <typename Key, typename Value>
class SingleWriterFixedHashMap {
  static_assert(
      std::atomic<Value>::is_always_lock_free,
      "This implementation depends on having fast atomic "
      "data-race-free loads and stores of Value type.");
  static_assert(
      std::is_trivial<Key>::value,
      "This implementation depends on using a single key instance "
      "for all insert and erase operations. The reason is to allow "
      "readers to read keys data-race-free concurrently with possible "
      "concurrent insert and erase operations on the keys.");

  enum class State : uint8_t { EMPTY, VALID, TOMBSTONE };

  struct ElemLayout {
    Key key;
    alignas(std::atomic<State>) State state;
    alignas(std::atomic<Value>) Value value;
  };

  // Align power-of-two slots to their size without increasing the stride.
  static constexpr size_t kElemAlignment = folly::isPowTwo(sizeof(ElemLayout))
      ? sizeof(ElemLayout)
      : alignof(ElemLayout);

  /// Elem
  class alignas(kElemAlignment) Elem {
    ElemLayout data_;

   public:
    FOLLY_ALWAYS_INLINE State state() const {
      return folly::atomic_ref(data_.state).load(std::memory_order_acquire);
    }

    FOLLY_ALWAYS_INLINE bool valid() const { return state() == State::VALID; }

    FOLLY_ALWAYS_INLINE Key key() const { return data_.key; }

    FOLLY_ALWAYS_INLINE Value value() const {
      return folly::atomic_ref(data_.value).load(std::memory_order_relaxed);
    }

    void setKey(Key key) { data_.key = key; }

    void setValue(Value value) {
      folly::atomic_ref(data_.value).store(value, std::memory_order_relaxed);
    }

    void setValid() {
      folly::atomic_ref(data_.state)
          .store(State::VALID, std::memory_order_release);
    }

    void erase() {
      folly::atomic_ref(data_.state)
          .store(State::TOMBSTONE, std::memory_order_release);
    }
  }; // Elem

  static_assert(sizeof(Elem) == sizeof(ElemLayout));

  static_assert(std::is_trivially_default_constructible_v<Elem>);
  static_assert(std::is_trivially_copyable_v<Elem>);
  // clearElem() relies on zeroed memory being EMPTY.
  static_assert(static_cast<uint8_t>(State::EMPTY) == 0);

  // Maximum capacity that fits in inline storage.
  static constexpr size_t kInlineCapacity = 4;

  size_t capacity_;
  size_t used_{0};
  std::atomic<size_t> size_{0};
  Elem* elem_{nullptr};
  alignas(Elem) unsigned char inlineStorage_[kInlineCapacity * sizeof(Elem)];

 public:
  class Iterator;

  static constexpr size_t elemSize() noexcept { return sizeof(Elem); }

  static constexpr size_t elemAlignment() noexcept { return alignof(Elem); }

  explicit SingleWriterFixedHashMap(size_t capacity)
      : capacity_(folly::nextPowTwo(capacity)) {}

  explicit SingleWriterFixedHashMap(
      size_t capacity, const SingleWriterFixedHashMap& o)
      : capacity_(
            folly::nextPowTwo(capacity > o.size() ? capacity : o.size())) {
    if (o.empty()) {
      return;
    }
    allocElem();
    if (capacity_ == o.capacity_ &&
        (o.used_ < o.capacity_ || o.size() == o.capacity_)) {
      std::memcpy(
          static_cast<void*>(elem_),
          static_cast<const void*>(o.elem_),
          capacity_ * sizeof(Elem));
      used_ = o.used_;
      setSize(o.size());
      return;
    }
    clearElem();
    for (size_t i = 0; i < o.capacity_; ++i) {
      Elem& e = o.elem_[i];
      if (e.valid()) {
        insert(e.key(), e.value());
      }
    }
  }

  // elem_ may point into inlineStorage_, so instances are not relocatable.
  SingleWriterFixedHashMap(const SingleWriterFixedHashMap&) = delete;
  SingleWriterFixedHashMap(SingleWriterFixedHashMap&&) = delete;
  SingleWriterFixedHashMap& operator=(const SingleWriterFixedHashMap&) = delete;
  SingleWriterFixedHashMap& operator=(SingleWriterFixedHashMap&&) = delete;

  ~SingleWriterFixedHashMap() {
    if (capacity_ > kInlineCapacity) {
      delete[] elem_;
    }
  }

  FOLLY_ALWAYS_INLINE Iterator begin() const {
    return empty() ? end() : Iterator(*this);
  }

  FOLLY_ALWAYS_INLINE Iterator end() const {
    return Iterator(*this, capacity_);
  }

  size_t capacity() const { return capacity_; }

  /* not data-race-free, to be called only by the single writer */
  size_t used() const { return used_; }

  /* not-data race-free, to be called only by the single writer */
  size_t available() const { return capacity_ - used_; }

  /* data-race-free, can be called by readers */
  FOLLY_ALWAYS_INLINE size_t size() const {
    return size_.load(std::memory_order_acquire);
  }

  FOLLY_ALWAYS_INLINE bool empty() const { return size() == 0; }

  bool insert(Key key, Value value) {
    if (!elem_) {
      initElem();
    }
    DCHECK_LT(used_, capacity_);
    size_t index = hash(key);
    auto attempts = capacity_;
    size_t mask = capacity_ - 1;
    while (attempts--) {
      Elem& e = elem_[index];
      auto state = e.state();
      if (state == State::VALID) {
        if (e.key() == key) {
          return false;
        }
      } else if (
          state == State::EMPTY ||
          (state == State::TOMBSTONE && e.key() == key)) {
        if (state == State::EMPTY) {
          e.setKey(key);
          ++used_;
          DCHECK_LE(used_, capacity_);
        }
        e.setValue(value);
        e.setValid();
        setSize(size() + 1);
        DCHECK_LE(size(), used_);
        return true;
      }
      index = (index + 1) & mask;
    }
    CHECK(false) << "No available slots";
    folly::assume_unreachable();
  }

  void erase(Iterator& it) {
    DCHECK_NE(it, end());
    Elem& e = elem_[it.index_];
    erase_internal(e);
  }

  bool erase(Key key) {
    size_t index = writer_find(key);
    if (index == capacity_) {
      return false;
    }
    Elem& e = elem_[index];
    erase_internal(e);
    return true;
  }

  FOLLY_ALWAYS_INLINE Iterator find(Key key) const {
    size_t index = reader_find(key);
    return Iterator(*this, index);
  }

  FOLLY_ALWAYS_INLINE bool contains(Key key) const {
    return reader_find(key) < capacity_;
  }

 private:
  void initElem() {
    allocElem();
    clearElem();
  }

  void allocElem() {
    if (capacity_ > kInlineCapacity) {
      elem_ = new Elem[capacity_];
      return;
    }
    auto* storage = reinterpret_cast<Elem*>(inlineStorage_);
    for (size_t i = 0; i < capacity_; ++i) {
      ::new (static_cast<void*>(storage + i)) Elem;
    }
    elem_ = std::launder(storage);
  }

  void clearElem() {
    std::memset(static_cast<void*>(elem_), 0, capacity_ * sizeof(Elem));
  }

  FOLLY_ALWAYS_INLINE size_t hash(Key key) const {
    size_t mask = capacity_ - 1;
    size_t index = std::hash<Key>()(key) & mask;
    DCHECK_LT(index, capacity_);
    return index;
  }

  void setSize(size_t size) { size_.store(size, std::memory_order_release); }

  FOLLY_ALWAYS_INLINE size_t reader_find(Key key) const {
    return find_internal(key);
  }

  size_t writer_find(Key key) { return find_internal(key); }

  FOLLY_ALWAYS_INLINE size_t find_internal(Key key) const {
    if (!empty()) {
      size_t index = hash(key);
      auto attempts = capacity_;
      size_t mask = capacity_ - 1;
      while (attempts--) {
        Elem& e = elem_[index];
        auto state = e.state();
        if (state == State::VALID && e.key() == key) {
          return index;
        }
        if (state == State::EMPTY) {
          break;
        }
        index = (index + 1) & mask;
      }
    }
    return capacity_;
  }

  void erase_internal(Elem& e) {
    e.erase();
    DCHECK_GT(size(), 0);
    setSize(size() - 1);
  }

 public:
  /// Iterator
  class Iterator {
    Elem* elem_;
    size_t capacity_;
    size_t index_;

   public:
    FOLLY_ALWAYS_INLINE Key key() const {
      DCHECK_LT(index_, capacity_);
      Elem& e = elem_[index_];
      return e.key();
    }

    FOLLY_ALWAYS_INLINE Value value() const {
      DCHECK_LT(index_, capacity_);
      Elem& e = elem_[index_];
      return e.value();
    }

    FOLLY_ALWAYS_INLINE Iterator& operator++() {
      DCHECK_LT(index_, capacity_);
      ++index_;
      next();
      return *this;
    }

    FOLLY_ALWAYS_INLINE bool operator==(const Iterator& o) const {
      DCHECK(elem_ == o.elem_ || elem_ == nullptr || o.elem_ == nullptr);
      DCHECK_EQ(capacity_, o.capacity_);
      DCHECK_LE(index_, capacity_);
      return index_ == o.index_;
    }

   private:
    friend class SingleWriterFixedHashMap;

    explicit Iterator(const SingleWriterFixedHashMap& m, size_t i = 0)
        : elem_(i == m.capacity_ ? nullptr : m.elem_),
          capacity_(m.capacity_),
          index_(i) {
      if (index_ < capacity_) {
        next();
      }
    }

    FOLLY_ALWAYS_INLINE void next() {
      while (index_ < capacity_ && !elem_[index_].valid()) {
        ++index_;
      }
    }
  }; // Iterator
}; // SingleWriterFixedHashMap

} // namespace folly
