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
#include <concepts>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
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
  const auto& bytes() const { return bytes_; }
  Vector& typed() { return *std::launder(static_cast<Vector*>(object())); }
  const Vector& typed() const {
    return *std::launder(static_cast<const Vector*>(object()));
  }
  void construct() {
    ops<T>.construct(object());
    live_ = true;
  }
  template <typename... Args>
  void constructTyped(Args&&... args) {
    ::new (object()) Vector(std::forward<Args>(args)...);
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

struct ConstructionError : std::runtime_error {
  ConstructionError() : std::runtime_error("element construction failed") {}
};

// NOLINTNEXTLINE
struct Tracked {
  static inline int live = 0;
  static inline int constructed = 0;
  static inline int destroyed = 0;
  static inline int copies = 0;
  static inline int moves = 0;
  static inline int assigns = 0;
  static inline int defaultsLeft = -1;
  static inline int copiesLeft = -1;
  static inline int movesLeft = -1;
  static inline int assignsLeft = -1;

  int value;
  Tracked* self = this;
  std::unique_ptr<int> payload;

  static void check(int& left) {
    if (left == 0) {
      throw ConstructionError();
    }
    if (left > 0) {
      --left;
    }
  }
  void born() {
    ++live;
    ++constructed;
  }
  Tracked() : value(17) {
    check(defaultsLeft);
    payload = std::make_unique<int>(value);
    born();
  }
  explicit Tracked(int v) : value(v), payload(std::make_unique<int>(v)) {
    born();
  }
  Tracked(const Tracked& other) : value(other.value) {
    check(copiesLeft);
    if (other.payload) {
      payload = std::make_unique<int>(*other.payload);
    }
    ++copies;
    born();
  }
  // NOLINTNEXTLINE
  Tracked(Tracked&& other) : value(other.value) {
    check(movesLeft);
    payload = std::move(other.payload);
    other.value = -1;
    ++moves;
    born();
  }
  Tracked& operator=(const Tracked& other) {
    check(assignsLeft);
    value = other.value;
    payload = other.payload ? std::make_unique<int>(*other.payload) : nullptr;
    ++assigns;
    return *this;
  }
  ~Tracked() {
    EXPECT_EQ(this, self);
    --live;
    ++destroyed;
  }
};

// NOLINTNEXTLINE
struct CopyOnly {
  int value;
  explicit CopyOnly(int v) : value(v) {}
  CopyOnly(const CopyOnly& other) : value(other.value) {}
  CopyOnly(CopyOnly&&) = delete;
  ~CopyOnly() {}
};

struct NoDefault {
  int value;
  NoDefault() = delete;
  explicit NoDefault(int v) : value(v) {}
};

// NOLINTNEXTLINE
struct Immobile {
  static inline int live = 0;
  int value = 23;
  Immobile() { ++live; }
  Immobile(const Immobile&) = delete;
  Immobile(Immobile&&) = delete;
  ~Immobile() { --live; }
};

// NOLINTNEXTLINE
struct ThrowingMoveOnly {
  static inline int live = 0;
  static inline int destroyed = 0;
  static inline int movesLeft = -1;
  int value;
  explicit ThrowingMoveOnly(int v) : value(v) { ++live; }
  ThrowingMoveOnly(const ThrowingMoveOnly&) = delete;
  // NOLINTNEXTLINE
  ThrowingMoveOnly(ThrowingMoveOnly&& other) : value(other.value) {
    Tracked::check(movesLeft);
    other.value = -1;
    ++live;
  }
  ~ThrowingMoveOnly() {
    --live;
    ++destroyed;
  }
};

// NOLINTNEXTLINE
struct NothrowMovable {
  static inline int live = 0;
  static inline int copies = 0;
  static inline int moves = 0;
  int value;
  NothrowMovable* self = this;
  explicit NothrowMovable(int v) : value(v) { ++live; }
  NothrowMovable(const NothrowMovable& other) : value(other.value) {
    ++copies;
    ++live;
  }
  NothrowMovable(NothrowMovable&& other) noexcept
      : value(std::exchange(other.value, -1)) {
    ++moves;
    ++live;
  }
  ~NothrowMovable() {
    EXPECT_EQ(this, self);
    --live;
  }
};

// NOLINTNEXTLINE
struct RelocatableOwner {
  using IsRelocatable = std::true_type;
  static inline int moves = 0;
  static inline int destroyed = 0;
  std::unique_ptr<Tracked> payload;
  explicit RelocatableOwner(int value)
      : payload(std::make_unique<Tracked>(value)) {}
  RelocatableOwner(const RelocatableOwner&) = delete;
  RelocatableOwner(RelocatableOwner&& other) noexcept
      : payload(std::move(other.payload)) {
    ++moves;
  }
  ~RelocatableOwner() { ++destroyed; }
};

struct ThreeBytes {
  unsigned char bytes[3];
};

struct MemberOwner {
  int value;
  void method() {}
};
using DataMember = int MemberOwner::*;
using FunctionMember = void (MemberOwner::*)();

static_assert(ops<int>.element_size() == sizeof(int));
static_assert(ops<int>.element_alignment() == alignof(int));
static_assert(ops<int>.can_resize());
static_assert(ops<int>.can_copy_construct());
static_assert(ops<int>.can_append_move());
static_assert(ops<Tracked>.element_size() == sizeof(Tracked));
static_assert(ops<Tracked>.element_alignment() == alignof(Tracked));
static_assert(ops<Tracked>.can_assign_copy());
static_assert(!folly::IsRelocatable<Tracked>::value);
static_assert(!std::is_trivially_destructible_v<Tracked>);
static_assert(!ops<CopyOnly>.can_resize());
static_assert(ops<CopyOnly>.can_copy_construct());
static_assert(!ops<CopyOnly>.can_assign_copy());
static_assert(!ops<CopyOnly>.can_append_move());
static_assert(!ops<NoDefault>.can_resize());
static_assert(!ops<Immobile>.can_resize());
static_assert(!ops<Immobile>.can_copy_construct());
static_assert(!ops<Immobile>.can_append_move());
static_assert(!folly::IsRelocatable<Immobile>::value);
static_assert(!ops<std::unique_ptr<int>>.can_copy_construct());
static_assert(ops<std::unique_ptr<int>>.can_append_move());
static_assert(folly::IsRelocatable<RelocatableOwner>::value);
static_assert(!std::is_trivially_copyable_v<RelocatableOwner>);
static_assert(!folly::IsRelocatable<NothrowMovable>::value);
static_assert(std::is_nothrow_move_constructible_v<NothrowMovable>);
static_assert(!ops<ThrowingMoveOnly>.can_resize());
static_assert(!ops<ThrowingMoveOnly>.can_copy_construct());
static_assert(ops<ThrowingMoveOnly>.can_append_move());
static_assert(sizeof(ThreeBytes) == 3);
static_assert(ops<ThreeBytes>.element_size() == 3);
static_assert(ops<DataMember>.can_resize());
static_assert(ops<FunctionMember>.can_resize());
static_assert(
    sizeof(folly::fbvector_erased_ops) ==
    (sizeof(std::size_t) == 8 ? 2 : 3) * sizeof(void*));

class FBVectorErasedTrackedTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, Tracked::live);
    Tracked::constructed = Tracked::destroyed = 0;
    Tracked::copies = Tracked::moves = Tracked::assigns = 0;
    Tracked::defaultsLeft = Tracked::copiesLeft = Tracked::movesLeft =
        Tracked::assignsLeft = -1;
  }
  void TearDown() override {
    EXPECT_EQ(0, Tracked::live);
    EXPECT_EQ(Tracked::constructed, Tracked::destroyed);
    Tracked::defaultsLeft = Tracked::copiesLeft = Tracked::movesLeft =
        Tracked::assignsLeft = -1;
  }
};

TEST(FBVectorErased, ConstructPoisonedStorageAndBothDataOverloads) {
  RawVector<int> v;
  v.construct();
  const auto& cv = v;
  EXPECT_EQ(0, ops<int>.size(cv.object()));
  EXPECT_EQ(0, ops<int>.capacity(cv.object()));
  EXPECT_EQ(nullptr, ops<int>.data(v.object()));
  EXPECT_EQ(nullptr, ops<int>.data(cv.object()));
  EXPECT_TRUE(v.typed().empty());
  ops<int>.reserve(v.object(), 7);
  EXPECT_GE(ops<int>.capacity(cv.object()), 7);
  EXPECT_EQ(v.typed().data(), ops<int>.data(v.object()));
  EXPECT_EQ(cv.typed().data(), ops<int>.data(cv.object()));
  v.destroy();
  v.construct();
  EXPECT_EQ(nullptr, ops<int>.data(v.object()));
  EXPECT_EQ(0, ops<int>.size(v.object()));
}

TEST(FBVectorErased, TagConstructedDescriptorSharesVectors) {
  constexpr folly::fbvector_erased_ops local{folly::tag<std::string>};
  RawVector<std::string> v;
  v.construct();
  const std::string value(32, 'x');
  EXPECT_TRUE(local.append_copy(v.object(), &value));
  EXPECT_EQ(1, ops<std::string>.size(v.object()));
  EXPECT_EQ(value, v.typed()[0]);
}

template <typename T>
void expectAppendGrowthMatchesFbvector(const T& value, std::size_t count) {
  folly::fbvector<T> native;
  RawVector<T> erased;
  erased.construct();
  for (std::size_t i = 0; i < count; ++i) {
    native.push_back(value);
    ASSERT_TRUE(ops<T>.append_copy(erased.object(), &value));
    ASSERT_EQ(native.capacity(), erased.typed().capacity()) << i;
  }
}

TEST(FBVectorErased, AppendGrowthMatchesFbvector) {
  expectAppendGrowthMatchesFbvector(7, 200);
  expectAppendGrowthMatchesFbvector(std::string(40, 'x'), 100);
  expectAppendGrowthMatchesFbvector(ThreeBytes{{1, 2, 3}}, 300);
  expectAppendGrowthMatchesFbvector(std::array<char, 100>{}, 30);
}

TEST(FBVectorErased, ResizeGrowthMatchesFbvector) {
  folly::fbvector<int> native;
  RawVector<int> erased;
  erased.construct();
  constexpr std::size_t sizes[] = {1, 2, 3, 17, 18, 100, 101, 90, 300};
  for (auto size : sizes) {
    native.resize(size);
    ASSERT_TRUE(ops<int>.resize(erased.object(), size));
    EXPECT_EQ(native.capacity(), erased.typed().capacity()) << size;
  }
}

TEST(FBVectorErased, ReserveResizeClearAndShrink) {
  RawVector<int> v;
  v.construct();
  ops<int>.reserve(v.object(), 0);
  EXPECT_EQ(nullptr, ops<int>.data(v.object()));
  ops<int>.clear(v.object());
  ops<int>.shrink_to_fit(v.object());
  EXPECT_EQ(0, ops<int>.capacity(v.object()));
  ops<int>.reserve(v.object(), 64);
  const auto capacity = ops<int>.capacity(v.object());
  const auto data = ops<int>.data(v.object());
  constexpr std::size_t requests[] = {
      0,
      1,
      64,
  };
  for (auto request : requests) {
    ops<int>.reserve(v.object(), request);
    EXPECT_EQ(data, ops<int>.data(v.object()));
    EXPECT_EQ(capacity, ops<int>.capacity(v.object()));
    EXPECT_EQ(0, ops<int>.size(v.object()));
  }
  ASSERT_TRUE(ops<int>.resize(v.object(), 3));
  EXPECT_EQ((folly::fbvector<int>{0, 0, 0}), v.typed());
  v.typed()[0] = 19;
  ASSERT_TRUE(ops<int>.resize(v.object(), 3));
  EXPECT_EQ(19, v.typed()[0]);
  ASSERT_TRUE(ops<int>.resize(v.object(), 1));
  EXPECT_EQ((folly::fbvector<int>{19}), v.typed());
  ASSERT_TRUE(ops<int>.resize(v.object(), capacity + 3));
  EXPECT_EQ(19, v.typed().front());
  for (std::size_t i = 1; i < v.typed().size(); ++i) {
    EXPECT_EQ(0, v.typed()[i]);
  }
  ASSERT_TRUE(ops<int>.resize(v.object(), 2));
  const auto beforeShrink = ops<int>.capacity(v.object());
  ops<int>.shrink_to_fit(v.object());
  EXPECT_GE(ops<int>.capacity(v.object()), 2);
  EXPECT_LE(ops<int>.capacity(v.object()), beforeShrink);
  EXPECT_EQ((folly::fbvector<int>{19, 0}), v.typed());
  const auto retainedCapacity = ops<int>.capacity(v.object());
  const auto retainedData = ops<int>.data(v.object());
  ops<int>.clear(v.object());
  ops<int>.clear(v.object());
  EXPECT_EQ(0, ops<int>.size(v.object()));
  EXPECT_EQ(retainedCapacity, ops<int>.capacity(v.object()));
  EXPECT_EQ(retainedData, ops<int>.data(v.object()));
  ops<int>.shrink_to_fit(v.object());
  EXPECT_EQ(0, ops<int>.capacity(v.object()));
  EXPECT_EQ(nullptr, ops<int>.data(v.object()));
}

TEST(FBVectorErased, CapacityOverflowPropagatesWithoutMutation) {
  RawVector<int> v;
  v.construct();
  const int value = 29;
  ASSERT_TRUE(ops<int>.append_copy(v.object(), &value));
  const auto data = ops<int>.data(v.object());
  const auto capacity = ops<int>.capacity(v.object());
  EXPECT_THROW(
      ops<int>.reserve(v.object(), std::numeric_limits<std::size_t>::max()),
      std::length_error);
  EXPECT_THROW(
      ops<int>.resize(v.object(), std::numeric_limits<std::size_t>::max()),
      std::length_error);
  EXPECT_EQ(data, ops<int>.data(v.object()));
  EXPECT_EQ(capacity, ops<int>.capacity(v.object()));
  EXPECT_EQ((folly::fbvector<int>{29}), v.typed());
}

TEST_F(
    FBVectorErasedTrackedTest, ResizeClearAndDestroyEndEveryElementLifetime) {
  RawVector<Tracked> v;
  v.construct();
  ops<Tracked>.reserve(v.object(), 8);
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 4));
  EXPECT_EQ(4, Tracked::live);
  const auto constructed = Tracked::constructed;
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 4));
  EXPECT_EQ(constructed, Tracked::constructed);
  EXPECT_EQ(0, Tracked::destroyed);
  for (const auto& element : v.typed()) {
    EXPECT_EQ(17, element.value);
    ASSERT_NE(nullptr, element.payload);
    EXPECT_EQ(17, *element.payload);
  }
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 2));
  EXPECT_EQ(2, Tracked::live);
  EXPECT_EQ(2, Tracked::destroyed);
  ops<Tracked>.clear(v.object());
  EXPECT_EQ(0, Tracked::live);
  EXPECT_EQ(4, Tracked::destroyed);
  ops<Tracked>.clear(v.object());
  EXPECT_EQ(4, Tracked::destroyed);
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 3));
  EXPECT_EQ(3, Tracked::live);
  v.destroy();
  EXPECT_EQ(0, Tracked::live);
  EXPECT_EQ(7, Tracked::destroyed);
  v.construct();
  EXPECT_TRUE(v.typed().empty());
}

TEST_F(FBVectorErasedTrackedTest, CopyConstructionAndAssignmentAreIndependent) {
  RawVector<Tracked> source;
  source.construct();
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 3));
  source.typed()[1].value = 41;
  *source.typed()[1].payload = 43;
  RawVector<Tracked> copy;
  ASSERT_TRUE(copy.copyConstruct(source.object()));
  EXPECT_EQ(6, Tracked::live);
  EXPECT_NE(source.typed().data(), copy.typed().data());
  EXPECT_EQ(41, copy.typed()[1].value);
  EXPECT_EQ(43, *copy.typed()[1].payload);
  EXPECT_NE(source.typed()[1].payload.get(), copy.typed()[1].payload.get());
  copy.typed()[1].value = 47;
  *copy.typed()[1].payload = 53;
  EXPECT_EQ(41, source.typed()[1].value);
  EXPECT_EQ(43, *source.typed()[1].payload);
  RawVector<Tracked> assigned;
  assigned.construct();
  ASSERT_TRUE(ops<Tracked>.assign_copy(assigned.object(), source.object()));
  ASSERT_EQ(3, assigned.typed().size());
  EXPECT_EQ(41, assigned.typed()[1].value);
  const auto destroyed = Tracked::destroyed;
  const auto assigns = Tracked::assigns;
  ASSERT_TRUE(ops<Tracked>.assign_copy(assigned.object(), copy.object()));
  EXPECT_EQ(destroyed, Tracked::destroyed);
  EXPECT_EQ(assigns + 3, Tracked::assigns);
  EXPECT_EQ(47, assigned.typed()[1].value);
  EXPECT_NE(copy.typed()[1].payload.get(), assigned.typed()[1].payload.get());
  const auto data = assigned.typed().data();
  const auto copies = Tracked::copies;
  ASSERT_TRUE(ops<Tracked>.assign_copy(assigned.object(), assigned.object()));
  EXPECT_EQ(data, assigned.typed().data());
  EXPECT_EQ(copies, Tracked::copies);
  EXPECT_EQ(47, assigned.typed()[1].value);
  ops<Tracked>.clear(source.object());
  EXPECT_EQ(47, assigned.typed()[1].value);
  EXPECT_EQ(53, *copy.typed()[1].payload);
}

TEST_F(FBVectorErasedTrackedTest, EmptyCopyConstructionAndAssignment) {
  RawVector<Tracked> empty;
  empty.construct();
  RawVector<Tracked> unreservedCopy;
  ASSERT_TRUE(unreservedCopy.copyConstruct(empty.object()));
  EXPECT_TRUE(unreservedCopy.typed().empty());
  EXPECT_EQ(nullptr, ops<Tracked>.data(unreservedCopy.object()));
  ASSERT_TRUE(ops<Tracked>.assign_copy(empty.object(), empty.object()));
  EXPECT_EQ(nullptr, ops<Tracked>.data(empty.object()));
  ops<Tracked>.reserve(empty.object(), 5);
  RawVector<Tracked> copy;
  ASSERT_TRUE(copy.copyConstruct(empty.object()));
  EXPECT_TRUE(copy.typed().empty());
  EXPECT_EQ(0, Tracked::live);
  RawVector<Tracked> assigned;
  assigned.construct();
  ASSERT_TRUE(ops<Tracked>.assign_copy(assigned.object(), empty.object()));
  EXPECT_TRUE(assigned.typed().empty());
  ASSERT_TRUE(ops<Tracked>.resize(assigned.object(), 2));
  const auto destroyed = Tracked::destroyed;
  ASSERT_TRUE(ops<Tracked>.assign_copy(assigned.object(), empty.object()));
  EXPECT_TRUE(assigned.typed().empty());
  EXPECT_EQ(destroyed + 2, Tracked::destroyed);
  EXPECT_EQ(0, Tracked::live);
  EXPECT_GE(empty.typed().capacity(), 5);
}

TEST_F(
    FBVectorErasedTrackedTest, MoveConstructionAndAssignmentTransferStorage) {
  RawVector<Tracked> source;
  source.construct();
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 3));
  source.typed()[1].value = 61;
  const auto data = source.typed().data();
  const auto capacity = source.typed().capacity();
  const auto constructed = Tracked::constructed;
  RawVector<Tracked> moved;
  moved.moveConstruct(source.object());
  EXPECT_EQ(data, moved.typed().data());
  EXPECT_EQ(capacity, moved.typed().capacity());
  EXPECT_EQ(61, moved.typed()[1].value);
  EXPECT_EQ(constructed, Tracked::constructed);
  EXPECT_EQ(0, ops<Tracked>.size(source.object()));
  EXPECT_EQ(0, ops<Tracked>.capacity(source.object()));
  EXPECT_EQ(nullptr, ops<Tracked>.data(source.object()));
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 2));
  const auto sourceData = source.typed().data();
  RawVector<Tracked> assigned;
  assigned.construct();
  ops<Tracked>.assign_move(assigned.object(), moved.object());
  EXPECT_EQ(data, assigned.typed().data());
  EXPECT_EQ(3, assigned.typed().size());
  EXPECT_TRUE(moved.typed().empty());
  const auto destroyed = Tracked::destroyed;
  ops<Tracked>.assign_move(source.object(), assigned.object());
  EXPECT_EQ(destroyed, Tracked::destroyed);
  EXPECT_EQ(data, source.typed().data());
  EXPECT_EQ(61, source.typed()[1].value);
  EXPECT_EQ(sourceData, assigned.typed().data());
  EXPECT_EQ(2, assigned.typed().size());
  ops<Tracked>.assign_move(source.object(), source.object());
  EXPECT_EQ(data, source.typed().data());
  EXPECT_EQ(5, Tracked::live);
  EXPECT_EQ(destroyed, Tracked::destroyed);
}

TEST_F(FBVectorErasedTrackedTest, MoveAssignmentSwapsStorageLikeFbvector) {
  folly::fbvector<Tracked> nativeDest(2);
  folly::fbvector<Tracked> nativeSource(3);
  folly::fbvector<Tracked> erasedDest(2);
  folly::fbvector<Tracked> erasedSource(3);
  const auto* nativeDestData = nativeDest.data();
  const auto* erasedDestData = erasedDest.data();
  nativeDest = std::move(nativeSource);
  ops<Tracked>.assign_move(&erasedDest, &erasedSource);
  EXPECT_EQ(nativeDest.size(), erasedDest.size());
  EXPECT_EQ(nativeSource.size(), erasedSource.size());
  EXPECT_EQ(nativeDestData, nativeSource.data());
  EXPECT_EQ(erasedDestData, erasedSource.data());
}

TEST_F(FBVectorErasedTrackedTest, EmptyMoveConstructionAndAssignment) {
  RawVector<Tracked> empty;
  empty.construct();
  RawVector<Tracked> moved;
  moved.moveConstruct(empty.object());
  EXPECT_TRUE(moved.typed().empty());
  EXPECT_TRUE(empty.typed().empty());
  ops<Tracked>.assign_move(moved.object(), empty.object());
  EXPECT_TRUE(moved.typed().empty());
  ASSERT_TRUE(ops<Tracked>.resize(moved.object(), 2));
  const auto destroyed = Tracked::destroyed;
  ops<Tracked>.assign_move(moved.object(), empty.object());
  EXPECT_TRUE(moved.typed().empty());
  EXPECT_EQ(2, empty.typed().size());
  EXPECT_EQ(destroyed, Tracked::destroyed);
  ops<Tracked>.clear(empty.object());
  ops<Tracked>.shrink_to_fit(empty.object());
  ops<Tracked>.reserve(empty.object(), 7);
  const auto data = empty.typed().data();
  RawVector<Tracked> reserved;
  reserved.moveConstruct(empty.object());
  EXPECT_EQ(data, reserved.typed().data());
  EXPECT_GE(reserved.typed().capacity(), 7);
  EXPECT_EQ(nullptr, ops<Tracked>.data(empty.object()));
  ops<Tracked>.assign_move(reserved.object(), reserved.object());
  EXPECT_EQ(data, reserved.typed().data());
}

TEST(FBVectorErased, UnsupportedResizeFailsWhateverTheSize) {
  RawVector<NoDefault> v;
  v.construct();
  EXPECT_FALSE(ops<NoDefault>.resize(v.object(), 0));
  EXPECT_EQ(nullptr, ops<NoDefault>.data(v.object()));
  ASSERT_TRUE(ops<NoDefault>.reserve(v.object(), 4));
  const NoDefault value(67);
  ASSERT_TRUE(ops<NoDefault>.append_copy(v.object(), &value));
  const auto data = v.typed().data();
  const auto capacity = v.typed().capacity();
  for (const std::size_t size :
       {std::size_t{0}, std::size_t{1}, capacity + 1}) {
    EXPECT_FALSE(ops<NoDefault>.resize(v.object(), size));
  }
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(capacity, v.typed().capacity());
  ASSERT_EQ(1, v.typed().size());
  EXPECT_EQ(67, v.typed()[0].value);
}

TEST(FBVectorErased, ImmobileUnsupportedOperationsFailWhateverTheState) {
  ASSERT_EQ(0, Immobile::live);
  {
    RawVector<Immobile> empty;
    empty.construct();
    EXPECT_FALSE(ops<Immobile>.reserve(empty.object(), 0));
    EXPECT_FALSE(ops<Immobile>.reserve(empty.object(), 8));
    EXPECT_FALSE(ops<Immobile>.resize(empty.object(), 0));
    EXPECT_FALSE(ops<Immobile>.shrink_to_fit(empty.object()));
    EXPECT_EQ(nullptr, ops<Immobile>.data(empty.object()));
    RawVector<Immobile> v;
    v.constructTyped(2);
    Immobile element;
    const auto data = v.typed().data();
    const auto capacity = v.typed().capacity();
    RawVector<Immobile> dest;
    const auto poison = dest.bytes();
    EXPECT_FALSE(dest.copyConstruct(v.object()));
    EXPECT_EQ(poison, dest.bytes());
    EXPECT_FALSE(dest.copyConstruct(empty.object()));
    EXPECT_EQ(poison, dest.bytes());
    EXPECT_FALSE(ops<Immobile>.append_copy(v.object(), &element));
    EXPECT_FALSE(ops<Immobile>.append_move(v.object(), &element));
    EXPECT_FALSE(ops<Immobile>.assign_copy(v.object(), v.object()));
    RawVector<Immobile> assigned;
    assigned.constructTyped(1);
    EXPECT_FALSE(ops<Immobile>.assign_copy(assigned.object(), v.object()));
    EXPECT_EQ(1, assigned.typed().size());
    EXPECT_EQ(23, assigned.typed()[0].value);
    EXPECT_FALSE(ops<Immobile>.resize(v.object(), 1));
    EXPECT_FALSE(ops<Immobile>.resize(v.object(), capacity + 1));
    EXPECT_FALSE(ops<Immobile>.reserve(v.object(), capacity));
    EXPECT_FALSE(ops<Immobile>.shrink_to_fit(v.object()));
    EXPECT_EQ(data, v.typed().data());
    EXPECT_EQ(capacity, v.typed().capacity());
    EXPECT_EQ(2, v.typed().size());
    EXPECT_EQ(23, v.typed()[0].value);
    EXPECT_EQ(23, element.value);
    EXPECT_EQ(4, Immobile::live);
    RawVector<Immobile> moved;
    moved.moveConstruct(v.object());
    EXPECT_EQ(data, moved.typed().data());
    EXPECT_TRUE(v.typed().empty());
    ops<Immobile>.assign_move(assigned.object(), moved.object());
    ops<Immobile>.assign_move(assigned.object(), assigned.object());
    EXPECT_EQ(4, Immobile::live);
    EXPECT_EQ(data, assigned.typed().data());
    EXPECT_EQ(1, moved.typed().size());
    ops<Immobile>.clear(assigned.object());
    EXPECT_EQ(2, Immobile::live);
  }
  EXPECT_EQ(0, Immobile::live);
}

TEST(FBVectorErased, AppendMoveRequiresMoveConstruction) {
  RawVector<CopyOnly> v;
  v.construct();
  CopyOnly value(71);
  EXPECT_FALSE(ops<CopyOnly>.append_move(v.object(), &value));
  EXPECT_EQ(nullptr, ops<CopyOnly>.data(v.object()));
  ASSERT_TRUE(ops<CopyOnly>.append_copy(v.object(), &value));
  const auto data = v.typed().data();
  EXPECT_FALSE(ops<CopyOnly>.append_move(v.object(), &value));
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(71, value.value);
  ops<CopyOnly>.reserve(v.object(), v.typed().capacity() + 1);
  ASSERT_TRUE(ops<CopyOnly>.append_copy(v.object(), &value));
  ASSERT_EQ(2, v.typed().size());
  EXPECT_EQ(71, v.typed()[0].value);
  EXPECT_EQ(71, v.typed()[1].value);
  RawVector<CopyOnly> copy;
  ASSERT_TRUE(copy.copyConstruct(v.object()));
  EXPECT_EQ(2, copy.typed().size());
  EXPECT_FALSE(ops<CopyOnly>.assign_copy(copy.object(), v.object()));
  RawVector<CopyOnly> moved;
  moved.moveConstruct(copy.object());
  EXPECT_EQ(2, moved.typed().size());
  EXPECT_TRUE(copy.typed().empty());
}

TEST_F(FBVectorErasedTrackedTest, UniquePtrRetainsSingleOwnership) {
  using Ptr = std::unique_ptr<Tracked>;
  RawVector<Ptr> v;
  v.construct();
  auto value = std::make_unique<Tracked>(73);
  auto* const pointee = value.get();
  ASSERT_TRUE(ops<Ptr>.append_move(v.object(), &value));
  EXPECT_EQ(nullptr, value);
  EXPECT_EQ(pointee, v.typed()[0].get());
  const auto capacity = v.typed().capacity();
  ops<Ptr>.reserve(v.object(), capacity + 7);
  EXPECT_EQ(pointee, v.typed()[0].get());
  EXPECT_EQ(1, Tracked::live);
  ASSERT_TRUE(ops<Ptr>.resize(v.object(), 3));
  EXPECT_EQ(nullptr, v.typed()[1]);
  EXPECT_EQ(nullptr, v.typed()[2]);
  RawVector<Ptr> copy;
  const auto poison = copy.bytes();
  EXPECT_FALSE(copy.copyConstruct(v.object()));
  EXPECT_EQ(poison, copy.bytes());
  auto other = std::make_unique<Tracked>(79);
  const auto data = v.typed().data();
  const auto retainedCapacity = v.typed().capacity();
  EXPECT_FALSE(ops<Ptr>.append_copy(v.object(), &other));
  EXPECT_FALSE(ops<Ptr>.assign_copy(v.object(), v.object()));
  EXPECT_EQ(79, other->value);
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(retainedCapacity, v.typed().capacity());
  EXPECT_EQ(3, v.typed().size());
  ops<Ptr>.shrink_to_fit(v.object());
  EXPECT_EQ(pointee, v.typed()[0].get());
  RawVector<Ptr> moved;
  moved.moveConstruct(v.object());
  EXPECT_EQ(pointee, moved.typed()[0].get());
  moved.destroy();
  EXPECT_EQ(1, Tracked::live);
  EXPECT_EQ(1, Tracked::destroyed);
}

TEST_F(FBVectorErasedTrackedTest, CopyConstructionFailureDestroysCopiedPrefix) {
  RawVector<Tracked> source;
  source.construct();
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 3));
  RawVector<Tracked> dest;
  const auto poison = dest.bytes();
  Tracked::copiesLeft = 1;
  EXPECT_THROW(dest.copyConstruct(source.object()), ConstructionError);
  EXPECT_EQ(poison, dest.bytes());
  EXPECT_EQ(3, Tracked::live);
  EXPECT_EQ(1, Tracked::destroyed);
  EXPECT_EQ(3, source.typed().size());
  EXPECT_EQ(17, source.typed()[1].value);
  Tracked::copiesLeft = -1;
  ASSERT_TRUE(dest.copyConstruct(source.object()));
  EXPECT_EQ(6, Tracked::live);
}

TEST_F(
    FBVectorErasedTrackedTest,
    CopyAssignmentFailureWhileGrowingLeavesDestinationEmpty) {
  RawVector<Tracked> source;
  source.construct();
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 3));
  RawVector<Tracked> dest;
  dest.construct();
  const Tracked value(83);
  ASSERT_TRUE(ops<Tracked>.append_copy(dest.object(), &value));
  ASSERT_LT(dest.typed().capacity(), source.typed().size());
  const auto destroyed = Tracked::destroyed;
  Tracked::copiesLeft = 1;
  EXPECT_THROW(
      ops<Tracked>.assign_copy(dest.object(), source.object()),
      ConstructionError);
  EXPECT_TRUE(dest.typed().empty());
  EXPECT_GE(dest.typed().capacity(), source.typed().size());
  EXPECT_EQ(3, source.typed().size());
  EXPECT_EQ(4, Tracked::live);
  EXPECT_EQ(destroyed + 2, Tracked::destroyed);
}

TEST_F(
    FBVectorErasedTrackedTest, CopyAssignmentReusesStorageAndAssignsElements) {
  RawVector<Tracked> source;
  source.construct();
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 3));
  source.typed()[2].value = 29;
  RawVector<Tracked> dest;
  dest.construct();
  ops<Tracked>.reserve(dest.object(), 8);
  const Tracked value(83);
  ASSERT_TRUE(ops<Tracked>.append_copy(dest.object(), &value));
  const auto data = dest.typed().data();
  const auto capacity = dest.typed().capacity();
  const auto copies = Tracked::copies;
  const auto assigns = Tracked::assigns;
  ASSERT_TRUE(ops<Tracked>.assign_copy(dest.object(), source.object()));
  EXPECT_EQ(data, dest.typed().data());
  EXPECT_EQ(capacity, dest.typed().capacity());
  ASSERT_EQ(3, dest.typed().size());
  EXPECT_EQ(29, dest.typed()[2].value);
  EXPECT_EQ(assigns + 1, Tracked::assigns);
  EXPECT_EQ(copies + 2, Tracked::copies);
  source.typed()[0].value = 31;
  source.typed()[1].value = 37;
  const auto destroyed = Tracked::destroyed;
  Tracked::assignsLeft = 1;
  EXPECT_THROW(
      ops<Tracked>.assign_copy(dest.object(), source.object()),
      ConstructionError);
  EXPECT_EQ(data, dest.typed().data());
  ASSERT_EQ(3, dest.typed().size());
  EXPECT_EQ(31, dest.typed()[0].value);
  EXPECT_EQ(17, dest.typed()[1].value);
  EXPECT_EQ(destroyed, Tracked::destroyed);
  Tracked::assignsLeft = -1;
  ASSERT_TRUE(ops<Tracked>.resize(source.object(), 1));
  ASSERT_TRUE(ops<Tracked>.assign_copy(dest.object(), source.object()));
  ASSERT_EQ(1, dest.typed().size());
  EXPECT_EQ(31, dest.typed()[0].value);
  EXPECT_EQ(destroyed + 4, Tracked::destroyed);
}

std::tuple<int, int, int, bool, std::size_t, std::size_t> copyAssignTracked(
    std::size_t destSize,
    std::size_t destReserve,
    std::size_t sourceSize,
    bool erased) {
  const folly::fbvector<Tracked> source(sourceSize);
  folly::fbvector<Tracked> dest;
  dest.reserve(destReserve);
  dest.resize(destSize);
  const auto* data = dest.data();
  const auto copies = Tracked::copies;
  const auto assigns = Tracked::assigns;
  const auto destroyed = Tracked::destroyed;
  if (erased) {
    EXPECT_TRUE(ops<Tracked>.assign_copy(&dest, &source));
  } else {
    dest = source;
  }
  return {
      Tracked::copies - copies,
      Tracked::assigns - assigns,
      Tracked::destroyed - destroyed,
      dest.data() == data,
      dest.size(),
      dest.capacity()};
}

TEST_F(FBVectorErasedTrackedTest, CopyAssignmentMatchesFbvector) {
  struct Case {
    std::size_t destSize;
    std::size_t destReserve;
    std::size_t sourceSize;
  };
  constexpr Case cases[] = {
      {1, 0, 3},
      {3, 8, 2},
      {1, 8, 3},
      {2, 0, 0},
      {0, 0, 0},
      {0, 0, 5},
  };
  for (const auto& c : cases) {
    EXPECT_EQ(
        copyAssignTracked(c.destSize, c.destReserve, c.sourceSize, false),
        copyAssignTracked(c.destSize, c.destReserve, c.sourceSize, true))
        << c.destSize << " " << c.destReserve << " " << c.sourceSize;
  }
}

TEST_F(FBVectorErasedTrackedTest, ResizeFailureDestroysOnlyNewTail) {
  constexpr bool reallocate[] = {
      false,
      true,
  };
  for (bool grow : reallocate) {
    RawVector<Tracked> v;
    v.construct();
    ops<Tracked>.reserve(v.object(), 8);
    ASSERT_TRUE(ops<Tracked>.resize(v.object(), 2));
    v.typed()[0].value = 89;
    const auto oldCapacity = v.typed().capacity();
    const auto oldData = v.typed().data();
    const auto destroyed = Tracked::destroyed;
    Tracked::defaultsLeft = 1;
    EXPECT_THROW(
        ops<Tracked>.resize(v.object(), grow ? oldCapacity + 2 : 4),
        ConstructionError);
    ASSERT_EQ(2, v.typed().size());
    EXPECT_EQ(89, v.typed()[0].value);
    EXPECT_EQ(17, v.typed()[1].value);
    EXPECT_EQ(2, Tracked::live);
    if (!grow) {
      EXPECT_EQ(oldData, v.typed().data());
      EXPECT_EQ(oldCapacity, v.typed().capacity());
      EXPECT_EQ(destroyed + 1, Tracked::destroyed);
    } else {
      EXPECT_GE(v.typed().capacity(), oldCapacity + 2);
      EXPECT_EQ(destroyed + 3, Tracked::destroyed);
    }
    Tracked::defaultsLeft = -1;
    ASSERT_TRUE(ops<Tracked>.resize(v.object(), 3));
    EXPECT_EQ(3, Tracked::live);
  }
}

TEST_F(FBVectorErasedTrackedTest, AppendConstructionFailurePreservesStorage) {
  constexpr bool full[] = {
      false,
      true,
  };
  for (bool forceGrowth : full) {
    RawVector<Tracked> v;
    v.construct();
    ops<Tracked>.reserve(v.object(), 3);
    ASSERT_TRUE(
        ops<Tracked>.resize(
            v.object(), forceGrowth ? v.typed().capacity() : 1));
    const Tracked value(97);
    const auto data = v.typed().data();
    const auto capacity = v.typed().capacity();
    const auto size = v.typed().size();
    const auto live = Tracked::live;
    const auto destroyed = Tracked::destroyed;
    Tracked::copiesLeft = 0;
    EXPECT_THROW(
        ops<Tracked>.append_copy(v.object(), &value), ConstructionError);
    EXPECT_EQ(data, v.typed().data());
    EXPECT_EQ(capacity, v.typed().capacity());
    EXPECT_EQ(size, v.typed().size());
    EXPECT_EQ(17, v.typed()[0].value);
    EXPECT_EQ(97, value.value);
    EXPECT_EQ(live, Tracked::live);
    EXPECT_EQ(destroyed, Tracked::destroyed);
    Tracked::copiesLeft = -1;
    Tracked movable(101);
    Tracked::movesLeft = 0;
    EXPECT_THROW(
        ops<Tracked>.append_move(v.object(), &movable), ConstructionError);
    EXPECT_EQ(101, movable.value);
    EXPECT_EQ(data, v.typed().data());
    EXPECT_EQ(size, v.typed().size());
    Tracked::movesLeft = -1;
  }
}

TEST_F(
    FBVectorErasedTrackedTest, AppendRelocationFailureDestroysPrefixAndTail) {
  RawVector<Tracked> v;
  v.construct();
  ops<Tracked>.reserve(v.object(), 3);
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), v.typed().capacity()));
  const Tracked value(103);
  const auto data = v.typed().data();
  const auto size = v.typed().size();
  const auto capacity = v.typed().capacity();
  const auto live = Tracked::live;
  const auto destroyed = Tracked::destroyed;
  Tracked::copiesLeft = 2;
  EXPECT_THROW(ops<Tracked>.append_copy(v.object(), &value), ConstructionError);
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(size, v.typed().size());
  EXPECT_EQ(capacity, v.typed().capacity());
  EXPECT_EQ(live, Tracked::live);
  EXPECT_EQ(destroyed + 2, Tracked::destroyed);
  EXPECT_EQ(103, value.value);
  for (const auto& element : v.typed()) {
    EXPECT_EQ(17, element.value);
    EXPECT_EQ(17, *element.payload);
  }
}

TEST_F(FBVectorErasedTrackedTest, ReserveFailureDestroysRelocatedPrefix) {
  RawVector<Tracked> v;
  v.construct();
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 3));
  const auto data = v.typed().data();
  const auto capacity = v.typed().capacity();
  const auto destroyed = Tracked::destroyed;
  Tracked::copiesLeft = 1;
  EXPECT_THROW(
      ops<Tracked>.reserve(v.object(), capacity + 1), ConstructionError);
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(capacity, v.typed().capacity());
  EXPECT_EQ(3, v.typed().size());
  EXPECT_EQ(3, Tracked::live);
  EXPECT_EQ(destroyed + 1, Tracked::destroyed);
}

TEST_F(
    FBVectorErasedTrackedTest, ShrinkFailureIsNonThrowingAndPreservesValues) {
  RawVector<Tracked> v;
  v.construct();
  ops<Tracked>.reserve(v.object(), 16);
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 3));
  const auto data = v.typed().data();
  const auto capacity = v.typed().capacity();
  const auto destroyed = Tracked::destroyed;
  Tracked::copiesLeft = 1;
  EXPECT_NO_THROW(ops<Tracked>.shrink_to_fit(v.object()));
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(capacity, v.typed().capacity());
  EXPECT_EQ(3, v.typed().size());
  EXPECT_EQ(3, Tracked::live);
  EXPECT_EQ(destroyed + 1, Tracked::destroyed);
  Tracked::copiesLeft = -1;
  ops<Tracked>.shrink_to_fit(v.object());
  EXPECT_LE(v.typed().capacity(), capacity);
  EXPECT_GE(v.typed().capacity(), v.typed().size());
  EXPECT_EQ(17, v.typed()[2].value);
}

TEST_F(
    FBVectorErasedTrackedTest,
    RelocationCopiesInsteadOfPotentiallyThrowingMove) {
  RawVector<Tracked> v;
  v.construct();
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 3));
  const auto copies = Tracked::copies;
  Tracked::movesLeft = 0;
  ops<Tracked>.reserve(v.object(), v.typed().capacity() + 1);
  EXPECT_EQ(copies + 3, Tracked::copies);
  EXPECT_EQ(0, Tracked::moves);
  EXPECT_EQ(3, Tracked::live);
  EXPECT_EQ(17, v.typed()[0].value);
}

TEST_F(FBVectorErasedTrackedTest, RelocationTraitDoesNotDestroyOldOwners) {
  using T = RelocatableOwner;
  T::moves = T::destroyed = 0;
  RawVector<T> v;
  v.construct();
  ops<T>.reserve(v.object(), 8);
  {
    T first(199);
    T second(211);
    ASSERT_TRUE(ops<T>.append_move(v.object(), &first));
    ASSERT_TRUE(ops<T>.append_move(v.object(), &second));
  }
  EXPECT_EQ(2, Tracked::live);
  const auto first = v.typed()[0].payload.get();
  const auto second = v.typed()[1].payload.get();
  const auto moves = T::moves;
  const auto destroyed = T::destroyed;
  ops<T>.reserve(v.object(), v.typed().capacity() + 5);
  EXPECT_EQ(moves, T::moves);
  EXPECT_EQ(destroyed, T::destroyed);
  EXPECT_EQ(first, v.typed()[0].payload.get());
  EXPECT_EQ(second, v.typed()[1].payload.get());
  ops<T>.shrink_to_fit(v.object());
  EXPECT_EQ(moves, T::moves);
  EXPECT_EQ(destroyed, T::destroyed);
  EXPECT_EQ(199, v.typed()[0].payload->value);
  EXPECT_EQ(211, v.typed()[1].payload->value);
  v.destroy();
  EXPECT_EQ(destroyed + 2, T::destroyed);
  EXPECT_EQ(0, Tracked::live);
  EXPECT_EQ(2, Tracked::destroyed);
}

TEST(FBVectorErased, RelocationPrefersNonThrowingMoveOverCopy) {
  using T = NothrowMovable;
  ASSERT_EQ(0, T::live);
  T::copies = T::moves = 0;
  {
    RawVector<T> v;
    v.construct();
    ops<T>.reserve(v.object(), 3);
    T first(223);
    T second(227);
    ASSERT_TRUE(ops<T>.append_copy(v.object(), &first));
    ASSERT_TRUE(ops<T>.append_move(v.object(), &second));
    EXPECT_EQ(223, first.value);
    EXPECT_EQ(-1, second.value);
    const auto copies = T::copies;
    const auto moves = T::moves;
    ops<T>.reserve(v.object(), v.typed().capacity() + 2);
    EXPECT_EQ(copies, T::copies);
    EXPECT_EQ(moves + 2, T::moves);
    EXPECT_EQ(223, v.typed()[0].value);
    EXPECT_EQ(227, v.typed()[1].value);
    EXPECT_EQ(4, T::live);
  }
  EXPECT_EQ(0, T::live);
}

TEST(FBVectorErased, ThrowingMoveOnlyRelocationCleansPrefixWithBasicGuarantee) {
  using T = ThrowingMoveOnly;
  ASSERT_EQ(0, T::live);
  T::destroyed = 0;
  T::movesLeft = -1;
  {
    RawVector<T> v;
    v.construct();
    ops<T>.reserve(v.object(), 8);
    constexpr int values[] = {
        107,
        109,
        113,
    };
    for (int value : values) {
      T element(value);
      ASSERT_TRUE(ops<T>.append_move(v.object(), &element));
      EXPECT_EQ(-1, element.value);
    }
    const auto data = v.typed().data();
    const auto capacity = v.typed().capacity();
    const auto destroyed = T::destroyed;
    T::movesLeft = 1;
    EXPECT_THROW(ops<T>.reserve(v.object(), capacity + 1), ConstructionError);
    EXPECT_EQ(data, v.typed().data());
    EXPECT_EQ(capacity, v.typed().capacity());
    EXPECT_EQ(3, v.typed().size());
    EXPECT_EQ(-1, v.typed()[0].value);
    EXPECT_EQ(109, v.typed()[1].value);
    EXPECT_EQ(113, v.typed()[2].value);
    EXPECT_EQ(3, T::live);
    EXPECT_EQ(destroyed + 1, T::destroyed);
    T::movesLeft = -1;
    ops<T>.reserve(v.object(), capacity + 1);
    EXPECT_EQ(3, T::live);
  }
  EXPECT_EQ(0, T::live);
  T::movesLeft = -1;
}

TEST_F(
    FBVectorErasedTrackedTest,
    AliasingAppendCopyWithinCapacityAndReallocation) {
  constexpr bool full[] = {
      false,
      true,
  };
  for (bool forceGrowth : full) {
    RawVector<Tracked> v;
    v.construct();
    ops<Tracked>.reserve(v.object(), 3);
    ASSERT_TRUE(
        ops<Tracked>.resize(
            v.object(), forceGrowth ? v.typed().capacity() : 2));
    v.typed()[1].value = 127;
    *v.typed()[1].payload = 131;
    const auto size = v.typed().size();
    const auto data = v.typed().data();
    ASSERT_TRUE(ops<Tracked>.append_copy(v.object(), &v.typed()[1]));
    EXPECT_EQ(size + 1, v.typed().size());
    EXPECT_EQ(127, v.typed()[1].value);
    EXPECT_EQ(127, v.typed().back().value);
    EXPECT_EQ(131, *v.typed().back().payload);
    EXPECT_NE(v.typed()[1].payload.get(), v.typed().back().payload.get());
    EXPECT_EQ(static_cast<int>(size + 1), Tracked::live);
    if (forceGrowth) {
      EXPECT_NE(data, v.typed().data());
    } else {
      EXPECT_EQ(data, v.typed().data());
    }
  }
}

TEST_F(
    FBVectorErasedTrackedTest,
    AliasingAppendMoveWithinCapacityAndReallocation) {
  constexpr bool full[] = {
      false,
      true,
  };
  for (bool forceGrowth : full) {
    RawVector<Tracked> v;
    v.construct();
    ops<Tracked>.reserve(v.object(), 3);
    ASSERT_TRUE(
        ops<Tracked>.resize(
            v.object(), forceGrowth ? v.typed().capacity() : 2));
    v.typed()[1].value = 137;
    auto* const payload = v.typed()[1].payload.get();
    const auto size = v.typed().size();
    const auto data = v.typed().data();
    ASSERT_TRUE(ops<Tracked>.append_move(v.object(), &v.typed()[1]));
    EXPECT_EQ(size + 1, v.typed().size());
    EXPECT_EQ(-1, v.typed()[1].value);
    EXPECT_EQ(nullptr, v.typed()[1].payload);
    EXPECT_EQ(137, v.typed().back().value);
    EXPECT_EQ(payload, v.typed().back().payload.get());
    EXPECT_EQ(static_cast<int>(size + 1), Tracked::live);
    if (forceGrowth) {
      EXPECT_NE(data, v.typed().data());
    } else {
      EXPECT_EQ(data, v.typed().data());
    }
  }
}

TEST_F(FBVectorErasedTrackedTest, TypedAutomaticLifetimeWithErasedMutations) {
  {
    folly::fbvector<Tracked> v;
    v.emplace_back(139);
    ops<Tracked>.reserve(&v, v.capacity() + 2);
    const Tracked element(149);
    ASSERT_TRUE(ops<Tracked>.append_copy(&v, &element));
    EXPECT_EQ(139, v.front().value);
    EXPECT_EQ(149, v.back().value);
    v.emplace_back(151);
    {
      // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
      auto typedCopy = v;
      ASSERT_EQ(3, typedCopy.size());
      EXPECT_EQ(139, typedCopy.front().value);
      EXPECT_EQ(151, typedCopy.back().value);
      EXPECT_NE(v.front().payload.get(), typedCopy.front().payload.get());
    }
    ASSERT_TRUE(ops<Tracked>.resize(&v, 2));
    v.clear();
    ASSERT_TRUE(ops<Tracked>.resize(&v, 3));
    EXPECT_EQ(17, v.front().value);
    ops<Tracked>.clear(&v);
    v.emplace_back(157);
    ops<Tracked>.shrink_to_fit(&v);
    EXPECT_EQ(157, v.front().value);
    EXPECT_EQ(2, Tracked::live);
  }
  EXPECT_EQ(0, Tracked::live);
}

TEST_F(
    FBVectorErasedTrackedTest,
    ErasedRawLifetimeWithTypedOperationsAndDestructor) {
  RawVector<Tracked> v(true);
  v.construct();
  v.typed().emplace_back(163);
  ops<Tracked>.reserve(v.object(), v.typed().capacity() + 3);
  v.typed().emplace_back(167);
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 3));
  EXPECT_EQ(163, v.typed()[0].value);
  EXPECT_EQ(167, v.typed()[1].value);
  EXPECT_EQ(17, v.typed()[2].value);
  v.typed().clear();
  ASSERT_TRUE(ops<Tracked>.resize(v.object(), 2));
  v.typed().reserve(v.typed().capacity() + 2);
  ops<Tracked>.clear(v.object());
  v.typed().emplace_back(173);
  v.typed().shrink_to_fit();
  EXPECT_EQ(173, v.typed().front().value);
  EXPECT_EQ(1, Tracked::live);
}

TEST_F(
    FBVectorErasedTrackedTest, TypedRawLifetimeWithErasedDestructorAndCopies) {
  RawVector<Tracked> v;
  v.constructTyped();
  v.typed().emplace_back(179);
  RawVector<Tracked> copy(true);
  ASSERT_TRUE(copy.copyConstruct(v.object()));
  EXPECT_EQ(179, copy.typed().front().value);
  ops<Tracked>.clear(v.object());
  v.typed().emplace_back(181);
  ASSERT_TRUE(ops<Tracked>.assign_copy(copy.object(), v.object()));
  copy.typed().emplace_back(191);
  ops<Tracked>.assign_move(v.object(), copy.object());
  EXPECT_EQ(181, v.typed().front().value);
  EXPECT_EQ(191, v.typed().back().value);
  ASSERT_EQ(1, copy.typed().size());
  EXPECT_EQ(181, copy.typed().front().value);
  copy.typed().emplace_back(193);
  ops<Tracked>.clear(copy.object());
  copy.typed().emplace_back(197);
  v.destroy();
  EXPECT_EQ(1, Tracked::live);
  EXPECT_EQ(197, copy.typed().front().value);
}

TEST(FBVectorErased, NonPowerOfTwoElementSizePreservesByteStride) {
  RawVector<ThreeBytes> v;
  v.construct();
  constexpr ThreeBytes values[] = {
      {{1, 2, 3}},
      {{5, 7, 11}},
      {{13, 17, 19}},
  };
  for (const auto& value : values) {
    ASSERT_TRUE(ops<ThreeBytes>.append_copy(v.object(), &value));
  }
  ops<ThreeBytes>.reserve(v.object(), v.typed().capacity() + 7);
  RawVector<ThreeBytes> copy;
  ASSERT_TRUE(copy.copyConstruct(v.object()));
  ASSERT_EQ(std::size(values), copy.typed().size());
  for (std::size_t i = 0; i < std::size(values); ++i) {
    for (std::size_t j = 0; j < std::size(values[i].bytes); ++j) {
      EXPECT_EQ(values[i].bytes[j], copy.typed()[i].bytes[j]);
    }
  }
  ASSERT_TRUE(ops<ThreeBytes>.resize(v.object(), 5));
  for (std::size_t i = 3; i < 5; ++i) {
    for (auto byte : v.typed()[i].bytes) {
      EXPECT_EQ(0, byte);
    }
  }
  ops<ThreeBytes>.shrink_to_fit(v.object());
  EXPECT_EQ(5, v.typed().size());
}

// NOLINTNEXTLINE
struct TrivialCopyWithMoveOverload {
  int value;

  explicit TrivialCopyWithMoveOverload(int v) : value(v) {}
  TrivialCopyWithMoveOverload(const TrivialCopyWithMoveOverload&) = default;

  template <typename U>
    requires(
        std::same_as<std::remove_cvref_t<U>, TrivialCopyWithMoveOverload> &&
        !std::is_lvalue_reference_v<U>)
  explicit TrivialCopyWithMoveOverload(U&& other) noexcept
      : value(other.value + 100) {
    other.value = -1;
  }
};

// NOLINTNEXTLINE
struct TrivialMoveWithCopyOverload {
  int value;

  explicit TrivialMoveWithCopyOverload(int v) : value(v) {}
  // NOLINTNEXTLINE
  TrivialMoveWithCopyOverload(TrivialMoveWithCopyOverload&) = default;
  [[maybe_unused]] TrivialMoveWithCopyOverload(TrivialMoveWithCopyOverload&&) =
      default;

  template <typename U>
    requires std::same_as<U, TrivialMoveWithCopyOverload>
  explicit TrivialMoveWithCopyOverload(const U& other) noexcept
      : value(other.value + 200) {}
};

// NOLINTNEXTLINE
struct TrivialMoveOnly {
  int value = 0;

  TrivialMoveOnly() = default;
  explicit TrivialMoveOnly(int v) : value(v) {}
  TrivialMoveOnly(const TrivialMoveOnly&) = delete;
  [[maybe_unused]] TrivialMoveOnly(TrivialMoveOnly&&) = default;
};

static_assert(std::is_trivially_copyable_v<TrivialCopyWithMoveOverload>);
static_assert( //
    std::is_trivially_constructible_v<
        TrivialCopyWithMoveOverload,
        const TrivialCopyWithMoveOverload&>);
static_assert( //
    !std::is_trivially_constructible_v<
        TrivialCopyWithMoveOverload,
        TrivialCopyWithMoveOverload&&>);
static_assert(std::is_trivially_copyable_v<TrivialMoveWithCopyOverload>);
static_assert( //
    !std::is_trivially_constructible_v<
        TrivialMoveWithCopyOverload,
        const TrivialMoveWithCopyOverload&>);
static_assert( //
    std::is_trivially_constructible_v<
        TrivialMoveWithCopyOverload,
        TrivialMoveWithCopyOverload&&>);
static_assert(std::is_trivially_copyable_v<TrivialMoveOnly>);
static_assert(!std::is_copy_constructible_v<TrivialMoveOnly>);
static_assert(
    std::is_trivially_constructible_v<TrivialMoveOnly, TrivialMoveOnly&&>);

TEST(FBVectorErased, TriviallyCopyableNontrivialMoveMatchesFbvector) {
  using T = TrivialCopyWithMoveOverload;
  RawVector<T> v;
  v.construct();
  T source(7);
  ASSERT_TRUE(ops<T>.append_copy(v.object(), &source));
  EXPECT_EQ(7, source.value);
  EXPECT_EQ(7, v.typed().front().value);
  ASSERT_TRUE(ops<T>.append_move(v.object(), &source));
  EXPECT_EQ(-1, source.value);
  EXPECT_EQ(107, v.typed().back().value);
  RawVector<T> copy;
  ASSERT_TRUE(copy.copyConstruct(v.object()));
  const folly::fbvector<T> nativeCopy(v.typed());
  ASSERT_EQ(2, copy.typed().size());
  EXPECT_EQ(nativeCopy.front().value, copy.typed().front().value);
  EXPECT_EQ(nativeCopy.back().value, copy.typed().back().value);
  EXPECT_EQ(7, copy.typed().front().value);
  EXPECT_EQ(107, copy.typed().back().value);
}

TEST(FBVectorErased, TriviallyCopyableNontrivialCopyMatchesFbvector) {
  using T = TrivialMoveWithCopyOverload;
  RawVector<T> v;
  v.construct();
  T source(5);
  ASSERT_TRUE(ops<T>.append_copy(v.object(), &source));
  EXPECT_EQ(205, v.typed().front().value);
  ASSERT_TRUE(ops<T>.append_move(v.object(), &source));
  EXPECT_EQ(5, v.typed().back().value);
  EXPECT_EQ(5, source.value);
  RawVector<T> copy;
  ASSERT_TRUE(copy.copyConstruct(v.object()));
  const folly::fbvector<T> nativeCopy(v.typed());
  ASSERT_EQ(2, copy.typed().size());
  EXPECT_EQ(nativeCopy.front().value, copy.typed().front().value);
  EXPECT_EQ(nativeCopy.back().value, copy.typed().back().value);
}

TEST(FBVectorErased, TriviallyCopyableDeletedCopyRemainsUnsupported) {
  using T = TrivialMoveOnly;
  static_assert(!ops<T>.can_copy_construct());
  static_assert(ops<T>.can_append_move());
  RawVector<T> v;
  v.construct();
  T source(29);
  ASSERT_TRUE(ops<T>.append_move(v.object(), &source));
  const auto data = v.typed().data();
  const auto capacity = v.typed().capacity();
  EXPECT_FALSE(ops<T>.append_copy(v.object(), &source));
  EXPECT_FALSE(ops<T>.assign_copy(v.object(), v.object()));
  RawVector<T> copy;
  EXPECT_FALSE(copy.copyConstruct(v.object()));
  EXPECT_EQ(data, v.typed().data());
  EXPECT_EQ(capacity, v.typed().capacity());
  ASSERT_EQ(1, v.typed().size());
  EXPECT_EQ(29, v.typed().front().value);
}

TEST(FBVectorErased, CopyAssignmentReusesTrivialStorageAndEmptyCapacity) {
  folly::fbvector<int> source{7, 11, 13};
  folly::fbvector<int> dest{3, 5};
  dest.reserve(16);
  const auto* data = dest.data();
  const auto capacity = dest.capacity();
  ASSERT_TRUE(ops<int>.assign_copy(&dest, &source));
  EXPECT_EQ(source, dest);
  EXPECT_EQ(data, dest.data());
  EXPECT_EQ(capacity, dest.capacity());
  source.clear();
  ASSERT_TRUE(ops<int>.assign_copy(&dest, &source));
  EXPECT_TRUE(dest.empty());
  EXPECT_EQ(data, dest.data());
  EXPECT_EQ(capacity, dest.capacity());
}

TEST(FBVectorErased, CopyAssignmentRequiresCopyAssignment) {
  using T = TrivialMoveWithCopyOverload;
  static_assert(std::is_copy_constructible_v<T>);
  static_assert(!std::is_copy_assignable_v<T>);
  static_assert(!ops<T>.can_assign_copy());
  folly::fbvector<T> source;
  source.emplace_back(5);
  folly::fbvector<T> dest;
  dest.emplace_back(1);
  const auto* data = dest.data();
  EXPECT_FALSE(ops<T>.assign_copy(&dest, &source));
  EXPECT_EQ(data, dest.data());
  ASSERT_EQ(1, dest.size());
  EXPECT_EQ(1, dest.front().value);
}

template <typename T>
void expectSameBytes(const folly::fbvector<T>& a, const folly::fbvector<T>& b) {
  ASSERT_EQ(a.size(), b.size());
  EXPECT_EQ(0, std::memcmp(a.data(), b.data(), a.size() * sizeof(T)));
}

// Value-initialized pointers to members have native fbvector's
// representation, which for pointers to data members under cl.exe is not null.
TEST(FBVectorErased, PointerToMemberDefaultsMatchFbvector) {
  folly::fbvector<DataMember> nativeData;
  folly::fbvector<DataMember> erasedData;
  nativeData.resize(3);
  ASSERT_TRUE(ops<DataMember>.resize(&erasedData, 3));
  expectSameBytes(nativeData, erasedData);
  nativeData.resize(nativeData.capacity() + 2);
  ASSERT_TRUE(ops<DataMember>.resize(&erasedData, erasedData.capacity() + 2));
  expectSameBytes(nativeData, erasedData);
  folly::fbvector<FunctionMember> nativeFunction;
  folly::fbvector<FunctionMember> erasedFunction;
  nativeFunction.resize(3);
  ASSERT_TRUE(ops<FunctionMember>.resize(&erasedFunction, 3));
  expectSameBytes(nativeFunction, erasedFunction);
  auto method = &MemberOwner::method;
  ASSERT_TRUE(ops<FunctionMember>.append_copy(&erasedFunction, &method));
  EXPECT_EQ(method, erasedFunction.back());
}

struct ZeroFillNoDefault {
  using IsZeroInitializable = std::true_type;
  int value;
  [[maybe_unused]] explicit ZeroFillNoDefault(int v) : value(v) {}
};

TEST(
    FBVectorErased, ResizeZeroFillsZeroInitializableWithoutDefaultConstructor) {
  folly::fbvector<ZeroFillNoDefault> native;
  native.resize(3);
  folly::fbvector<ZeroFillNoDefault> erased;
  ASSERT_TRUE(ops<ZeroFillNoDefault>.resize(&erased, 3));
  ASSERT_EQ(native.size(), erased.size());
  for (std::size_t i = 0; i < native.size(); ++i) {
    EXPECT_EQ(native[i].value, erased[i].value);
  }
}

struct ClassPlacementNew {
  static inline int placements = 0;
  int value = 0;
  ClassPlacementNew() = default;
  ClassPlacementNew(const ClassPlacementNew& other) : value(other.value) {}
  ClassPlacementNew& operator=(const ClassPlacementNew&) = default;
  static void* operator new(std::size_t, void* p) noexcept {
    ++placements;
    return p;
  }
};

struct TrivialClassPlacementNew {
  static inline int placements = 0;
  int value = 0;
  static void* operator new(std::size_t, void* p) noexcept {
    ++placements;
    return p;
  }
};
static_assert(std::is_trivially_copyable_v<TrivialClassPlacementNew>);

// with a placement operator new that accepts only a T*, which fbvector passes
struct TypedClassPlacementNew {
  static inline int placements = 0;
  int value = 0;
  static void* operator new(std::size_t, TypedClassPlacementNew* p) noexcept {
    ++placements;
    return p;
  }
};
static_assert(std::is_trivially_copyable_v<TypedClassPlacementNew>);

// with placement operators new taking a void* and taking a T*; fbvector calls
// the one taking a T*, which alone counts
struct OverloadedClassPlacementNew {
  static inline int placements = 0;
  int value = 0;
  [[maybe_unused]] static void* operator new(std::size_t, void* p) noexcept {
    return p;
  }
  static void* operator new(
      std::size_t, OverloadedClassPlacementNew* p) noexcept {
    ++placements;
    return p;
  }
};

// trivially copyable and over-aligned, with an alignment-aware placement
// operator new, which fbvector calls
struct alignas(64) AlignedClassPlacementNew {
  static inline int placements = 0;
  int value = 0;
  static void* operator new(
      std::size_t, std::align_val_t, AlignedClassPlacementNew* p) noexcept {
    ++placements;
    return p;
  }
};
static_assert(std::is_trivially_copyable_v<AlignedClassPlacementNew>);

// with a placement operator new taking the pointer by reference, which binds
// to the named T* that fbvector passes
struct ReferenceClassPlacementNew {
  static inline int placements = 0;
  int value = 0;
  ReferenceClassPlacementNew() = default;
  ReferenceClassPlacementNew(const ReferenceClassPlacementNew& other)
      : value(other.value) {}
  ReferenceClassPlacementNew& operator=(const ReferenceClassPlacementNew&) =
      default;
  static void* operator new(
      std::size_t, ReferenceClassPlacementNew*& p) noexcept {
    ++placements;
    return p;
  }
};

template <typename T, typename Op>
int countPlacements(Op op) {
  T::placements = 0;
  op();
  return T::placements;
}

template <typename T>
void expectPlacementsMatchFbvector() {
  T value;
  folly::fbvector<T> native;
  folly::fbvector<T> erased;
  EXPECT_EQ(
      countPlacements<T>([&] { native.resize(2); }),
      countPlacements<T>([&] { EXPECT_TRUE(ops<T>.resize(&erased, 2)); }));
  EXPECT_EQ(
      countPlacements<T>([&] { native.push_back(value); }),
      countPlacements<T>([&] {
        EXPECT_TRUE(ops<T>.append_copy(&erased, &value));
      }));
  EXPECT_EQ(
      countPlacements<T>([&] { native.push_back(std::move(value)); }),
      countPlacements<T>([&] {
        EXPECT_TRUE(ops<T>.append_move(&erased, &value));
      }));
  EXPECT_EQ(
      countPlacements<T>([&] { native.reserve(native.capacity() + 1); }),
      countPlacements<T>([&] {
        EXPECT_TRUE(ops<T>.reserve(&erased, erased.capacity() + 1));
      }));
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  EXPECT_EQ(countPlacements<T>([&] { folly::fbvector<T> copy(native); }), [&] {
    RawVector<T> copy;
    return countPlacements<T>([&] {
      EXPECT_TRUE(copy.copyConstruct(&erased));
    });
  }());
}

TEST(FBVectorErased, ElementConstructionUsesClassPlacementNewLikeFbvector) {
  expectPlacementsMatchFbvector<ClassPlacementNew>();
  expectPlacementsMatchFbvector<TrivialClassPlacementNew>();
  expectPlacementsMatchFbvector<TypedClassPlacementNew>();
  expectPlacementsMatchFbvector<OverloadedClassPlacementNew>();
  expectPlacementsMatchFbvector<AlignedClassPlacementNew>();
  expectPlacementsMatchFbvector<ReferenceClassPlacementNew>();
}

// copyable, with a class operator new that hides placement new, so that
// fbvector can construct no element
struct HiddenPlacementNew {
  int value = 0;
  [[maybe_unused]] HiddenPlacementNew() = default;
  [[maybe_unused]] HiddenPlacementNew(const HiddenPlacementNew& other)
      : value(other.value) {}
  HiddenPlacementNew& operator=(const HiddenPlacementNew&) = default;
  [[maybe_unused]] static void* operator new(std::size_t size) {
    return ::operator new(size);
  }
  [[maybe_unused]] static void operator delete(void* p) {
    ::operator delete(p);
  }
};

// trivially copyable, with a class operator new that hides placement new, so
// that fbvector copies and relocates elements bytewise but constructs none
// individually
struct TrivialHiddenPlacementNew {
  int value = 0;
  [[maybe_unused]] static void* operator new(std::size_t size) {
    return ::operator new(size);
  }
  [[maybe_unused]] static void operator delete(void* p) {
    ::operator delete(p);
  }
  bool operator==(const TrivialHiddenPlacementNew&) const = default;
};
static_assert(std::is_trivially_copyable_v<TrivialHiddenPlacementNew>);

static_assert(!ops<HiddenPlacementNew>.can_resize());
static_assert(!ops<HiddenPlacementNew>.can_reserve());
static_assert(!ops<HiddenPlacementNew>.can_copy_construct());
static_assert(!ops<HiddenPlacementNew>.can_append_copy());
static_assert(!ops<HiddenPlacementNew>.can_append_move());
static_assert(!ops<TrivialHiddenPlacementNew>.can_resize());
static_assert(!ops<TrivialHiddenPlacementNew>.can_append_copy());
static_assert(!ops<TrivialHiddenPlacementNew>.can_append_move());
static_assert(ops<TrivialHiddenPlacementNew>.can_copy_construct());
static_assert(ops<TrivialHiddenPlacementNew>.can_assign_copy());
static_assert(ops<TrivialHiddenPlacementNew>.can_reserve());

TEST(FBVectorErased, UnsupportedPlacementNewDisablesOnlyItsOperations) {
  folly::fbvector<HiddenPlacementNew> empty;
  folly::fbvector<HiddenPlacementNew> other;
  ops<HiddenPlacementNew>.assign_move(&other, &empty);
  EXPECT_EQ(0, ops<HiddenPlacementNew>.size(&other));
  EXPECT_FALSE(ops<HiddenPlacementNew>.reserve(&other, 4));
  EXPECT_FALSE(ops<HiddenPlacementNew>.resize(&other, 4));

  using T = TrivialHiddenPlacementNew;
  constexpr T values[] = {{1}, {2}, {3}};
  folly::fbvector<T> native;
  native.assign(std::begin(values), std::end(values));
  folly::fbvector<T> erased;
  EXPECT_TRUE(ops<T>.assign_copy(&erased, &native));
  EXPECT_EQ(native, erased);
  native.reserve(64);
  EXPECT_TRUE(ops<T>.reserve(&erased, 64));
  EXPECT_EQ(native.capacity(), erased.capacity());
  EXPECT_EQ(native, erased);
  EXPECT_FALSE(ops<T>.append_copy(&erased, &values[0]));
  EXPECT_FALSE(ops<T>.resize(&erased, 8));
  EXPECT_EQ(native, erased);
}

// Trivially copyable but not trivially relocatable, with a non-trivial
// constructor from rvalues.
struct NonRelocatableTrivialCopy {
  using IsRelocatable = std::false_type;
  int value = 0;
  NonRelocatableTrivialCopy() = default;
  NonRelocatableTrivialCopy(const NonRelocatableTrivialCopy&) = default;
  NonRelocatableTrivialCopy& operator=(const NonRelocatableTrivialCopy&) =
      default;
  template <typename U>
    requires std::same_as<U, NonRelocatableTrivialCopy>
  explicit NonRelocatableTrivialCopy(U&& other) noexcept
      : value(other.value + 100) {}
};
static_assert(std::is_trivially_copyable_v<NonRelocatableTrivialCopy>);

// Copyable, with a move constructor that may throw and a distinct constructor
// from non-const lvalues.
// NOLINTNEXTLINE
struct MutableCopySource {
  int value = 0;
  MutableCopySource() = default;
  MutableCopySource(const MutableCopySource&) = default;
  // NOLINTNEXTLINE
  MutableCopySource(MutableCopySource& other) : value(other.value + 1000) {}
  MutableCopySource(MutableCopySource&& other) noexcept(false)
      : value(other.value) {}
  MutableCopySource& operator=(const MutableCopySource&) = default;
};

template <typename T>
void expectRelocationMatchesFbvector() {
  folly::fbvector<T> native(1);
  native[0].value = 7;
  folly::fbvector<T> erased(1);
  erased[0].value = 7;
  native.reserve(native.capacity() + 1);
  ASSERT_TRUE(ops<T>.reserve(&erased, erased.capacity() + 1));
  EXPECT_EQ(native[0].value, erased[0].value);
}

TEST(FBVectorErased, RelocationMatchesFbvector) {
  expectRelocationMatchesFbvector<NonRelocatableTrivialCopy>();
  expectRelocationMatchesFbvector<MutableCopySource>();
}

TEST(FBVectorErased, ResizeOverflowThrowsWithoutMutation) {
  folly::fbvector<int> v{29};
  const auto* data = v.data();
  const auto capacity = v.capacity();
  EXPECT_THROW(
      ops<int>.resize(&v, std::numeric_limits<std::size_t>::max()),
      std::length_error);
  EXPECT_EQ(data, v.data());
  EXPECT_EQ(capacity, v.capacity());
  EXPECT_EQ((folly::fbvector<int>{29}), v);
}

TEST(FBVectorErased, ReserveBeyondMaxSizeThrowsLikeFbvector) {
  folly::fbvector<int> native{1, 2, 3, 4};
  folly::fbvector<int> erased{1, 2, 3, 4};
  const auto* data = erased.data();
  const auto tooMany = native.max_size() + 1;
  EXPECT_THROW(native.reserve(tooMany), std::length_error);
  EXPECT_THROW(ops<int>.reserve(&erased, tooMany), std::length_error);
  EXPECT_EQ(data, erased.data());
  EXPECT_EQ(native, erased);
}

static_assert(ops<int>.can_copy_construct() && ops<int>.can_assign_copy());
static_assert(ops<int>.can_append_copy() && ops<int>.can_append_move());
static_assert(ops<int>.can_resize() && ops<int>.can_reserve());
static_assert(ops<int>.can_shrink_to_fit());
static_assert(!ops<Immobile>.can_copy_construct());
static_assert(!ops<Immobile>.can_assign_copy());
static_assert(!ops<Immobile>.can_append_copy());
static_assert(!ops<Immobile>.can_append_move());
static_assert(!ops<Immobile>.can_reserve());
static_assert(!ops<Immobile>.can_shrink_to_fit());
static_assert(!ops<Immobile>.can_resize());
static_assert(!ops<NoDefault>.can_resize());
static_assert(ops<NoDefault>.can_append_copy() && ops<NoDefault>.can_reserve());
static_assert(ops<ZeroFillNoDefault>.can_resize());
static_assert(ops<CopyOnly>.can_append_copy() && ops<CopyOnly>.can_reserve());
static_assert(!ops<CopyOnly>.can_append_move());
static_assert(ops<MutableCopySource>.can_reserve());
static_assert(ops<std::unique_ptr<int>>.can_append_move());
static_assert(!ops<std::unique_ptr<int>>.can_append_copy());

// Trivially copyable, with a nontrivial assignment from const references.
struct TrivialCopyTemplateAssign {
  int value = 0;
  TrivialCopyTemplateAssign() = default;
  explicit TrivialCopyTemplateAssign(int v) : value(v) {}
  TrivialCopyTemplateAssign(const TrivialCopyTemplateAssign&) = default;
  TrivialCopyTemplateAssign& operator=(TrivialCopyTemplateAssign&) = default;
  template <typename U>
    requires std::same_as<U, TrivialCopyTemplateAssign>
  TrivialCopyTemplateAssign& operator=(const U& other) {
    value = other.value + 100;
    return *this;
  }
};
static_assert(std::is_trivially_copyable_v<TrivialCopyTemplateAssign>);
static_assert(!std::is_trivially_copy_assignable_v<TrivialCopyTemplateAssign>);

TEST(FBVectorErased, CopyAssignmentMatchesFbvectorForNontrivialAssignment) {
  using T = TrivialCopyTemplateAssign;
  const folly::fbvector<T> one{T(1)};
  const folly::fbvector<T> three{T(1), T(2), T(3)};
  folly::fbvector<T> native{T(0), T(0)};
  folly::fbvector<T> erased{T(0), T(0)};
  native.reserve(8);
  erased.reserve(8);
  for (const auto* source : {&one, &three}) {
    native = *source;
    ASSERT_TRUE(ops<T>.assign_copy(&erased, source));
    ASSERT_EQ(native.size(), erased.size());
    for (std::size_t i = 0; i < native.size(); ++i) {
      EXPECT_EQ(native[i].value, erased[i].value) << "at " << i;
    }
  }
}

TEST_F(
    FBVectorErasedTrackedTest,
    AppendMoveOfOwnRelocatableElementWhileGrowingMatchesFbvector) {
  using T = RelocatableOwner;
  folly::fbvector<T> native;
  folly::fbvector<T> erased;
  while (native.empty() || native.size() < native.capacity()) {
    const int value = static_cast<int>(native.size());
    native.emplace_back(value);
    T element(value);
    ASSERT_TRUE(ops<T>.append_move(&erased, &element));
  }
  ASSERT_EQ(native.capacity(), erased.capacity());
  native.push_back(std::move(native[0]));
  ASSERT_TRUE(ops<T>.append_move(&erased, &erased[0]));
  ASSERT_EQ(native.size(), erased.size());
  EXPECT_EQ(nullptr, native[0].payload);
  EXPECT_EQ(nullptr, erased[0].payload);
  ASSERT_NE(nullptr, erased.back().payload);
  EXPECT_EQ(native.back().payload->value, erased.back().payload->value);
}

} // namespace
