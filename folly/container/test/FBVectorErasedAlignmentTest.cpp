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

#include <folly/container/FBVectorErased.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <utility>

#include <folly/portability/GTest.h>

namespace {

template <typename T>
constexpr const auto& ops = folly::fbvector_erased_ops_for<T>;

template <typename T>
class RawVector {
 public:
  using Vector = folly::fbvector<T>;
  explicit RawVector(bool typedDestruction = false)
      : typedDestruction_(typedDestruction) {
    bytes_.fill(std::byte{0xa5});
  }
  RawVector(const RawVector&) = delete;
  RawVector& operator=(const RawVector&) = delete;
  ~RawVector() {
    if (live_) {
      if (typedDestruction_) {
        std::destroy_at(&typed());
      } else {
        ops<T>.destroy(object());
      }
    }
  }
  void* object() { return bytes_.data(); }
  const void* object() const { return bytes_.data(); }
  Vector& typed() { return *std::launder(static_cast<Vector*>(object())); }
  const Vector& typed() const {
    return *std::launder(static_cast<const Vector*>(object()));
  }
  void construct() {
    ops<T>.construct(object());
    live_ = true;
  }
  void constructTyped() {
    ::new (object()) Vector();
    live_ = true;
  }
  bool copyConstruct(const void* source) {
    live_ = ops<T>.copy_construct(object(), source);
    return live_;
  }
  void moveConstruct(void* source) {
    ops<T>.move_construct(object(), source);
    live_ = true;
  }
  void destroy() {
    ops<T>.destroy(object());
    live_ = false;
  }

 private:
  alignas(Vector) std::array<std::byte, sizeof(Vector)> bytes_;
  bool live_ = false;
  bool typedDestruction_;
};

template <std::size_t Alignment, std::size_t Padding>
// NOLINTNEXTLINE
struct alignas(Alignment) AlignedElement {
  static inline int live = 0;
  static inline int constructed = 0;
  static inline int destroyed = 0;
  int value;
  std::array<unsigned char, Padding> padding;
  AlignedElement* self = this;

  explicit AlignedElement(int v = 7) : value(v) {
    padding.fill(static_cast<unsigned char>(v));
    born();
  }
  AlignedElement(const AlignedElement& other)
      : value(other.value), padding(other.padding) {
    born();
  }
  AlignedElement(AlignedElement&& other) noexcept
      : value(other.value), padding(other.padding) {
    other.value = -1;
    other.padding.fill(0);
    born();
  }
  AlignedElement& operator=(const AlignedElement& other) {
    EXPECT_EQ(0, reinterpret_cast<std::uintptr_t>(this) % Alignment);
    value = other.value;
    padding = other.padding;
    return *this;
  }
  ~AlignedElement() {
    EXPECT_EQ(this, self);
    EXPECT_EQ(0, reinterpret_cast<std::uintptr_t>(this) % Alignment);
    --live;
    ++destroyed;
  }

 private:
  void born() {
    EXPECT_EQ(0, reinterpret_cast<std::uintptr_t>(this) % Alignment);
    ++live;
    ++constructed;
  }
};

using Aligned32 = AlignedElement<32, 3>;
using Aligned64 = AlignedElement<64, 5>;
using Aligned256 = AlignedElement<256, 769>;
using Aligned8192 = AlignedElement<8192, 11>;

static_assert(ops<Aligned32>.element_alignment() == 32);
static_assert(ops<Aligned64>.element_alignment() == 64);
static_assert(ops<Aligned256>.element_alignment() == 256);
static_assert(ops<Aligned8192>.element_alignment() == 8192);
static_assert(ops<Aligned32>.element_size() == sizeof(Aligned32));
static_assert(ops<Aligned64>.element_size() == sizeof(Aligned64));
static_assert(ops<Aligned256>.element_size() == sizeof(Aligned256));
static_assert(ops<Aligned8192>.element_size() == sizeof(Aligned8192));
static_assert(sizeof(Aligned256) > 256);
static_assert(alignof(Aligned8192) > 4096);

template <typename T>
void expectAlignment(const folly::fbvector<T>& v) {
  EXPECT_EQ(v.size(), ops<T>.size(&v));
  EXPECT_EQ(v.capacity(), ops<T>.capacity(&v));
  EXPECT_EQ(v.data(), ops<T>.data(static_cast<const void*>(&v)));
  if (v.data()) {
    EXPECT_EQ(0, reinterpret_cast<std::uintptr_t>(v.data()) % alignof(T));
    EXPECT_GE(v.capacity(), v.size());
  }
  for (const auto& element : v) {
    EXPECT_EQ(0, reinterpret_cast<std::uintptr_t>(&element) % alignof(T));
    EXPECT_EQ(&element, element.self);
  }
}

template <typename T>
void expectValue(const T& element, int value) {
  EXPECT_EQ(value, element.value);
  for (auto byte : element.padding) {
    EXPECT_EQ(static_cast<unsigned char>(value), byte);
  }
}

template <typename T>
class FBVectorErasedAlignmentTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, T::live);
    T::constructed = T::destroyed = 0;
  }
  void TearDown() override {
    EXPECT_EQ(0, T::live);
    EXPECT_EQ(T::constructed, T::destroyed);
  }
};

using AlignedTypes =
    testing::Types<Aligned32, Aligned64, Aligned256, Aligned8192>;
TYPED_TEST_SUITE(FBVectorErasedAlignmentTest, AlignedTypes);

TYPED_TEST(FBVectorErasedAlignmentTest, ErasedGrowthCopyShrinkAndDestruction) {
  using T = TypeParam;
  RawVector<T> v;
  v.construct();
  EXPECT_EQ(nullptr, ops<T>.data(v.object()));
  ops<T>.reserve(v.object(), 3);
  expectAlignment(v.typed());
  constexpr int values[] = {
      13,
      17,
      19,
  };
  for (auto value : values) {
    const T element(value);
    ASSERT_TRUE(ops<T>.append_copy(v.object(), &element));
    expectAlignment(v.typed());
    expectValue(v.typed().back(), value);
  }
  const auto capacity = v.typed().capacity();
  ops<T>.reserve(v.object(), capacity + 5);
  expectAlignment(v.typed());
  ASSERT_EQ(std::size(values), v.typed().size());
  for (std::size_t i = 0; i < std::size(values); ++i) {
    expectValue(v.typed()[i], values[i]);
  }
  ASSERT_TRUE(ops<T>.resize(v.object(), v.typed().capacity() + 2));
  expectAlignment(v.typed());
  expectValue(v.typed().back(), 7);
  ASSERT_TRUE(ops<T>.resize(v.object(), 3));
  RawVector<T> copy;
  ASSERT_TRUE(copy.copyConstruct(v.object()));
  expectAlignment(copy.typed());
  EXPECT_NE(copy.typed().data(), v.typed().data());
  for (std::size_t i = 0; i < std::size(values); ++i) {
    expectValue(copy.typed()[i], values[i]);
  }
  v.typed()[0].value = 23;
  EXPECT_EQ(13, copy.typed()[0].value);
  const auto beforeShrink = v.typed().capacity();
  ops<T>.shrink_to_fit(v.object());
  expectAlignment(v.typed());
  EXPECT_LE(v.typed().capacity(), beforeShrink);
  EXPECT_GE(v.typed().capacity(), 3);
  EXPECT_EQ(23, v.typed()[0].value);
  EXPECT_EQ(6, T::live);
  v.destroy();
  EXPECT_EQ(3, T::live);
  expectValue(copy.typed()[0], 13);
  copy.destroy();
  EXPECT_EQ(0, T::live);
}

TYPED_TEST(FBVectorErasedAlignmentTest, TypedAutomaticLifetimeAndErasedCopies) {
  using T = TypeParam;
  {
    folly::fbvector<T> v;
    v.emplace_back(29);
    expectAlignment(v);
    ops<T>.reserve(&v, v.capacity() + 5);
    expectAlignment(v);
    T element(31);
    ASSERT_TRUE(ops<T>.append_move(&v, &element));
    EXPECT_EQ(-1, element.value);
    expectAlignment(v);
    v.reserve(v.capacity() + 3);
    v.emplace_back(37);
    expectAlignment(v);
    expectValue(v.front(), 29);
    expectValue(v.back(), 37);
    {
      auto typedCopy = v;
      expectAlignment(typedCopy);
      ASSERT_EQ(3, typedCopy.size());
      expectValue(typedCopy.front(), 29);
      expectValue(typedCopy.back(), 37);
      EXPECT_NE(v.data(), typedCopy.data());
      ops<T>.reserve(&typedCopy, typedCopy.capacity() + 3);
      expectAlignment(typedCopy);
      ops<T>.clear(&typedCopy);
      typedCopy.emplace_back(101);
      expectAlignment(typedCopy);
      expectValue(typedCopy.front(), 101);
    }
    RawVector<T> copy(true);
    ASSERT_TRUE(copy.copyConstruct(&v));
    expectAlignment(copy.typed());
    copy.typed().emplace_back(41);
    ops<T>.reserve(copy.object(), copy.typed().capacity() + 2);
    expectAlignment(copy.typed());
    expectValue(copy.typed().front(), 29);
    expectValue(copy.typed().back(), 41);
    ops<T>.clear(&v);
    EXPECT_TRUE(v.empty());
    v.emplace_back(43);
    v.shrink_to_fit();
    expectAlignment(v);
    expectValue(v.front(), 43);
    ops<T>.clear(&v);
    ops<T>.shrink_to_fit(&v);
    EXPECT_EQ(nullptr, v.data());
    v.emplace_back(47);
    expectAlignment(v);
    ops<T>.shrink_to_fit(&v);
    expectValue(v.front(), 47);
    ASSERT_TRUE(ops<T>.assign_copy(copy.object(), &v));
    expectAlignment(copy.typed());
    expectValue(copy.typed().front(), 47);
    v.clear();
    v.emplace_back(53);
    ops<T>.assign_move(copy.object(), &v);
    expectAlignment(copy.typed());
    expectValue(copy.typed().front(), 53);
    ASSERT_EQ(1, v.size());
    expectValue(v.front(), 47);
    v.clear();
    v.emplace_back(59);
    ops<T>.assign_move(&v, copy.object());
    expectAlignment(v);
    expectValue(v.front(), 53);
    ASSERT_EQ(1, copy.typed().size());
    expectValue(copy.typed().front(), 59);
    EXPECT_EQ(3, T::live);
  }
  EXPECT_EQ(0, T::live);
}

TYPED_TEST(
    FBVectorErasedAlignmentTest, BothRawOwnershipDirectionsAndTransitions) {
  using T = TypeParam;
  RawVector<T> typedOwner;
  typedOwner.constructTyped();
  typedOwner.typed().emplace_back(61);
  ops<T>.reserve(typedOwner.object(), typedOwner.typed().capacity() + 4);
  expectAlignment(typedOwner.typed());
  RawVector<T> erasedOwner(true);
  erasedOwner.construct();
  ASSERT_TRUE(ops<T>.assign_copy(erasedOwner.object(), typedOwner.object()));
  erasedOwner.typed().emplace_back(67);
  expectAlignment(erasedOwner.typed());
  expectValue(erasedOwner.typed()[0], 61);
  expectValue(erasedOwner.typed()[1], 67);
  erasedOwner.typed().reserve(erasedOwner.typed().capacity() + 3);
  ops<T>.clear(erasedOwner.object());
  erasedOwner.typed().emplace_back(71);
  ops<T>.shrink_to_fit(erasedOwner.object());
  expectAlignment(erasedOwner.typed());
  expectValue(erasedOwner.typed().front(), 71);
  erasedOwner.typed().clear();
  ASSERT_TRUE(ops<T>.resize(erasedOwner.object(), 2));
  erasedOwner.typed().shrink_to_fit();
  expectAlignment(erasedOwner.typed());
  RawVector<T> moved;
  const auto data = erasedOwner.typed().data();
  moved.moveConstruct(erasedOwner.object());
  EXPECT_EQ(data, moved.typed().data());
  EXPECT_TRUE(erasedOwner.typed().empty());
  expectAlignment(moved.typed());
  expectValue(moved.typed()[0], 7);
  ops<T>.assign_move(typedOwner.object(), moved.object());
  EXPECT_EQ(data, typedOwner.typed().data());
  ASSERT_EQ(1, moved.typed().size());
  expectValue(moved.typed().front(), 61);
  moved.destroy();
  typedOwner.typed().emplace_back(73);
  ops<T>.reserve(typedOwner.object(), typedOwner.typed().capacity() + 4);
  expectAlignment(typedOwner.typed());
  expectValue(typedOwner.typed().back(), 73);
  typedOwner.destroy();
  EXPECT_EQ(0, T::live);
  erasedOwner.typed().emplace_back(79);
  expectAlignment(erasedOwner.typed());
  expectValue(erasedOwner.typed().front(), 79);
}

using FBVectorErasedPaddedAlignmentTest =
    FBVectorErasedAlignmentTest<Aligned256>;

TEST_F(FBVectorErasedPaddedAlignmentTest, LargeSelfAliasingCopyAndMoveAppend) {
  using T = Aligned256;
  constexpr bool full[] = {
      false,
      true,
  };
  for (bool forceGrowth : full) {
    RawVector<T> v;
    v.construct();
    ops<T>.reserve(v.object(), 3);
    ASSERT_TRUE(
        ops<T>.resize(v.object(), forceGrowth ? v.typed().capacity() : 2));
    v.typed()[1].value = 83;
    v.typed()[1].padding.fill(83);
    const auto size = v.typed().size();
    const auto capacity = v.typed().capacity();
    const auto data = v.typed().data();
    ASSERT_TRUE(ops<T>.append_copy(v.object(), &v.typed()[1]));
    expectAlignment(v.typed());
    EXPECT_EQ(size + 1, v.typed().size());
    expectValue(v.typed()[1], 83);
    expectValue(v.typed().back(), 83);
    if (forceGrowth) {
      EXPECT_GT(v.typed().capacity(), capacity);
    } else {
      EXPECT_EQ(data, v.typed().data());
    }
    v.typed().back().padding.fill(89);
    EXPECT_EQ(83, v.typed()[1].padding.back());
    EXPECT_EQ(static_cast<int>(size + 1), T::live);
  }
  for (bool forceGrowth : full) {
    RawVector<T> v;
    v.construct();
    ops<T>.reserve(v.object(), 3);
    ASSERT_TRUE(
        ops<T>.resize(v.object(), forceGrowth ? v.typed().capacity() : 2));
    v.typed()[1].value = 97;
    v.typed()[1].padding.fill(97);
    const auto size = v.typed().size();
    const auto capacity = v.typed().capacity();
    const auto data = v.typed().data();
    ASSERT_TRUE(ops<T>.append_move(v.object(), &v.typed()[1]));
    expectAlignment(v.typed());
    EXPECT_EQ(size + 1, v.typed().size());
    EXPECT_EQ(-1, v.typed()[1].value);
    for (auto byte : v.typed()[1].padding) {
      EXPECT_EQ(0, byte);
    }
    expectValue(v.typed().back(), 97);
    if (forceGrowth) {
      EXPECT_GT(v.typed().capacity(), capacity);
    } else {
      EXPECT_EQ(data, v.typed().data());
    }
    EXPECT_EQ(static_cast<int>(size + 1), T::live);
  }
}

} // namespace
