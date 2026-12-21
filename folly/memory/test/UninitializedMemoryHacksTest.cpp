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

#include <folly/memory/UninitializedMemoryHacks.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/Random.h>
#include <folly/Traits.h>
#include <folly/memory/MemoryResource.h>
#include <folly/portability/GTest.h>

#include <glog/logging.h>

void describePlatform() {
  LOG(INFO) << "sizeof(void*) = " << sizeof(void*);

  LOG(INFO) << "sizeof(std::string) = " << sizeof(std::string);
#if defined(_LIBCPP_STRING)
  LOG(INFO) << "std::string from libc++";
#elif defined(_STLP_STRING)
  LOG(INFO) << "std::string from STLport";
#elif defined(_GLIBCXX_STRING) && _GLIBCXX_USE_CXX11_ABI
  LOG(INFO) << "std::string from libstdc++ with SSO";
#elif defined(_GLIBCXX_STRING)
  LOG(INFO) << "std::string from old libstdc++";
#elif defined(_MSC_VER)
  LOG(INFO) << "std::string from MSVC";
#else
  LOG(INFO) << "UNKNOWN std::string implementation";
#endif

  LOG(INFO) << "sizeof(std::vector<char>) = " << sizeof(std::vector<char>);
#if defined(_LIBCPP_VECTOR)
  LOG(INFO) << "std::vector from libc++";
#elif defined(_STLP_VECTOR)
  LOG(INFO) << "std::vector from STLport";
#elif defined(_GLIBCXX_VECTOR)
  LOG(INFO) << "std::vector from libstdc++";
#elif defined(_MSC_VER)
  LOG(INFO) << "std::vector from MSVC";
#else
  LOG(INFO) << "UNKNOWN std::vector implementation";
#endif
}

// Returns a concatenation of target[i] for those i where valid[i]
template <typename T>
T validData(T const& target, std::vector<bool> const& valid) {
  EXPECT_EQ(target.size(), valid.size());
  T rv;
  for (std::size_t i = 0; i < valid.size(); ++i) {
    if (valid[i]) {
      rv.push_back(target[i]);
    }
  }
  return rv;
}

template <typename T>
void doResizeWithoutInit(
    T& target, std::vector<bool>& valid, std::size_t newSize) {
  auto oldSize = target.size();
  auto before = validData(target, valid);
  folly::resizeWithoutInitialization(target, newSize);
  valid.resize(newSize);
  auto after = validData(target, valid);
  if (oldSize <= newSize) {
    EXPECT_TRUE(
        std::equal(after.begin(), after.end(), before.begin(), before.end()));
  } else {
    EXPECT_GE(before.size(), after.size());
    EXPECT_TRUE(std::equal(after.begin(), after.end(), before.begin()));
  }
}

template <typename T>
void doOverwrite(
    T& target, std::vector<bool>& valid, std::size_t b, std::size_t e) {
  for (auto i = b; i < e && i < target.size(); ++i) {
    target[i] = '0' + (i % 10);
    valid[i] = true;
  }
}

template <typename T>
void doResize(T& target, std::vector<bool>& valid, std::size_t newSize) {
  auto oldSize = target.size();
  auto before = validData(target, valid);
  target.resize(newSize);
  valid.resize(newSize);
  for (auto i = oldSize; i < newSize; ++i) {
    valid[i] = true;
  }
  auto after = validData(target, valid);
  if (oldSize == newSize) {
    EXPECT_TRUE(
        std::equal(after.begin(), after.end(), before.begin(), before.end()));
  } else if (oldSize < newSize) {
    EXPECT_LT(before.size(), after.size());
    EXPECT_TRUE(std::equal(before.begin(), before.end(), after.begin()));
  } else {
    EXPECT_GE(before.size(), after.size());
    EXPECT_TRUE(std::equal(after.begin(), after.end(), before.begin()));
  }
}

template <typename T>
void doClear(T& target, std::vector<bool>& valid) {
  target.clear();
  valid.clear();
}

template <typename T>
void doInsert(T& target, std::vector<bool>& valid, std::size_t i) {
  target.insert(target.begin() + i, 'I');
  valid.insert(valid.begin() + i, true);
}

template <typename T>
void doErase(T& target, std::vector<bool>& valid, std::size_t i) {
  target.erase(target.begin() + i);
  valid.erase(valid.begin() + i);
}

template <typename T>
void doPushBack(T& target, std::vector<bool>& valid) {
  target.push_back('P');
  valid.push_back(true);
}

template <typename T>
void genericCheck(T& target) {
  EXPECT_LE(target.size(), target.capacity());
  EXPECT_EQ(target.size() == 0, target.empty());
  EXPECT_EQ(target.size(), target.end() - target.begin());
  EXPECT_EQ(target.size(), target.cend() - target.cbegin());
  if (!target.empty()) {
    EXPECT_EQ(target.data(), &target[0]);
    EXPECT_EQ(target.data(), &target.front());
    EXPECT_EQ(target.data() + target.size() - 1, &target.back());
  }
}

template <typename T>
void check(T& target) {
  genericCheck(target);
}

template <>
void check<std::string>(std::string& target) {
  genericCheck(target);
  EXPECT_EQ(target.c_str(), target.data());
  EXPECT_EQ(target.c_str()[target.size()], '\0');
}

template <typename T>
void testSimple() {
  describePlatform();

  auto sizes = {0, 1, 10, 14, 15, 16, 17, 22, 23, 24, 32, 95, 100, 10000};
  for (auto i : sizes) {
    for (auto j : sizes) {
      {
        T target;
        std::vector<bool> valid;
        doResize(target, valid, i);
        doResizeWithoutInit(target, valid, j);
        check(target);
      }

      {
        T target;
        std::vector<bool> valid;
        doResize(target, valid, i);
        doResizeWithoutInit(target, valid, j);
        doOverwrite(target, valid, i, j);
        check(target);
      }

      {
        T target;
        std::vector<bool> valid;
        doResizeWithoutInit(target, valid, i);
        doResize(target, valid, j);
        doOverwrite(target, valid, i / 2, i / 2);
        check(target);
      }

      {
        T target;
        std::vector<bool> valid;
        doResizeWithoutInit(target, valid, i);
        doResize(target, valid, j);
        doOverwrite(target, valid, i, j);
        check(target);
      }
    }
  }
}

template <typename T>
void testRandom(size_t numSteps = 10000) {
  describePlatform();

  auto target = std::make_unique<T>();
  std::vector<bool> valid;

  for (size_t step = 0; step < numSteps; ++step) {
    auto pct = folly::Random::rand32(100);
    auto v = folly::Random::rand32(uint32_t{3} << folly::Random::rand32(14));

    if (pct < 5) {
      doClear(*target, valid);
    } else if (pct < 30) {
      T copy;
      folly::resizeWithoutInitialization(copy, target->size());
      for (size_t i = 0; i < copy.size(); ++i) {
        if (valid[i]) {
          copy[i] = target->at(i);
        }
      }
      if (pct < 10) {
        std::swap(copy, *target);
      } else if (pct < 15) {
        *target = std::move(copy);
      } else if (pct < 20) {
        *target = copy;
      } else if (pct < 25) {
        target = std::make_unique<T>(std::move(copy));
      } else {
        target = std::make_unique<T>(copy);
      }
    } else if (pct < 35) {
      target->reserve(v);
    } else if (pct < 40) {
      target->shrink_to_fit();
    } else if (pct < 45) {
      doResize(*target, valid, v);
    } else if (pct < 50) {
      doInsert(*target, valid, v % (target->size() + 1));
    } else if (pct < 55) {
      if (!target->empty()) {
        doErase(*target, valid, v % target->size());
      }
    } else if (pct < 60) {
      doPushBack(*target, valid);
    } else if (pct < 65) {
      target = std::make_unique<T>();
      valid.clear();
    } else if (pct < 80) {
      auto v2 = folly::Random::rand32(uint32_t{3} << folly::Random::rand32(14));
      doOverwrite(*target, valid, std::min(v, v2), std::max(v, v2));
    } else {
      doResizeWithoutInit(*target, valid, v);
    }

    // don't check every time in implementation does lazy work
    if (folly::Random::rand32(100) < 50) {
      check(*target);
    }
  }
}

TEST(UninitializedMemoryHacks, simpleString) {
  testSimple<std::string>();
}

TEST(UninitializedMemoryHacks, simpleStringWChar) {
  testSimple<std::wstring>();
}

TEST(UninitializedMemoryHacks, simpleStringSChar) {
  testSimple<std::basic_string<char8_t>>();
}

TEST(UninitializedMemoryHacks, simpleVectorChar) {
  testSimple<std::vector<char>>();
}

TEST(UninitializedMemoryHacks, simpleVectorByte) {
  testSimple<std::vector<uint8_t>>();
}

TEST(UninitializedMemoryHacks, simpleVectorInt) {
  testSimple<std::vector<int>>();
}

TEST(UninitializedMemoryHacks, randomString) {
  testRandom<std::string>();
}

TEST(UninitializedMemoryHacks, randomStringWChar) {
  testRandom<std::wstring>();
}

TEST(UninitializedMemoryHacks, randomStringSChar) {
  testRandom<std::basic_string<char8_t>>();
}

#if FOLLY_HAS_MEMORY_RESOURCE

template <>
void check<std::pmr::string>(std::pmr::string& target) {
  genericCheck(target);
  EXPECT_EQ(target.c_str(), target.data());
  EXPECT_EQ(target.c_str()[target.size()], '\0');
}

TEST(UninitializedMemoryHacks, simplePmrString) {
  testSimple<std::pmr::string>();
}

TEST(UninitializedMemoryHacks, randomPmrString) {
  testRandom<std::pmr::string>();
}

TEST(UninitializedMemoryHacks, pmrStringKeepsResource) {
  std::pmr::monotonic_buffer_resource arena;
  std::pmr::string target("abc", &arena);
  folly::resizeWithoutInitialization(target, 100);
  std::fill(target.begin() + 3, target.end(), 'x');
  EXPECT_EQ(target.get_allocator().resource(), &arena);
  EXPECT_EQ(std::string_view(target), "abc" + std::string(97, 'x'));
  check(target);
}

#if defined(_LIBCPP_STRING) || \
    (defined(_GLIBCXX_STRING) && _GLIBCXX_USE_CXX11_ABI)
// The new chars keep the arena's bytes: no resize() fallback here.
TEST(UninitializedMemoryHacks, pmrStringSkipsInitialization) {
  std::vector<char> buffer(1024, 'Z');
  std::pmr::monotonic_buffer_resource arena(
      buffer.data(), buffer.size(), std::pmr::null_memory_resource());
  std::pmr::string target(&arena);
  target.reserve(100);
  folly::resizeWithoutInitialization(target, 100);
  EXPECT_EQ(target[50], 'Z');
}
#endif

#endif // FOLLY_HAS_MEMORY_RESOURCE

#if defined(FOLLY_DETAIL_UNINIT_USE_LIBCXX_STRING_LAYOUT)

namespace {

template <typename T, typename Size = std::size_t>
struct alignas(32) AlignedStatefulAllocator {
  using value_type = T;
  using size_type = Size;

  explicit AlignedStatefulAllocator(int id) : id_(id) {}

  template <typename U>
  AlignedStatefulAllocator(const AlignedStatefulAllocator<U, Size>& other)
      : id_(other.id_) {}

  T* allocate(size_type n) { return std::allocator<T>{}.allocate(n); }

  void deallocate(T* p, size_type n) { std::allocator<T>{}.deallocate(p, n); }

  template <typename U>
  bool operator==(const AlignedStatefulAllocator<U, Size>& other) const {
    return id_ == other.id_;
  }

  int id_;
};

struct CountingCharTraits : std::char_traits<char> {
  using std::char_traits<char>::assign;

  static char* assign(char* p, std::size_t n, char value) {
    filled += n;
    return std::char_traits<char>::assign(p, n, value);
  }

  static inline thread_local std::size_t filled = 0;
};

} // namespace

TEST(UninitializedMemoryHacks, stringWithCustomTraitsAndAllocator) {
  using Alloc = AlignedStatefulAllocator<char>;
  using String = std::basic_string<char, CountingCharTraits, Alloc>;
  const Alloc alloc(23);
  String target("abc", alloc);

  CountingCharTraits::filled = 0;
  const auto short_size = target.capacity();
  folly::resizeWithoutInitialization(target, short_size);
  ASSERT_EQ(target.size(), short_size);
  EXPECT_EQ(target.data()[short_size], '\0');
  std::fill(target.begin() + 3, target.end(), 'x');

  const auto long_size = target.capacity() + 1;
  folly::resizeWithoutInitialization(target, long_size);
  ASSERT_EQ(target.size(), long_size);
  EXPECT_EQ(target.data()[long_size], '\0');
  std::fill(target.begin() + short_size, target.end(), 'x');
  EXPECT_EQ(CountingCharTraits::filled, 0u);
  EXPECT_EQ(target.get_allocator(), alloc);
  const auto expected = "abc" + std::string(long_size - 3, 'x');
  EXPECT_TRUE(std::equal(target.begin(), target.end(), expected.begin()));

  folly::resizeWithoutInitialization(target, 3);
  ASSERT_EQ(target.size(), 3u);
  EXPECT_EQ(target.data()[3], '\0');
  EXPECT_EQ(target.compare("abc"), 0);

  // The size fits inline, but the string still owns its heap buffer.
  const auto* heap = target.data();
  folly::resizeWithoutInitialization(target, short_size);
  ASSERT_EQ(target.size(), short_size);
  EXPECT_EQ(target.data(), heap);
  EXPECT_EQ(target.data()[short_size], '\0');
  EXPECT_EQ(CountingCharTraits::filled, 0u);
  std::fill(target.begin() + 3, target.end(), 'y');
}

#if SIZE_MAX > UINT32_MAX
TEST(UninitializedMemoryHacks, stringWithNarrowSizeTypeRejectsOverflow) {
  using Size = unsigned int;
  using Alloc = AlignedStatefulAllocator<char, Size>;
  using String = std::basic_string<char, std::char_traits<char>, Alloc>;
  String target("abc", Alloc(23));
  constexpr auto overflow = std::size_t{(std::numeric_limits<Size>::max)()} + 1;

  EXPECT_THROW(
      folly::resizeWithoutInitialization(target, overflow), std::length_error);
  EXPECT_EQ(target.size(), 3u);
  EXPECT_STREQ(target.c_str(), "abc");
}
#endif

#endif

#if defined(FOLLY_DETAIL_UNINIT_USE_LIBCXX_STRING_LAYOUT)

namespace {

template <typename String, auto Rep>
struct uninit_libcxx_string_layout_witness {
  friend void uninit_libcxx_check_string_layout(String& s) {
    using Layout = folly::detail::uninit_libcxx_string_layout<String>;
    using ShortSize = typename Layout::short_size;
    const auto& storage = s.*Rep;
#if _LIBCPP_VERSION < 200000
    const auto& rep = storage.first();
#else
    const auto& rep = storage;
#endif
    const auto bytes = std::as_bytes(std::span(std::addressof(s), 1));
    static_assert(sizeof(typename Layout::long_layout) == sizeof(rep.__l));
    static_assert(Layout::short_storage_size == sizeof(rep.__s));
    ASSERT_EQ(
        bytes.data(), reinterpret_cast<const std::byte*>(std::addressof(rep)));
    EXPECT_EQ(
        bytes.data() + Layout::short_data_offset,
        reinterpret_cast<const std::byte*>(rep.__s.__data_));

    ShortSize tag{};
    tag.size = static_cast<unsigned char>(s.size());
    EXPECT_EQ(
        bytes[Layout::short_size_offset],
        std::as_bytes(std::span(std::addressof(tag), 1)).front());

    s.reserve(s.capacity() + 1);
    EXPECT_EQ(
        bytes.data() + Layout::long_size_offset,
        reinterpret_cast<const std::byte*>(std::addressof(rep.__l.__size_)));
  }
};

using uninit_libcxx_wide_string = std::basic_string<
    char32_t,
    std::char_traits<char32_t>,
    AlignedStatefulAllocator<char32_t>>;

void uninit_libcxx_check_string_layout(std::string&);
void uninit_libcxx_check_string_layout(uninit_libcxx_wide_string&);
#if _LIBCPP_VERSION < 200000
template struct uninit_libcxx_string_layout_witness<
    std::string,
    &std::string::__r_>;
template struct uninit_libcxx_string_layout_witness<
    uninit_libcxx_wide_string,
    &uninit_libcxx_wide_string::__r_>;
#else
template struct uninit_libcxx_string_layout_witness<
    std::string,
    &std::string::__rep_>;
template struct uninit_libcxx_string_layout_witness<
    uninit_libcxx_wide_string,
    &uninit_libcxx_wide_string::__rep_>;
#endif

template <typename String>
void uninit_libcxx_expect_string_growth(
    String& actual, String& expected, std::size_t n) {
  const auto old_size = actual.size();
  expected.resize(n, 'x');
  folly::resizeWithoutInitialization(actual, n);
  ASSERT_EQ(actual.size(), expected.size());
  std::fill(actual.data() + old_size, actual.data() + n, 'x');
  EXPECT_EQ(actual, expected);
  EXPECT_EQ(actual.capacity(), expected.capacity());
}

template <typename T>
struct uninit_libcxx_bounded_allocator {
  using value_type = T;

  T* allocate(std::size_t n) { return std::allocator<T>{}.allocate(n); }
  void deallocate(T* p, std::size_t n) { std::allocator<T>{}.deallocate(p, n); }
  constexpr std::size_t max_size() const noexcept { return 1048; }
  bool operator==(const uninit_libcxx_bounded_allocator&) const = default;
};

class UninitializedMemoryHacksLibcxxString : public testing::Test {};

} // namespace

TEST_F(UninitializedMemoryHacksLibcxxString, representationMatchesLibrary) {
  std::string standard("abc");
  uninit_libcxx_wide_string wide(
      U"abc", AlignedStatefulAllocator<char32_t>{23});
  uninit_libcxx_check_string_layout(standard);
  uninit_libcxx_check_string_layout(wide);
}

TEST_F(UninitializedMemoryHacksLibcxxString, growthMatchesLibcxx) {
  std::string actual;
  std::string expected;
  uninit_libcxx_expect_string_growth(actual, expected, expected.capacity() + 1);
  uninit_libcxx_expect_string_growth(actual, expected, expected.capacity() + 1);
  uninit_libcxx_expect_string_growth(
      actual, expected, 3 * expected.capacity() + 1);
}

TEST_F(UninitializedMemoryHacksLibcxxString, growthNearMaxKeepsStringValid) {
  using Alloc = uninit_libcxx_bounded_allocator<char>;
  using String = std::basic_string<char, std::char_traits<char>, Alloc>;
  String actual("prefix");
  actual.reserve(639);
  const auto capacity = actual.capacity();
  const auto max_size = actual.max_size();

  EXPECT_THROW(
      folly::resizeWithoutInitialization(actual, max_size + 1),
      std::length_error);
  EXPECT_EQ(actual.capacity(), capacity);
  EXPECT_EQ(actual, "prefix");

  folly::resizeWithoutInitialization(actual, max_size);
  ASSERT_EQ(actual.size(), max_size);
  EXPECT_GE(actual.capacity(), max_size);
  EXPECT_LT(actual.capacity(), Alloc{}.max_size());
  EXPECT_EQ(actual.data()[max_size], '\0');
  std::fill(actual.data() + 6, actual.data() + max_size, 'x');
  EXPECT_EQ(
      std::string_view(actual), "prefix" + std::string(max_size - 6, 'x'));
}

#endif

TEST(UninitializedMemoryHacks, randomVectorChar) {
  testRandom<std::vector<char>>();
}

TEST(UninitializedMemoryHacks, randomVectorByte) {
  testRandom<std::vector<uint8_t>>();
}

TEST(UninitializedMemoryHacks, randomVectorInt) {
  testRandom<std::vector<int>>();
}

namespace {

template <typename C, typename... A>
using detect_resize_without_initialization =
    decltype(folly::resizeWithoutInitialization(
        std::declval<C&>(), std::declval<A>()...));

template <typename Value>
struct MemberResizeContainer {
  using value_type = Value;
  using size_type = std::size_t;
  size_type resizedTo = 0;
  bool memberCalled = false;
  void resize_without_initialization(size_type n) {
    memberCalled = true;
    resizedTo = n;
  }
};

struct NoResizeContainer {
  using value_type = int;
};

} // namespace

static_assert(
    folly::is_detected_v<
        detect_resize_without_initialization,
        MemberResizeContainer<int>,
        std::size_t>,
    "a resize_without_initialization member with a trivial value_type must be detected");
static_assert(
    !folly::is_detected_v<
        detect_resize_without_initialization,
        MemberResizeContainer<std::string>,
        std::size_t>,
    "the member path must be gated on a trivially destructible value_type");
static_assert(
    !folly::is_detected_v<
        detect_resize_without_initialization,
        NoResizeContainer,
        std::size_t>,
    "a container with neither a member nor std support must not be detected");
static_assert(
    folly::is_detected_v<
        detect_resize_without_initialization,
        std::vector<int>,
        std::size_t>,
    "std::vector<int> must remain detected via the default path");
static_assert(
    folly::is_detected_v<
        detect_resize_without_initialization,
        std::string,
        std::size_t>,
    "std::string must remain detected via the default path");

TEST(UninitializedMemoryHacks, dispatchesToMember) {
  MemberResizeContainer<int> target;
  folly::resizeWithoutInitialization(target, 42);
  EXPECT_TRUE(target.memberCalled);
  EXPECT_EQ(target.resizedTo, 42u);
}

// The libc++ std_vector_layout mirror stands in for the private vector
// members. Check that its end pointer, and the offset folly writes, are at the
// library's own member, which an explicit instantiation may name.
#if defined(_LIBCPP_VECTOR)

namespace {

template <typename Vector, auto End>
struct LibraryVectorEnd {
  friend std::size_t libraryVectorEndOffset(Vector const& v) {
    return reinterpret_cast<char const*>(&(v.*End)) -
        reinterpret_cast<char const*>(&v);
  }
};

std::size_t libraryVectorEndOffset(std::vector<char> const& v);
std::size_t libraryVectorEndOffset(std::vector<double> const& v);
template struct LibraryVectorEnd<std::vector<char>, &std::vector<char>::__end_>;
template struct LibraryVectorEnd<
    std::vector<double>,
    &std::vector<double>::__end_>;

// Offset of __end_ in folly's mirror, taken from an object rather than
// offsetof, which warns when the allocator has state.
template <typename Vector>
std::size_t mirrorVectorEndOffset() {
  folly::detail::std_vector_layout<
      typename Vector::value_type,
      typename Vector::allocator_type>
      m;
  return reinterpret_cast<char const*>(&m.__end_) -
      reinterpret_cast<char const*>(&m);
}

template <typename Vector>
void checkVectorEndOffset() {
  auto const library = libraryVectorEndOffset(Vector());
  EXPECT_EQ(library, mirrorVectorEndOffset<Vector>());
  EXPECT_EQ(
      library, folly::detail::kVectorEndOffset<typename Vector::value_type>);
}

} // namespace

TEST(UninitializedMemoryHacks, vectorLayoutMatchesLibrary) {
  checkVectorEndOffset<std::vector<char>>();
  checkVectorEndOffset<std::vector<double>>();
}

#endif

// We are deliberately putting this at the bottom to make sure it can follow use
FOLLY_DECLARE_STRING_RESIZE_WITHOUT_INIT(char8_t)
FOLLY_DECLARE_VECTOR_RESIZE_WITHOUT_INIT(int)
