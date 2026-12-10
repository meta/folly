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

#include <folly/FBVector.h>

#include <compare>
#include <concepts>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <numeric>
#include <vector>

#include <ranges>
#include <folly/FBString.h>
#include <folly/Random.h>
#include <folly/Traits.h>
#include <folly/container/irange.h>
#include <folly/memory/Malloc.h>
#include <folly/portability/GTest.h>
#include <folly/test/FBVectorTestUtil.h>

using namespace std;
using namespace folly;
using namespace folly::test::detail;

using IntFBVector = fbvector<int>;
using FBStringFBVector = fbvector<fbstring>;

#define VECTOR IntFBVector
#include <folly/container/test/FBVectorTests.cpp.h> // nolint
#undef VECTOR
#define VECTOR FBStringFBVector
#include <folly/container/test/FBVectorTests.cpp.h> // nolint
#undef VECTOR

TEST(fbvector, clause233613Ambiguity) {
  fbvector<int> v(10, 20);
  EXPECT_EQ(v.size(), 10);
  for (const auto& element : v) {
    EXPECT_EQ(element, 20);
  }
}

TEST(fbvector, clause2336111Ambiguity) {
  fbvector<int> v;
  v.assign(10, 20);
  EXPECT_EQ(v.size(), 10);
  for (const auto& element : v) {
    EXPECT_EQ(element, 20);
  }
}

TEST(fbvector, clause233626) {
  fbvector<int> v;
  auto const n = random(0U, 10000U);
  v.reserve(n);
  auto const n1 = random(0U, 10000U);
  auto const obj = randomObject<int>();
  v.assign(n1, obj);
  v.shrink_to_fit();
  // Nothing to verify except that the call made it through
}

TEST(fbvector, clause23364Ambiguity) {
  fbvector<int> v;
  fbvector<int>::const_iterator it = v.end();
  v.insert(it, 10, 20);
  EXPECT_EQ(v.size(), 10);
  for (auto i : v) {
    EXPECT_EQ(i, 20);
  }
}

TEST(fbvector, composition) {
  fbvector<fbvector<double>> matrix(100, fbvector<double>(100));
}

TEST(fbvector, worksWithStdString) {
  fbvector<std::string> v(10, "hello");
  EXPECT_EQ(v.size(), 10);
  v.push_back("world");
}

namespace {
struct UserDefinedType {
  int whatevs_;
};
} // namespace

FOLLY_ASSUME_FBVECTOR_COMPATIBLE(UserDefinedType)

TEST(fbvector, worksWithUserDefinedType) {
  fbvector<UserDefinedType> v(10);
  EXPECT_EQ(v.size(), 10);
  v.push_back(UserDefinedType());
}

namespace {
struct SelfReferentialUserDefinedType {
  // SelfReferentialUserDefinedType is incomplete here,
  // but fbvector should still be able to compile.
  fbvector<SelfReferentialUserDefinedType> children;
};
} // namespace

TEST(fbvector, selfReferentialType) {
  SelfReferentialUserDefinedType root;
  root.children.push_back(SelfReferentialUserDefinedType{});
  EXPECT_EQ(root.children.size(), 1);
}

namespace {
template <size_t Alignment>
struct alignas(Alignment) OverAlignedValue {
  int value = 0;
  char padding[2 * Alignment]{};
};

template <size_t Alignment>
void testOverAlignedStorage() {
  using Value = OverAlignedValue<Alignment>;
  SCOPED_TRACE(Alignment);
  const auto check = [](const fbvector<Value>& v, const vector<int>& expected) {
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(v.data()) % Alignment);
    vector<int> actual;
    for (const auto& element : v) {
      actual.push_back(element.value);
    }
    EXPECT_EQ(expected, actual);
  };

  fbvector<Value> storage;
  storage.reserve(1);
  ASSERT_EQ(0u, reinterpret_cast<uintptr_t>(storage.data()) % Alignment);

  const fbvector<Value> filled(3, Value{7});
  check(filled, {7, 7, 7});

  fbvector<Value> v{{3}, {1}, {4}};
  vector<int> expected{3, 1, 4};
  check(v, expected);
  const auto copy = v;
  check(copy, expected);
  const auto moved = std::move(v);
  check(moved, expected);
  v = copy;
  check(v, expected);

  v.reserve(256);
  check(v, expected);
  const auto filledSize = v.capacity();
  v.resize(filledSize, Value{9});
  expected.resize(filledSize, 9);
  check(v, expected);
  v.push_back(Value{5});
  expected.push_back(5);
  check(v, expected);

  const auto inserted = v.capacity() - v.size() + 1;
  v.insert(v.begin() + 1, inserted, Value{6});
  expected.insert(expected.begin() + 1, inserted, 6);
  check(v, expected);

  const auto assigned = v.capacity() + 1;
  v.assign(assigned, Value{8});
  expected.assign(assigned, 8);
  check(v, expected);
  v.resize(4);
  expected.resize(4);
  v.shrink_to_fit();
  check(v, expected);
  v.clear();
  v.shrink_to_fit();
  EXPECT_EQ(0u, v.capacity());

  constexpr auto largeCount = 2 * 1024 * 1024 / sizeof(Value);
  constexpr auto smallCount = largeCount / 2;
  fbvector<Value> large(largeCount, Value{11});
  large.resize(smallCount);
  auto* const before = large.data();
  large.shrink_to_fit();
  if (usingJEMalloc()) {
    EXPECT_EQ(before, large.data());
    EXPECT_EQ(smallCount, large.capacity());
  }
  check(large, vector<int>(smallCount, 11));
}

struct alignas(64) OverAlignedSelfReferentialType {
  fbvector<OverAlignedSelfReferentialType> children;
};
} // namespace

TEST(fbvector, overAlignedStorage) {
  testOverAlignedStorage<32>();
  testOverAlignedStorage<256>();
  testOverAlignedStorage<8192>();
}

TEST(fbvector, overAlignedSelfReferentialType) {
  OverAlignedSelfReferentialType root;
  root.children.emplace_back();
  EXPECT_EQ(1u, root.children.size());
  EXPECT_EQ(
      0u,
      reinterpret_cast<uintptr_t>(root.children.data()) %
          alignof(OverAlignedSelfReferentialType));
  EXPECT_TRUE(root.children.front().children.empty());
}

TEST(fbvector, moveConstruction) {
  fbvector<int> v1(100, 100);
  fbvector<int> v2;
  EXPECT_EQ(v1.size(), 100);
  EXPECT_EQ(v1.front(), 100);
  EXPECT_EQ(v2.size(), 0);
  v2 = std::move(v1);
  EXPECT_EQ(v1.size(), 0);
  EXPECT_EQ(v2.size(), 100);
  EXPECT_EQ(v2.front(), 100);

  v1.assign(100, 100);
  auto other = std::move(v1);
  EXPECT_EQ(v1.size(), 0);
  EXPECT_EQ(other.size(), 100);
  EXPECT_EQ(other.front(), 100);
}

TEST(fbvector, emplace) {
  fbvector<std::string> s(12, "asd");
  EXPECT_EQ(s.size(), 12);
  EXPECT_EQ(s.front(), "asd");
  const auto& emplaced = s.emplace_back("funk");
  EXPECT_EQ(emplaced, "funk");
  EXPECT_EQ(s.back(), "funk");
  EXPECT_EQ(std::addressof(emplaced), std::addressof(s.back()));
}

TEST(fbvector, initializerLists) {
  fbvector<int> vec = {1, 2, 3};
  EXPECT_EQ(vec.size(), 3);
  EXPECT_EQ(vec[0], 1);
  EXPECT_EQ(vec[1], 2);
  EXPECT_EQ(vec[2], 3);

  vec = {0, 0, 12, 16};
  EXPECT_EQ(vec.size(), 4);
  EXPECT_EQ(vec[0], 0);
  EXPECT_EQ(vec[1], 0);
  EXPECT_EQ(vec[2], 12);
  EXPECT_EQ(vec[3], 16);

  vec.insert(vec.begin() + 1, {23, 23});
  EXPECT_EQ(vec.size(), 6);
  EXPECT_EQ(vec[0], 0);
  EXPECT_EQ(vec[1], 23);
  EXPECT_EQ(vec[2], 23);
  EXPECT_EQ(vec[3], 0);
  EXPECT_EQ(vec[4], 12);
  EXPECT_EQ(vec[5], 16);
}

TEST(fbvector, uniquePtr) {
  fbvector<std::unique_ptr<int>> v(12);
  std::unique_ptr<int> p(new int(12));
  v.push_back(std::move(p));
  EXPECT_EQ(*v.back(), 12);

  v[0] = std::move(p);
  EXPECT_FALSE(v[0].get());
  v[0] = std::make_unique<int>(32);
  std::unique_ptr<int> somePtr;
  v.insert(v.begin(), std::move(somePtr));
  EXPECT_EQ(*v[1], 32);
}

TEST(FBVector, task858056) {
  fbvector<fbstring> cycle;
  cycle.push_back("foo");
  cycle.push_back("bar");
  cycle.push_back("baz");
  fbstring message("Cycle detected: ");
  for (const auto& node_name : cycle | views::reverse) {
    message += "[";
    message += node_name;
    message += "] ";
  }
  EXPECT_EQ("Cycle detected: [baz] [bar] [foo] ", message);
}

TEST(FBVector, moveIterator) {
  fbvector<int> base = {0, 1, 2};

  auto cp1 = base;
  fbvector<int> fbvi1(
      std::make_move_iterator(cp1.begin()), std::make_move_iterator(cp1.end()));
  EXPECT_EQ(fbvi1, base);

  auto cp2 = base;
  fbvector<int> fbvi2;
  fbvi2.assign(
      std::make_move_iterator(cp2.begin()), std::make_move_iterator(cp2.end()));
  EXPECT_EQ(fbvi2, base);

  auto cp3 = base;
  fbvector<int> fbvi3;
  fbvi3.insert(
      fbvi3.end(),
      std::make_move_iterator(cp3.begin()),
      std::make_move_iterator(cp3.end()));
  EXPECT_EQ(fbvi3, base);
}

TEST(FBVector, reserveConsistency) {
  struct S {
    int64_t a, b, c, d;
  };

  fbvector<S> fb1;
  for (size_t i = 0; i < 1000; ++i) {
    fb1.reserve(1);
    EXPECT_EQ(fb1.size(), 0);
    fb1.shrink_to_fit();
  }
}

TEST(FBVector, threeWayComparison) {
  const fbvector<int> a{1, 2};
  const fbvector<int> b{1, 3};
  const fbvector<int> prefix{1};
  const fbvector<int> empty;
  static_assert(std::same_as<decltype(a <=> b), std::strong_ordering>);
  EXPECT_EQ(a <=> b, std::strong_ordering::less);
  EXPECT_EQ(b <=> a, std::strong_ordering::greater);
  EXPECT_EQ(a <=> a, std::strong_ordering::equal);
  EXPECT_TRUE((prefix <=> a) < 0);
  EXPECT_TRUE((empty <=> prefix) < 0);
}

TEST(FBVector, threeWayComparisonWeakElements) {
  struct WeakValue {
    int value;
    bool operator==(const WeakValue&) const = default;
    std::weak_ordering operator<=>(const WeakValue& other) const {
      return value <=> other.value;
    }
  };
  static_assert(std::three_way_comparable<WeakValue>);
  const fbvector<WeakValue> a{{1}, {2}};
  const fbvector<WeakValue> b{{1}, {3}};
  const fbvector<WeakValue> prefix{{1}};
  static_assert(std::same_as<decltype(a <=> b), std::weak_ordering>);
  EXPECT_EQ(a <=> b, std::weak_ordering::less);
  EXPECT_EQ(b <=> a, std::weak_ordering::greater);
  EXPECT_EQ(a <=> a, std::weak_ordering::equivalent);
  EXPECT_TRUE((prefix <=> a) < 0);
  EXPECT_LT(a, b);
  EXPECT_LE(a, a);
  EXPECT_GT(b, a);
  EXPECT_GE(a, a);
  EXPECT_NE(a, b);
}

TEST(FBVector, noLegacyOrderingFallback) {
  struct LegacyValue {
    int value;
    bool operator==(const LegacyValue&) const = default;
    bool operator<(const LegacyValue& other) const {
      return value < other.value;
    }
  };
  static_assert(!std::three_way_comparable<fbvector<LegacyValue>>);
  const fbvector<LegacyValue> values{{1}};
  EXPECT_EQ(values.size(), 1);
  EXPECT_EQ(values.front(), LegacyValue{1});
  EXPECT_LT(values.front(), LegacyValue{2});
}

TEST(FBVector, threeWayComparisonUnordered) {
  const fbvector<double> a{std::numeric_limits<double>::quiet_NaN(), 1};
  const fbvector<double> b{0, 2};
  static_assert(std::same_as<decltype(a <=> b), std::partial_ordering>);
  EXPECT_EQ(a <=> b, std::partial_ordering::unordered);
  EXPECT_EQ(b <=> a, std::partial_ordering::unordered);
  EXPECT_FALSE(a < b);
  EXPECT_FALSE(a <= b);
  EXPECT_FALSE(a > b);
  EXPECT_FALSE(a >= b);
}

TEST(FBVector, vectorOfMaps) {
  fbvector<std::map<std::string, std::string>> v;

  v.push_back(std::map<std::string, std::string>());
  v.push_back(std::map<std::string, std::string>());

  EXPECT_EQ(2, v.size());

  v[1]["hello"] = "world";
  EXPECT_EQ(0, v[0].size());
  EXPECT_EQ(1, v[1].size());

  v[0]["foo"] = "bar";
  EXPECT_EQ(1, v[0].size());
  EXPECT_EQ(1, v[1].size());
}

TEST(FBVector, shrinkToFitAfterClear) {
  fbvector<int> fb1;
  fb1.push_back(42);
  fb1.push_back(1337);
  fb1.clear();
  fb1.shrink_to_fit();
  EXPECT_EQ(fb1.size(), 0);
  EXPECT_EQ(fb1.capacity(), 0);
}

TEST(FBVector, zeroLen) {
  fbvector<int> fb1(0);
  fbvector<int> fb2(0, 10);
  fbvector<int> fb3(std::move(fb1));
  fbvector<int> fb4;
  fb4 = std::move(fb2);
  fbvector<int> fb5 = fb3;
  fbvector<int> fb6;
  fb6 = fb4;
  std::initializer_list<int> il = {};
  fb6 = il;
  fbvector<int> fb7(fb6.begin(), fb6.end());
}

TEST(FBVector, deductionGuides) {
  fbvector<int> v(3);

  fbvector x(v.begin(), v.end());
  EXPECT_TRUE((std::is_same_v<fbvector<int>, decltype(x)>));

  fbvector y{v.begin(), v.end()};
  EXPECT_TRUE((std::is_same_v<fbvector<fbvector<int>::iterator>, decltype(y)>));
}

TEST(FBVector, erase) {
  fbvector<int> v(3);
  std::iota(v.begin(), v.end(), 1);
  v.push_back(2);
  erase(v, 2);
  ASSERT_EQ(2u, v.size());
  EXPECT_EQ(1u, v[0]);
  EXPECT_EQ(3u, v[1]);
}

TEST(FBVector, eraseIf) {
  fbvector<int> v(6);
  std::iota(v.begin(), v.end(), 1);
  erase_if(v, [](const auto& x) { return x % 2 == 0; });
  ASSERT_EQ(3u, v.size());
  EXPECT_EQ(1u, v[0]);
  EXPECT_EQ(3u, v[1]);
  EXPECT_EQ(5u, v[2]);
}

TEST(FBVector, overflowConstruct) {
  EXPECT_THROW(
      folly::fbvector<std::string>(SIZE_MAX / sizeof(std::string) + 1),
      std::length_error);
}

TEST(FBVector, overflowResize) {
  folly::fbvector<std::string> vec;
  EXPECT_THROW(vec.resize(SIZE_MAX / sizeof(string) + 1), std::length_error);
}

TEST(FBVector, overflowAssign) {
  folly::fbvector<std::string> vec{"a", "b"};
  const auto* const data = vec.data();
  EXPECT_THROW(
      vec.assign(SIZE_MAX / sizeof(std::string) + 1, "hello"),
      std::length_error);
  EXPECT_EQ(data, vec.data());
  EXPECT_EQ((folly::fbvector<std::string>{"a", "b"}), vec);
}

namespace {
// A random-access range of zeros of any length, without storage.
struct ZerosIterator {
  using iterator_category = std::random_access_iterator_tag;
  using value_type = int;
  using difference_type = std::ptrdiff_t;
  using pointer = const int*;
  using reference = const int&;

  static constexpr int kZero = 0;
  difference_type index = 0;

  reference operator*() const { return kZero; }
  ZerosIterator& operator++() {
    ++index;
    return *this;
  }
  difference_type operator-(const ZerosIterator& other) const {
    return index - other.index;
  }
  bool operator==(const ZerosIterator&) const = default;
};
} // namespace

TEST(FBVector, overflowAssignRange) {
  folly::fbvector<int> vec{1, 2};
  const auto* const data = vec.data();
  const ZerosIterator last{static_cast<std::ptrdiff_t>(vec.max_size()) + 1};
  EXPECT_THROW(vec.assign(ZerosIterator{}, last), std::length_error);
  EXPECT_EQ(data, vec.data());
  EXPECT_EQ((folly::fbvector<int>{1, 2}), vec);
}

TEST(FBVector, overflowReserve) {
  folly::fbvector<std::string> vec;
  EXPECT_THROW(
      vec.reserve(SIZE_MAX / sizeof(std::string) + 1), std::length_error);
  EXPECT_EQ(0, vec.capacity());
}

TEST(FBVector, overflowReserveInPlace) {
  // large enough for jemalloc to try growing the buffer in place
  folly::fbvector<int64_t> vec(1024, 7);
  const auto* const data = vec.data();
  const auto capacity = vec.capacity();
  EXPECT_THROW(vec.reserve(SIZE_MAX / sizeof(int64_t) + 1), std::length_error);
  EXPECT_EQ(data, vec.data());
  EXPECT_EQ(capacity, vec.capacity());
  EXPECT_EQ(folly::fbvector<int64_t>(1024, 7), vec);
}

TEST(FBVector, overflowInsert) {
  folly::fbvector<int> vec{1, 2, 3};
  const auto* const data = vec.data();
  const auto capacity = vec.capacity();
  // size() + n wraps
  EXPECT_THROW(vec.insert(vec.end(), SIZE_MAX - 1, 4), std::length_error);
  EXPECT_THROW(vec.insert(vec.begin(), SIZE_MAX - 1, 4), std::length_error);
  EXPECT_EQ(data, vec.data());
  EXPECT_EQ(capacity, vec.capacity());
  EXPECT_EQ((folly::fbvector<int>{1, 2, 3}), vec);
}

namespace {
struct alignas(128) AlignedTrivial {
  int value = 0;
};

struct alignas(256) AlignedNontrivial {
  int value = 0;
  std::unique_ptr<int> owned = std::make_unique<int>(42);
};

template <typename T>
class FBVectorAlignment : public testing::Test {};

using AlignedTypes = testing::Types<AlignedTrivial, AlignedNontrivial>;
TYPED_TEST_SUITE(FBVectorAlignment, AlignedTypes);

TYPED_TEST(FBVectorAlignment, PreservesAlignmentAcrossCapacityChanges) {
  // Retain allocations so repeated attempts do not merely reuse one lucky
  // address.
  std::vector<fbvector<TypeParam>> allocations;
  for (size_t attempt = 0; attempt < 32; ++attempt) {
    SCOPED_TRACE(attempt);
    fbvector<TypeParam> values;
    values.reserve(5 + attempt);
    ASSERT_EQ(
        0, reinterpret_cast<uintptr_t>(values.data()) % alignof(TypeParam));
    values.resize(5);
    for (size_t i = 0; i < values.size(); ++i) {
      values[i].value = static_cast<int>(i + 1);
    }

    values.reserve(64 + attempt);
    ASSERT_EQ(
        0, reinterpret_cast<uintptr_t>(values.data()) % alignof(TypeParam));
    values.resize(values.capacity());
    values.emplace_back();
    ASSERT_EQ(
        0, reinterpret_cast<uintptr_t>(values.data()) % alignof(TypeParam));

    values.resize(33);
    values.shrink_to_fit();
    ASSERT_EQ(
        0, reinterpret_cast<uintptr_t>(values.data()) % alignof(TypeParam));
    for (size_t i = 0; i < 5; ++i) {
      EXPECT_EQ(static_cast<int>(i + 1), values[i].value);
    }
    allocations.push_back(std::move(values));
  }
}
} // namespace

namespace {
struct RelocatableOwner {
  using IsRelocatable = std::true_type;
  std::unique_ptr<int> p;
};
} // namespace

TEST(FBVector, pushBackOwnElementByMoveWhileGrowing) {
  folly::fbvector<RelocatableOwner> v;
  v.push_back({std::make_unique<int>(1)});
  while (v.size() < v.capacity()) {
    v.push_back({std::make_unique<int>(2)});
  }
  const auto size = v.size();
  v.push_back(std::move(v[0]));
  ASSERT_EQ(size + 1, v.size());
  EXPECT_EQ(nullptr, v[0].p);
  ASSERT_NE(nullptr, v.back().p);
  EXPECT_EQ(1, *v.back().p);
}

namespace {
// Trivially copyable, with a nontrivial assignment from const references.
struct TrivialCopyTemplateAssign {
  int value = 0;
  explicit TrivialCopyTemplateAssign(int v) : value(v) {}
  TrivialCopyTemplateAssign(const TrivialCopyTemplateAssign&) = default;
  // Keep the special member ineligible and nonviable for lvalue destinations.
  TrivialCopyTemplateAssign& operator=(const TrivialCopyTemplateAssign&) && =
      delete;
  template <typename U>
    requires std::same_as<U, TrivialCopyTemplateAssign>
  TrivialCopyTemplateAssign& operator=(const U& other) {
    value = other.value + 100;
    return *this;
  }
};
static_assert(std::is_trivially_copyable_v<TrivialCopyTemplateAssign>);
static_assert(!std::is_trivially_copy_assignable_v<TrivialCopyTemplateAssign>);
} // namespace

namespace {
// Trivially copyable, with a nontrivial assignment from rvalues.
struct TrivialCopyTemplateMoveAssign {
  int value = 0;
  TrivialCopyTemplateMoveAssign() = default;
  explicit TrivialCopyTemplateMoveAssign(int v) : value(v) {}
  TrivialCopyTemplateMoveAssign(const TrivialCopyTemplateMoveAssign&) = default;
  TrivialCopyTemplateMoveAssign& operator=(
      const TrivialCopyTemplateMoveAssign&) = default;
  template <typename U>
    requires std::same_as<U, TrivialCopyTemplateMoveAssign>
  TrivialCopyTemplateMoveAssign& operator=(U&& other) {
    value = std::forward<U>(other).value + 100;
    return *this;
  }
};
static_assert(std::is_trivially_copyable_v<TrivialCopyTemplateMoveAssign>);
static_assert(
    !std::is_trivially_move_assignable_v<TrivialCopyTemplateMoveAssign>);
} // namespace

TEST(FBVector, assignMovedRangeCallsNontrivialAssignment) {
  using T = TrivialCopyTemplateMoveAssign;
  folly::fbvector<T> source{T(1), T(2)};
  folly::fbvector<T> v{T(0), T(0), T(0)};
  v.reserve(8);
  v.assign(
      std::make_move_iterator(source.begin()),
      std::make_move_iterator(source.end()));
  ASSERT_EQ(2, v.size());
  EXPECT_EQ(101, v[0].value);
  EXPECT_EQ(102, v[1].value);
  v.resize(1);
  v.assign(
      std::make_move_iterator(source.begin()),
      std::make_move_iterator(source.end()));
  ASSERT_EQ(2, v.size());
  EXPECT_EQ(101, v[0].value);
  EXPECT_EQ(2, v[1].value);
}

TEST(FBVector, assignFromVolatileRange) {
  // NOLINTNEXTLINE
  volatile int source[3] = {1, 2, 3};
  folly::fbvector<int> v{0, 0, 0, 0};
  v.assign(source, source + 2);
  EXPECT_EQ((folly::fbvector<int>{1, 2}), v);
  v.assign(source, source + 3);
  EXPECT_EQ((folly::fbvector<int>{1, 2, 3}), v);
}

TEST(FBVector, assignFromLaterElementsOfItself) {
  folly::fbvector<int> v{1, 2, 3, 4, 5};
  v.assign(v.begin() + 1, v.end());
  EXPECT_EQ((folly::fbvector<int>{2, 3, 4, 5}), v);
  v.assign(
      std::make_move_iterator(v.begin() + 1), std::make_move_iterator(v.end()));
  EXPECT_EQ((folly::fbvector<int>{3, 4, 5}), v);
}

TEST(FBVector, assignEmptyMovedRangeToEmptyVector) {
  folly::fbvector<int> v;
  folly::fbvector<int> source;
  v.assign(
      std::make_move_iterator(source.begin()),
      std::make_move_iterator(source.end()));
  EXPECT_TRUE(v.empty());
}

TEST(FBVector, copyAssignmentCallsNontrivialAssignment) {
  using T = TrivialCopyTemplateAssign;
  const folly::fbvector<T> one{T(1)};
  const folly::fbvector<T> three{T(1), T(2), T(3)};
  folly::fbvector<T> v{T(0), T(0)};
  v.reserve(8);
  v = one;
  ASSERT_EQ(1, v.size());
  EXPECT_EQ(101, v[0].value);
  v = three;
  ASSERT_EQ(3, v.size());
  EXPECT_EQ(101, v[0].value);
  EXPECT_EQ(2, v[1].value);
  EXPECT_EQ(3, v[2].value);
}

namespace {
// With placement operators new taking a void* and taking a T*.
struct OverloadedClassPlacementNew {
  static inline int voidPlacements = 0;
  static inline int typedPlacements = 0;
  int value = 0;

  [[maybe_unused]] static void* operator new(
      std::size_t, void* where) noexcept {
    ++voidPlacements;
    return where;
  }
  static void* operator new(
      std::size_t, OverloadedClassPlacementNew* where) noexcept {
    ++typedPlacements;
    return where;
  }
};
} // namespace

TEST(FBVector, elementConstructionPassesTypedPointerToPlacementNew) {
  folly::fbvector<OverloadedClassPlacementNew> v;
  v.emplace_back();
  v.resize(2);
  EXPECT_EQ(2, OverloadedClassPlacementNew::typedPlacements);
  EXPECT_EQ(0, OverloadedClassPlacementNew::voidPlacements);
}

#ifndef _MSC_VER
TEST(FBVector, zeroInit) {
  // This is a higher-level version of TEST(Traits, zeroInit).
  struct S1 {
    int i_;
  };
  struct S3 {
    int S1::* mp_;
  };
  folly::fbvector<S3> vec(4);
  vec.resize(10);
  EXPECT_EQ(vec[0].mp_, nullptr);
  EXPECT_EQ(vec[8].mp_, nullptr);
}
#endif

TEST(FBVector, reserveBeyondMaxSizeThrows) {
  // The byte count for this many elements does not fit in a size_t. Without
  // a check the allocation is far too small and the elements are relocated
  // into it.
  struct Big {
    char data[64];
  };
  folly::fbvector<Big> vec(4);
  const size_t tooMany = std::numeric_limits<size_t>::max() / sizeof(Big) + 1;
  EXPECT_GT(tooMany, vec.max_size());
  EXPECT_THROW(vec.reserve(tooMany), std::length_error);
  EXPECT_EQ(4u, vec.size());
}
