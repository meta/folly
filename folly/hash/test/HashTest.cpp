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

#include <folly/hash/Hash.h>

#include <stdint.h>

#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <folly/Conv.h>
#include <folly/MapUtil.h>
#include <folly/Random.h>
#include <folly/Range.h>
#include <folly/lang/cstring_view.h>
#include <folly/portability/GTest.h>

using namespace folly::hash;

TEST(Hash, Test128To64) {
  constexpr uint64_t upper = 12345678910111213ULL;
  constexpr uint64_t lower = 141516171819202122ULL;
  EXPECT_NE(hash_128_to_64(upper, lower), hash_128_to_64(lower, upper));
  EXPECT_EQ(
      commutative_hash_128_to_64(upper, lower),
      commutative_hash_128_to_64(lower, upper));
}

TEST(Hash, TWangMix64) {
  uint64_t i1 = 0x78a87873e2d31dafULL;
  uint64_t i1_res = 3389151152926383528ULL;
  EXPECT_EQ(i1_res, twang_mix64(i1));
  EXPECT_EQ(i1, twang_unmix64(i1_res));

  uint64_t i2 = 0x0123456789abcdefULL;
  uint64_t i2_res = 3061460455458984563ull;
  EXPECT_EQ(i2_res, twang_mix64(i2));
  EXPECT_EQ(i2, twang_unmix64(i2_res));
}

namespace {
void checkTWang(uint64_t r) {
  uint64_t result = twang_mix64(r);
  EXPECT_EQ(r, twang_unmix64(result));
}
} // namespace

TEST(Hash, TWangUnmix64) {
  // We'll try (1 << i), (1 << i) + 1, (1 << i) - 1
  for (int i = 1; i < 64; i++) {
    checkTWang((uint64_t(1) << i) - 1);
    checkTWang(uint64_t(1) << i);
    checkTWang((uint64_t(1) << i) + 1);
  }
}

TEST(Hash, MoremurMix64) {
  uint64_t i1 = UINT64_C(0x78a87873e2d31daf);
  uint64_t i1_res = UINT64_C(0x7fa1ca2f4b7f3aeb);
  EXPECT_EQ(i1_res, moremur_mix64(i1));
  EXPECT_EQ(i1, moremur_unmix64(i1_res));

  uint64_t i2 = UINT64_C(0x0123456789abcdef);
  uint64_t i2_res = UINT64_C(0x6d97305f56288c62);
  EXPECT_EQ(i2_res, moremur_mix64(i2));
  EXPECT_EQ(i2, moremur_unmix64(i2_res));
}

namespace {
void checkMoremur(uint64_t r) {
  uint64_t result = moremur_mix64(r);
  EXPECT_EQ(r, moremur_unmix64(result));
}
} // namespace

TEST(Hash, MoremurUnmix64) {
  // We'll try (1 << i), (1 << i) + 1, (1 << i) - 1
  for (int i = 1; i < 64; i++) {
    checkMoremur((uint64_t(1) << i) - 1);
    checkMoremur(uint64_t(1) << i);
    checkMoremur((uint64_t(1) << i) + 1);
  }
}

TEST(Hash, TWang32From64) {
  uint64_t i1 = 0x78a87873e2d31dafULL;
  uint32_t i1_res = 1525586863ul;
  EXPECT_EQ(twang_32from64(i1), i1_res);

  uint64_t i2 = 0x0123456789abcdefULL;
  uint32_t i2_res = 2918899159ul;
  EXPECT_EQ(twang_32from64(i2), i2_res);
}

TEST(Hash, JenkinsRevMix32) {
  uint32_t i1 = 3805486511ul;
  uint32_t i1_res = 381808021ul;
  EXPECT_EQ(i1_res, jenkins_rev_mix32(i1));
  EXPECT_EQ(i1, jenkins_rev_unmix32(i1_res));

  uint32_t i2 = 2309737967ul;
  uint32_t i2_res = 1834777923ul;
  EXPECT_EQ(i2_res, jenkins_rev_mix32(i2));
  EXPECT_EQ(i2, jenkins_rev_unmix32(i2_res));
}

namespace {
void checkJenkins(uint32_t r) {
  uint32_t result = jenkins_rev_mix32(r);
  EXPECT_EQ(r, jenkins_rev_unmix32(result));
}
} // namespace

TEST(Hash, JenkinsRevUnmix32) {
  // We'll try (1 << i), (1 << i) + 1, (1 << i) - 1
  for (int i = 1; i < 32; i++) {
    checkJenkins((1U << i) - 1);
    checkJenkins(1U << i);
    checkJenkins((1U << i) + 1);
  }
}

TEST(Hash, LowbiasMix32) {
  uint32_t i1 = UINT32_C(0x12345678);
  uint32_t i1_res = UINT32_C(0x16e776bd);
  EXPECT_EQ(i1_res, lowbias_mix32(i1));
  EXPECT_EQ(i1, lowbias_unmix32(i1_res));

  uint32_t i2 = UINT32_C(0xdeadbeef);
  uint32_t i2_res = UINT32_C(0x2a2acaf2);
  EXPECT_EQ(i2_res, lowbias_mix32(i2));
  EXPECT_EQ(i2, lowbias_unmix32(i2_res));
}

namespace {
void checkLowbias(uint32_t r) {
  uint32_t result = lowbias_mix32(r);
  EXPECT_EQ(r, lowbias_unmix32(result));
}
} // namespace

TEST(Hash, LowbiasUnmix32) {
  // We'll try (1 << i), (1 << i) + 1, (1 << i) - 1
  for (int i = 1; i < 32; i++) {
    checkLowbias((1U << i) - 1);
    checkLowbias(1U << i);
    checkLowbias((1U << i) + 1);
  }
}

TEST(Hash, hasher) {
  // Basically just confirms that things compile ok.
  std::unordered_map<int32_t, int32_t, folly::hasher<int32_t>> m;
  m.insert(std::make_pair(4, 5));
  EXPECT_EQ(get_default(m, 4), 5);
}

TEST(Hash, integralTypes) {
  // Basically just confirms that things compile ok.
  std::unordered_set<size_t> hashes;
  folly::Hash hasher;
  hashes.insert(hasher((char)1));
  hashes.insert(hasher((signed char)2));
  hashes.insert(hasher((unsigned char)3));
  hashes.insert(hasher((short)4));
  hashes.insert(hasher((signed short)5));
  hashes.insert(hasher((unsigned short)6));
  hashes.insert(hasher((int)7));
  hashes.insert(hasher((signed int)8));
  hashes.insert(hasher((unsigned int)9));
  hashes.insert(hasher((long)10));
  hashes.insert(hasher((signed long)11));
  hashes.insert(hasher((unsigned long)12));
  hashes.insert(hasher((long long)13));
  hashes.insert(hasher((signed long long)14));
  hashes.insert(hasher((unsigned long long)15));
  hashes.insert(hasher((int8_t)16));
  hashes.insert(hasher((uint8_t)17));
  hashes.insert(hasher((int16_t)18));
  hashes.insert(hasher((uint16_t)19));
  hashes.insert(hasher((int32_t)20));
  hashes.insert(hasher((uint32_t)21));
  hashes.insert(hasher((int64_t)22));
  hashes.insert(hasher((uint64_t)23));
  hashes.insert(hasher((size_t)24));

  size_t setSize = 24;
#if FOLLY_HAVE_INT128_T
  hashes.insert(hasher((__int128_t)25));
  hashes.insert(hasher((__uint128_t)26));
  setSize += 2;
#endif
  EXPECT_EQ(setSize, hashes.size());
}

namespace {
enum class TestEnum {
  MIN = 0,
  ITEM = 1,
  MAX = 2,
};

enum class TestBigEnum : uint64_t {
  ITEM = 1,
};

struct TestStruct {};
} // namespace

namespace std {
template <>
struct hash<TestEnum> {
  std::size_t operator()(TestEnum const& e) const noexcept {
    return hash<int>()(static_cast<int>(e));
  }
};

template <>
struct hash<TestStruct> {
  [[maybe_unused]] std::size_t operator()(TestStruct const&) const noexcept {
    return 0;
  }
};
} // namespace std

namespace {
thread_local size_t allocatedMemorySize{0};

template <class T>
class TestAlloc {
 public:
  using Alloc = std::allocator<T>;
  using AllocTraits = std::allocator_traits<Alloc>;
  using value_type = typename AllocTraits::value_type;

  using pointer = typename AllocTraits::pointer;
  using const_pointer = typename AllocTraits::const_pointer;
  using reference = value_type&;
  using const_reference = value_type const&;
  using size_type = typename AllocTraits::size_type;

  using propagate_on_container_swap = std::true_type;
  using propagate_on_container_copy_assignment = std::true_type;
  using propagate_on_container_move_assignment = std::true_type;

  TestAlloc() {}

  template <class T2>
  TestAlloc(TestAlloc<T2> const& other) noexcept : a_(other.a_) {}

  template <class T2>
  TestAlloc& operator=(TestAlloc<T2> const& other) noexcept {
    a_ = other.a_;
    return *this;
  }

  template <class T2>
  TestAlloc(TestAlloc<T2>&& other) noexcept : a_(std::move(other.a_)) {}

  template <class T2>
  TestAlloc& operator=(TestAlloc<T2>&& other) noexcept {
    a_ = std::move(other.a_);
    return *this;
  }

  static size_t getAllocatedMemorySize() { return allocatedMemorySize; }

  static void resetTracking() { allocatedMemorySize = 0; }

  T* allocate(size_t n) {
    allocatedMemorySize += n * sizeof(T);
    return a_.allocate(n);
  }
  void deallocate(T* p, size_t n) {
    allocatedMemorySize -= n * sizeof(T);
    a_.deallocate(p, n);
  }

 private:
  std::allocator<T> a_;

  template <class U>
  friend class TestAlloc;
};

template <class T1, class T2>
bool operator==(TestAlloc<T1> const&, TestAlloc<T2> const&) {
  return true;
}

template <class T1, class T2>
bool operator!=(TestAlloc<T1> const&, TestAlloc<T2> const&) {
  return false;
}

template <class M, class A>
std::vector<size_t> getStats(size_t iter) {
  std::vector<size_t> ret;
  ret.reserve(iter);
  A::resetTracking();
  M m;
  ret.push_back(A::getAllocatedMemorySize());
  for (size_t i = 1; i < iter; ++i) {
    m.insert(
        std::make_pair(
            folly::to<typename M::key_type>(i), typename M::mapped_type{}));
    ret.push_back(A::getAllocatedMemorySize());
  }
  return ret;
}

template <typename K, typename V, typename H>
void testNoCachedHashCode() {
  using A = TestAlloc<std::pair<const K, V>>;
  using M = std::unordered_map<K, V, std::hash<K>, std::equal_to<K>, A>;
  using MActual = std::unordered_map<K, V, H, std::equal_to<K>, A>;
  constexpr int kIter = 10;
  auto expected = getStats<M, A>(kIter);
  auto actual = getStats<MActual, A>(kIter);
  ASSERT_EQ(expected.size(), actual.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    ASSERT_EQ(expected[i], actual[i]);
  }
}
} // namespace

TEST(Hash, noCachedHashCode) {
  testNoCachedHashCode<bool, char, folly::hasher<bool>>();
  testNoCachedHashCode<int, char, folly::hasher<int>>();
  testNoCachedHashCode<double, char, folly::hasher<double>>();
  testNoCachedHashCode<TestEnum, char, folly::hasher<TestEnum>>();

  testNoCachedHashCode<bool, std::string, folly::Hash>();
  testNoCachedHashCode<int, std::string, folly::Hash>();
  testNoCachedHashCode<double, std::string, folly::Hash>();
  testNoCachedHashCode<TestEnum, std::string, folly::Hash>();
}

TEST(Hash, integerConversion) {
  folly::hasher<uint64_t> h;
  uint64_t k = 10;
  EXPECT_EQ(h(k), h(10));
}

#if FOLLY_HAVE_INT128_T
TEST(Hash, int128StdHash) {
  std::unordered_set<__int128> hs;
  hs.insert(__int128_t{1});
  hs.insert(__int128_t{2});
  EXPECT_EQ(2, hs.size());

  std::set<unsigned __int128> s;
  s.insert(static_cast<unsigned __int128>(1));
  s.insert(static_cast<unsigned __int128>(2));
  EXPECT_EQ(2, s.size());
}
#endif

TEST(Hash, floatTypes) {
  folly::Hash hasher;

  EXPECT_EQ(hasher(0.0f), hasher(-0.0f));
  EXPECT_EQ(hasher(0.0), hasher(-0.0));

  // Basically just confirms that things compile ok.
  std::unordered_set<size_t> hashes;
  hashes.insert(hasher(0.0f));
  hashes.insert(hasher(0.1f));
  hashes.insert(hasher(0.2));
  hashes.insert(hasher(0.2f));
  hashes.insert(hasher(-0.3));
  hashes.insert(hasher(-0.3f));

  EXPECT_EQ(6, hashes.size());
}

// Not a full hasher since only handles one type
class TestHasher {
 public:
  size_t operator()(const std::pair<int, int>& p) const {
    return p.first + p.second;
  }
};

template <typename T, typename... Ts>
size_t hash_combine_test(const T& t, const Ts&... ts) {
  return hash_combine_generic(TestHasher{}, t, ts...);
}

#if FOLLY_STD_HASH_PAIR_TUPLE
TEST(Hash, pair) {
  auto a = std::make_pair(1, 2);
  auto b = std::make_pair(3, 4);
  auto c = std::make_pair(1, 2);
  auto d = std::make_pair(2, 1);
  EXPECT_EQ(hash_combine(a), hash_combine(c));
  EXPECT_NE(hash_combine(b), hash_combine(c));
  EXPECT_NE(hash_combine(d), hash_combine(c));

  // With composition
  EXPECT_EQ(hash_combine(a, b), hash_combine(c, b));
  // Test order dependence
  EXPECT_NE(hash_combine(a, b), hash_combine(b, a));

  // Test with custom hasher
  EXPECT_EQ(hash_combine_test(a), hash_combine_test(c));
  // 3 + 4 != 1 + 2
  EXPECT_NE(hash_combine_test(b), hash_combine_test(c));
  // This time, thanks to a terrible hash function, these are equal
  EXPECT_EQ(hash_combine_test(d), hash_combine_test(c));
  // With composition
  EXPECT_EQ(hash_combine_test(a, b), hash_combine_test(c, b));
  // Test order dependence
  EXPECT_NE(hash_combine_test(a, b), hash_combine_test(b, a));
  // Again, 1 + 2 == 2 + 1
  EXPECT_EQ(hash_combine_test(a, b), hash_combine_test(d, b));
}
#endif // FOLLY_STD_HASH_PAIR_TUPLE

TEST(Hash, hashCombine) {
  EXPECT_TRUE(noexcept(hash_combine(1, 2)));
  EXPECT_NE(hash_combine(1, 2), hash_combine(2, 1));
}

TEST(Hash, hashBool) {
  const auto hash = folly::Hash();
  EXPECT_NE(hash(true), hash(false));
}

TEST(Hash, hashBool10) {
  const auto hash = folly::Hash();
  std::set<size_t> values;
  for (bool b1 : {false, true}) {
    for (bool b2 : {false, true}) {
      for (bool b3 : {false, true}) {
        for (bool b4 : {false, true}) {
          for (bool b5 : {false, true}) {
            for (bool b6 : {false, true}) {
              for (bool b7 : {false, true}) {
                for (bool b8 : {false, true}) {
                  for (bool b9 : {false, true}) {
                    for (bool b10 : {false, true}) {
                      values.insert(
                          hash(b1, b2, b3, b4, b5, b6, b7, b8, b9, b10));
                    }
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  EXPECT_EQ(values.size(), 1 << 10);
}

#if FOLLY_STD_HASH_PAIR_TUPLE
TEST(Hash, stdTuple) {
  using tuple3 = std::tuple<int64_t, std::string, int32_t>;
  tuple3 t(42, "foo", 1);

  std::unordered_map<tuple3, std::string> m;
  m[t] = "bar";
  EXPECT_EQ("bar", m[t]);
}
#endif // FOLLY_STD_HASH_PAIR_TUPLE

TEST(Hash, stdEmptyTuple) {
  std::unordered_map<std::tuple<>, std::string, folly::Hash> m;
  m[{}] = "foo";
  EXPECT_EQ(m[{}], "foo");

  folly::hasher<std::tuple<>> h;
  EXPECT_EQ(h({}), 0);
}

TEST(Hash, enumType) {
  const auto hash = folly::Hash();

  enum class Enum32 : int32_t { Foo, Bar };
  EXPECT_EQ(hash(static_cast<int32_t>(Enum32::Foo)), hash(Enum32::Foo));
  EXPECT_EQ(hash(static_cast<int32_t>(Enum32::Bar)), hash(Enum32::Bar));
  EXPECT_NE(hash(Enum32::Foo), hash(Enum32::Bar));

  std::unordered_map<Enum32, std::string, folly::Hash> m32;
  m32[Enum32::Foo] = "foo";
  EXPECT_EQ("foo", m32[Enum32::Foo]);

  enum class Enum64 : int64_t { Foo, Bar };
  EXPECT_EQ(hash(static_cast<int64_t>(Enum64::Foo)), hash(Enum64::Foo));
  EXPECT_EQ(hash(static_cast<int64_t>(Enum64::Bar)), hash(Enum64::Bar));
  EXPECT_NE(hash(Enum64::Foo), hash(Enum64::Bar));

  std::unordered_map<Enum64, std::string, folly::Hash> m64;
  m64[Enum64::Foo] = "foo";
  EXPECT_EQ("foo", m64[Enum64::Foo]);
}

TEST(Hash, pairFollyHash) {
  using pair2 = std::pair<int64_t, int32_t>;
  pair2 p(42, 1);

  std::unordered_map<pair2, std::string, folly::Hash> m;
  m[p] = "bar";
  EXPECT_EQ("bar", m[p]);
}

TEST(Hash, tupleFollyHash) {
  using tuple3 = std::tuple<int64_t, int32_t, int32_t>;
  tuple3 t(42, 1, 1);

  std::unordered_map<tuple3, std::string, folly::Hash> m;
  m[t] = "bar";
  EXPECT_EQ("bar", m[t]);
}

namespace {
template <class T>
size_t hash_vector(const std::vector<T>& v) {
  return hash_range(v.begin(), v.end());
}
} // namespace

TEST(Hash, hashRange) {
  EXPECT_EQ(hash_vector<int32_t>({1, 2}), hash_vector<int16_t>({1, 2}));
  EXPECT_NE(hash_vector<int>({2, 1}), hash_vector<int>({1, 2}));
  EXPECT_EQ(hash_vector<int>({}), hash_vector<float>({}));
}

TEST(Hash, commutativeHashCombine) {
  EXPECT_EQ(
      commutative_hash_combine_value_generic(
          folly::Hash{}(12345ul), folly::Hash{}, 6789ul),
      commutative_hash_combine_value_generic(
          folly::Hash{}(6789ul), folly::Hash{}, 12345ul));

  std::vector<int> v = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  std::random_device rd;
  std::mt19937 g(rd());
  auto h = commutative_hash_combine_range(v.begin(), v.end());
  for (int i = 0; i < 100; i++) {
    std::shuffle(v.begin(), v.end(), g);
    EXPECT_EQ(h, commutative_hash_combine_range(v.begin(), v.end()));
  }
  EXPECT_NE(
      h,
      commutative_hash_combine_range_generic(
          /* seed = */ 0xdeadbeef, folly::Hash{}, v.begin(), v.end()));
  EXPECT_NE(
      h, commutative_hash_combine_range(v.begin(), v.begin() + (v.size() - 1)));

  EXPECT_EQ(h, commutative_hash_combine(1, 2, 3, 4, 5, 6, 7, 8, 9, 10));
  EXPECT_EQ(h, commutative_hash_combine(10, 2, 3, 4, 5, 6, 7, 8, 9, 1));

  EXPECT_EQ(
      commutative_hash_combine(12345, 6789),
      commutative_hash_combine(6789, 12345));
}

#if FOLLY_STD_HASH_PAIR_TUPLE
TEST(Hash, stdTupleDifferentHash) {
  using tuple3 = std::tuple<int64_t, std::string, int32_t>;
  tuple3 t1(42, "foo", 1);
  tuple3 t2(9, "bar", 3);
  tuple3 t3(42, "foo", 3);

  EXPECT_NE(std::hash<tuple3>()(t1), std::hash<tuple3>()(t2));
  EXPECT_NE(std::hash<tuple3>()(t1), std::hash<tuple3>()(t3));
}
#endif // FOLLY_STD_HASH_PAIR_TUPLE

TEST(Hash, Strings) {
  using namespace folly;

  StringPiece a1 = "10050517", b1 = "51107032", a2 = "10050518",
              b2 = "51107033", a3 = "10050519", b3 = "51107034",
              a4 = "10050525", b4 = "51107040";
  Range<const wchar_t*> w1 = range(L"10050517"), w2 = range(L"51107032"),
                        w3 = range(L"10050518"), w4 = range(L"51107033");
  Hash h2;
  EXPECT_NE(h2(a1), h2(b1));
  EXPECT_NE(h2(a1), h2(b1));
  EXPECT_NE(h2(a2), h2(b2));
  EXPECT_NE(h2(a3), h2(b3));
  EXPECT_NE(h2(ByteRange(a1)), h2(ByteRange(b1)));
  EXPECT_NE(h2(ByteRange(a2)), h2(ByteRange(b2)));
  EXPECT_NE(h2(ByteRange(a3)), h2(ByteRange(b3)));
  EXPECT_NE(h2(ByteRange(a4)), h2(ByteRange(b4)));
  EXPECT_NE(h2(w1), h2(w2));
  EXPECT_NE(h2(w1), h2(w3));
  EXPECT_NE(h2(w2), h2(w4));

  // Check compatibility with std::string.
  EXPECT_EQ(h2(a1), h2(a1.str()));
  EXPECT_EQ(h2(a2), h2(a2.str()));
  EXPECT_EQ(h2(a3), h2(a3.str()));
  EXPECT_EQ(h2(a4), h2(a4.str()));

  // Check compatibility with std::string_view.
  EXPECT_EQ(h2(a1), h2(std::string_view{a1}));
  EXPECT_EQ(h2(a2), h2(std::string_view{a2}));
  EXPECT_EQ(h2(a3), h2(std::string_view{a3}));
  EXPECT_EQ(h2(a4), h2(std::string_view{a4}));
}

namespace {
void deletePointer(const std::unique_ptr<std::string>&) {}
void deletePointer(const std::shared_ptr<std::string>&) {}
void deletePointer(std::string* pointer) {
  delete pointer;
}

template <template <typename...> class PtrType>
void pointerTestWithFollyHash() {
  std::unordered_set<PtrType<std::string>, folly::Hash> set;

  for (auto i = 0; i < 1000; ++i) {
    auto random = PtrType<std::string>{
        new std::string{folly::to<std::string>(folly::Random::rand64())}};
    set.insert(std::move(random));
  }

  for (auto& pointer : set) {
    EXPECT_TRUE(set.find(pointer) != set.end());
    deletePointer(pointer);
  }
}

template <typename T>
using Pointer = T*;
} // namespace

TEST(Hash, UniquePtr) {
  pointerTestWithFollyHash<std::unique_ptr>();
}

TEST(Hash, SharedPtr) {
  pointerTestWithFollyHash<std::shared_ptr>();
}

TEST(Hash, Pointer) {
  pointerTestWithFollyHash<Pointer>();

  EXPECT_TRUE((
      std::is_same<
          folly::hasher<std::string*>::folly_is_avalanching,
          folly::hasher<std::unique_ptr<std::string>>::folly_is_avalanching>::
          value));

  EXPECT_TRUE((
      std::is_same<
          folly::hasher<std::string*>::folly_is_avalanching,
          folly::hasher<std::shared_ptr<std::string>>::folly_is_avalanching>::
          value));
}

template <typename T>
struct FNVTestParam {
  std::string in;
  T out;
};
using FNV32TestParam = FNVTestParam<uint32_t>;
using FNV64TestParam = FNVTestParam<uint64_t>;

class FNV32Test : public ::testing::TestWithParam<FNV32TestParam> {};
class FNV64Test : public ::testing::TestWithParam<FNV64TestParam> {};

TEST_P(FNV32Test, Fnva32Buf) {
  EXPECT_EQ(
      GetParam().out, fnva32_buf(GetParam().in.data(), GetParam().in.size()));
}

TEST_P(FNV64Test, Fnva64Buf) {
  EXPECT_EQ(
      GetParam().out, fnva64_buf(GetParam().in.data(), GetParam().in.size()));
}

TEST_P(FNV32Test, Fnva32) {
  EXPECT_EQ(GetParam().out, fnva32(GetParam().in));
}

TEST_P(FNV64Test, Fnva64) {
  EXPECT_EQ(GetParam().out, fnva64(GetParam().in));
}

TEST_P(FNV32Test, Fnva32Partial) {
  size_t partialLen = GetParam().in.size() / 2;
  auto data = GetParam().in.data();
  auto partial = fnva32_buf(data, partialLen);
  EXPECT_EQ(
      GetParam().out,
      fnva32_buf(
          data + partialLen, GetParam().in.size() - partialLen, partial));
}

TEST_P(FNV64Test, Fnva64Partial) {
  size_t partialLen = GetParam().in.size() / 2;
  auto data = GetParam().in.data();
  auto partial = fnva64_buf(data, partialLen);
  EXPECT_EQ(
      GetParam().out,
      fnva64_buf(
          data + partialLen, GetParam().in.size() - partialLen, partial));
}

// Taken from http://www.isthe.com/chongo/src/fnv/test_fnv.c
INSTANTIATE_TEST_SUITE_P(
    FNV32Testing,
    FNV32Test,
    ::testing::Values(
        FNV32TestParam{
            "foobar", // 11
            0xbf9cf968},
        FNV32TestParam{
            "chongo was here!\n", // 39
            0xd49930d5},
        FNV32TestParam{
            "127.0.0.3", // 106,
            0x06a3cdf8},
        FNV32TestParam{
            "http://en.wikipedia.org/wiki/Fowler_Noll_Vo_hash", // 126
            0xdd16ef45},
        FNV32TestParam{
            "http://norvig.com/21-days.html", // 136
            0xeb08bfba}));

// Taken from http://www.isthe.com/chongo/src/fnv/test_fnv.c
INSTANTIATE_TEST_SUITE_P(
    FNV64Testing,
    FNV64Test,
    ::testing::Values(
        FNV64TestParam{
            "foobar", // 11
            0x85944171f73967e8},
        FNV64TestParam{
            "chongo was here!\n", // 39
            0x46810940eff5f915},
        FNV64TestParam{
            "127.0.0.3", // 106,
            0xaabafc7104d91158},
        FNV64TestParam{
            "http://en.wikipedia.org/wiki/Fowler_Noll_Vo_hash", // 126
            0xd9b957fb7fe794c5},
        FNV64TestParam{
            "http://norvig.com/21-days.html", // 136
            0x07aaa640476e0b9a}));

//////// static checks

static constexpr bool k32Bit = sizeof(std::size_t) == 4;

static_assert(!folly::IsAvalanchingHasher<std::hash<int>, int>::value);
static_assert(
    !folly::IsAvalanchingHasher<std::hash<char const*>, char const*>::value);
static_assert(!folly::IsAvalanchingHasher<std::hash<float>, float>::value);
static_assert(!folly::IsAvalanchingHasher<std::hash<double>, double>::value);
static_assert(
    !folly::IsAvalanchingHasher<std::hash<long double>, long double>::value);
static_assert(
    folly::IsAvalanchingHasher<std::hash<std::string>, std::string>::value);
static_assert(
    folly::IsAvalanchingHasher<std::hash<std::string_view>, std::string_view>::
        value);
static_assert(
    !folly::IsAvalanchingHasher<std::hash<TestEnum>, TestEnum>::value);
static_assert(
    !folly::IsAvalanchingHasher<std::hash<TestStruct>, TestStruct>::value);

static_assert(
    !folly::IsAvalanchingHasher<folly::transparent<std::hash<int>>, int>::
        value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::transparent<std::hash<std::string>>,
        std::string>::value);

#if FOLLY_STD_HASH_PAIR_TUPLE
// these come from folly/hash/Hash.h
static_assert( //
    folly::IsAvalanchingHasher<
        std::hash<std::pair<int, int>>,
        std::pair<int, int>>::value);
static_assert(
    !folly::IsAvalanchingHasher<std::hash<std::tuple<int>>, std::tuple<int>>::
        value);
static_assert( //
    folly::IsAvalanchingHasher<
        std::hash<std::tuple<std::string>>,
        std::tuple<std::string>>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        std::hash<std::tuple<int, int>>,
        std::tuple<int, int>>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        std::hash<std::tuple<int, int, int>>,
        std::tuple<int, int, int>>::value);
#endif // FOLLY_STD_HASH_PAIR_TUPLE

static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::Hash, uint8_t>::value);
static_assert(k32Bit == folly::IsAvalanchingHasher<folly::Hash, char>::value);
static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::Hash, uint16_t>::value);
static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::Hash, int16_t>::value);
static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::Hash, uint32_t>::value);
static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::Hash, int32_t>::value);
static_assert(folly::IsAvalanchingHasher<folly::Hash, uint64_t>::value);
static_assert(folly::IsAvalanchingHasher<folly::Hash, int64_t>::value);
static_assert(
    folly::IsAvalanchingHasher<folly::Hash, folly::StringPiece>::value);
static_assert(folly::IsAvalanchingHasher<folly::Hash, std::string>::value);
static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::Hash, TestEnum>::value);
static_assert(folly::IsAvalanchingHasher<folly::Hash, TestBigEnum>::value);

static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<folly::hasher<uint8_t>, uint8_t>::value);
static_assert(
    k32Bit == folly::IsAvalanchingHasher<folly::hasher<char>, char>::value);
static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<folly::hasher<uint16_t>, uint16_t>::value);
static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<folly::hasher<int16_t>, int16_t>::value);
static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<folly::hasher<uint32_t>, uint32_t>::value);
static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<folly::hasher<int32_t>, int32_t>::value);
static_assert(
    folly::IsAvalanchingHasher<folly::hasher<uint64_t>, uint64_t>::value);
static_assert(
    folly::IsAvalanchingHasher<folly::hasher<int64_t>, int64_t>::value);
static_assert(folly::IsAvalanchingHasher<folly::hasher<float>, float>::value);
static_assert(folly::IsAvalanchingHasher<folly::hasher<double>, double>::value);
static_assert(
    folly::IsAvalanchingHasher<folly::hasher<std::string>, std::string>::value);
static_assert(
    folly::IsAvalanchingHasher<folly::hasher<folly::StringPiece>, std::string>::
        value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::hasher<folly::StringPiece>,
        folly::StringPiece>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::transparent<folly::hasher<folly::StringPiece>>,
        folly::StringPiece>::value);

static_assert(
    folly::IsAvalanchingHasher<folly::hasher<std::string>, std::string>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::hasher<std::pair<int, int>>,
        std::pair<int, int>>::value);
static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<
        folly::hasher<std::tuple<int>>,
        std::tuple<int>>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::hasher<std::tuple<std::string>>,
        std::tuple<std::string>>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::hasher<std::tuple<int, int>>,
        std::tuple<int, int>>::value);
static_assert( //
    folly::IsAvalanchingHasher<
        folly::hasher<std::tuple<int, int, int>>,
        std::tuple<int, int, int>>::value);
static_assert(
    k32Bit ==
    folly::IsAvalanchingHasher<folly::hasher<TestEnum>, TestEnum>::value);
static_assert(
    folly::IsAvalanchingHasher<folly::hasher<TestBigEnum>, TestBigEnum>::value);

//////// dynamic checks

namespace {
template <typename H, typename T, typename F>
void verifyAvalanching(T initialValue, F const& advance) {
  // This doesn't check probabilities, but does verify that every bit
  // changed independently of every other bit, in both directions, when
  // traversing a sequence of dependent changes.  Note that it is NOT
  // sufficient to just use a random sequence here, because even the
  // identity function will pass.  As constructed this will require
  // 2^63 steps to complete for an identity hash, because none of the
  // transitions with on == 63 will occur until then.
  H const hasher;
  constexpr std::size_t N = sizeof(decltype(hasher(initialValue))) * 8;

  // seen[i][j] if we have seen i flip on at the same time as j went off
  bool seen[N][N] = {};
  std::size_t unseenCount = N * (N - 1);
  auto v = initialValue;
  auto h = hasher(v);
  std::size_t steps = 0;
  // wait for 95% coverage
  while (unseenCount > (N * (N - 1)) / 95) {
    ++steps;
    auto hPrev = h;
    advance(v);
    h = hasher(v);

    uint64_t delta = hPrev ^ h;
    for (std::size_t i = 0; i < N - 1; ++i) {
      if (((delta >> i) & 1) == 0) {
        continue;
      }
      // we know i flipped
      for (std::size_t j = i + 1; j < N; ++j) {
        if (((delta >> j) & 1) == 0) {
          continue;
        }
        // we know j flipped
        bool iOn = ((hPrev >> i) & 1) == 0;
        bool jOn = ((hPrev >> j) & 1) == 0;
        if (iOn != jOn) {
          auto on = iOn ? i : j;
          auto off = iOn ? j : i;
          if (!seen[on][off]) {
            seen[on][off] = true;
            --unseenCount;
          }
        }
      }
    }

    // we should actually only need a couple hundred
    ASSERT_LT(steps, 1000)
        << unseenCount << " of " << (N * (N - 1)) << " pair transitions unseen";
  }
}
} // namespace

#if FOLLY_STD_HASH_PAIR_TUPLE
TEST(Traits, stdHashPairAvalances) {
  verifyAvalanching<std::hash<std::pair<int, int>>>(
      std::make_pair(0, 0), [](std::pair<int, int>& v) { v.first++; });
}

TEST(Traits, stdHashTuple2Avalances) {
  verifyAvalanching<std::hash<std::tuple<int, int>>>(
      std::make_tuple(0, 0),
      [](std::tuple<int, int>& v) { std::get<0>(v) += 1; });
}
#endif // FOLLY_STD_HASH_PAIR_TUPLE

TEST(Traits, stdHashStringAvalances) {
  verifyAvalanching<std::hash<std::string>, std::string>(
      "00000000000000000000000000000", [](std::string& str) {
        std::size_t i = 0;
        while (str[i] == '1') {
          str[i] = '0';
          ++i;
        }
        str[i] = '1';
      });
}

TEST(Traits, stdHashStringViewAvalances) {
  verifyAvalanching<std::hash<std::string_view>, std::string>(
      "00000000000000000000000000000", [](std::string& str) {
        std::size_t i = 0;
        while (str[i] == '1') {
          str[i] = '0';
          ++i;
        }
        str[i] = '1';
      });
}

TEST(Traits, follyHashUint64Avalances) {
  verifyAvalanching<folly::Hash>(uint64_t{0}, [](uint64_t& v) { v++; });
}

TEST(Traits, follyHasherInt64Avalances) {
  verifyAvalanching<folly::hasher<int64_t>>(int64_t{0}, [](int64_t& v) {
    v++;
  });
}

TEST(Traits, follyHasherFloatAvalanches) {
  verifyAvalanching<folly::hasher<float>>(0.0f, [](float& v) { v += 1; });
}

TEST(Traits, follyHasherDoubleAvalanches) {
  verifyAvalanching<folly::hasher<double>>(0.0, [](double& v) { v += 1; });
}

TEST(HashSequence, Fold) {
  EXPECT_EQ(folly::hash::detail::hash_sequence(folly::hasher<int>{}), 0);
  EXPECT_EQ(
      folly::hash::detail::hash_sequence(folly::hasher<int>{}, 1),
      folly::hasher<int>{}(1));
  EXPECT_EQ(
      folly::hash::detail::hash_sequence(folly::hasher<int>{}, 1, 2),
      folly::hash::hash_128_to_64(
          folly::hasher<int>{}(1), folly::hasher<int>{}(2)));
  EXPECT_EQ(
      folly::hash::detail::hash_sequence(folly::hasher<int>{}, 1, 2, 3),
      folly::hash::hash_128_to_64(
          folly::hasher<int>{}(1),
          folly::hash::hash_128_to_64(
              folly::hasher<int>{}(2), folly::hasher<int>{}(3))));
}

TEST(HashSequence, TypeMix) {
  EXPECT_EQ(
      folly::hash::detail::hash_sequence(
          folly::detail::hash_one, 1, 1.0, std::string_view{"hello"}),
      folly::hash::hash_128_to_64(
          folly::hasher<int>{}(1),
          folly::hash::hash_128_to_64(
              folly::hasher<double>{}(1.0),
              folly::hasher<std::string_view>{}("hello"))));
}

TEST(HashTuple, Empty) {
  auto empty = std::make_tuple<>();
  EXPECT_EQ(
      folly::hash::detail::hash_tuple(folly::hasher<decltype(empty)>{}, empty),
      0);
}

TEST(HashTuple, Basic) {
  auto basic = std::make_tuple<int, double, std::string>(1, 1.0, "hello");
  EXPECT_EQ(
      folly::hash::detail::hash_tuple(folly::detail::hash_one, basic),
      folly::hash::hash_128_to_64(
          folly::hasher<int>{}(1),
          folly::hash::hash_128_to_64(
              folly::hasher<double>{}(1.0),
              folly::hasher<std::string>{}("hello"))));
}

TEST(Hash, cstring_view_hasher_basic) {
  folly::cstring_view svz("hello");
  std::string_view sv("hello");

  folly::hasher<folly::cstring_view> hasher_csv;
  folly::hasher<std::string_view> hasher_sv;

  EXPECT_EQ(hasher_csv(svz), hasher_sv(sv));
}

TEST(Hash, cstring_view_hasher_different_strings) {
  folly::cstring_view svz1("hello");
  folly::cstring_view svz2("world");

  folly::hasher<folly::cstring_view> hasher;

  EXPECT_NE(hasher(svz1), hasher(svz2));
}

TEST(Hash, cstring_view_hasher_empty_string) {
  folly::cstring_view svz("");
  std::string_view sv("");

  folly::hasher<folly::cstring_view> hasher_csv;
  folly::hasher<std::string_view> hasher_sv;

  EXPECT_EQ(hasher_csv(svz), hasher_sv(sv));
}

TEST(Hash, cstring_view_hasher_after_remove_prefix) {
  folly::cstring_view svz("hello world");
  svz.remove_prefix(6);

  std::string_view sv("world");

  folly::hasher<folly::cstring_view> hasher_csv;
  folly::hasher<std::string_view> hasher_sv;

  EXPECT_EQ(hasher_csv(svz), hasher_sv(sv));
}

TEST(Hash, cstring_view_hasher_consistency) {
  folly::cstring_view svz("test");
  folly::hasher<folly::cstring_view> hasher;

  size_t hash1 = hasher(svz);
  size_t hash2 = hasher(svz);

  EXPECT_EQ(hash1, hash2);
}

#if defined(__GLIBCXX__)
namespace {
struct FastHashKey {};
struct SlowHashKey {};
} // namespace

namespace folly {
template <>
struct hasher<FastHashKey> {
  using folly_libstdcxx_is_fast_hash = std::true_type;
  [[maybe_unused]] size_t operator()(FastHashKey const&) const noexcept {
    return 0;
  }
};
template <>
struct hasher<SlowHashKey> {
  using folly_libstdcxx_is_fast_hash = std::false_type;
  [[maybe_unused]] size_t operator()(SlowHashKey const&) const noexcept {
    return 0;
  }
};
} // namespace folly

// A folly::hasher's folly_libstdcxx_is_fast_hash decides whether libstdc++'s
// unordered containers cache its hashes; without one, libstdc++'s default
// stands.
namespace {
template <typename T>
constexpr bool libstdcxx_fast_hash_v =
    std::__is_fast_hash<folly::hasher<T>>::value;
static_assert(libstdcxx_fast_hash_v<FastHashKey>);
static_assert(!libstdcxx_fast_hash_v<SlowHashKey>);
static_assert(libstdcxx_fast_hash_v<int>);
static_assert(!libstdcxx_fast_hash_v<std::pair<int, uint64_t>>);
static_assert(!libstdcxx_fast_hash_v<std::tuple<int, uint64_t>>);
static_assert(!libstdcxx_fast_hash_v<std::string>);
static_assert(!libstdcxx_fast_hash_v<std::string_view>);
static_assert(!libstdcxx_fast_hash_v<folly::cstring_view>);
static_assert(!libstdcxx_fast_hash_v<int*>);
static_assert(!libstdcxx_fast_hash_v<std::unique_ptr<int>>);
static_assert(!libstdcxx_fast_hash_v<std::shared_ptr<int>>);
} // namespace
#endif

namespace {
struct ThrowingHashKey {};
} // namespace

namespace folly {
template <>
struct hasher<ThrowingHashKey> {
  [[noreturn]] size_t operator()(ThrowingHashKey const&) const {
    throw std::runtime_error("hash");
  }
};
} // namespace folly

namespace {
template <typename T>
constexpr bool nothrow_hasher_v =
    std::is_nothrow_invocable_v<folly::hasher<T>, T const&>;

// The pair and tuple hashers are noexcept exactly when every member's hasher
// is, wherever the member that can throw sits.
using ThrowingSecond = std::pair<int, ThrowingHashKey>;
using ThrowingLast = std::tuple<int, uint64_t, ThrowingHashKey>;
static_assert(nothrow_hasher_v<std::pair<int, uint64_t>>);
static_assert(nothrow_hasher_v<std::tuple<int, uint64_t, bool>>);
static_assert(!nothrow_hasher_v<ThrowingSecond>);
static_assert(!nothrow_hasher_v<ThrowingLast>);
static_assert(!noexcept(folly::hash::detail::hash_sequence(
    folly::detail::hash_one, 1, ThrowingHashKey{})));

// Hashers that only read bytes or a pointer cannot throw.
static_assert(nothrow_hasher_v<std::string>);
static_assert(nothrow_hasher_v<std::string_view>);
static_assert(nothrow_hasher_v<folly::cstring_view>);
static_assert(nothrow_hasher_v<int*>);
static_assert(nothrow_hasher_v<std::unique_ptr<int>>);
static_assert(nothrow_hasher_v<std::shared_ptr<int>>);

// hash_tuple can be evaluated at compile time.
static_assert(
    folly::hash::detail::hash_tuple(
        folly::detail::hash_one, std::tuple<int, int>{1, 2}) ==
    folly::hash::hash_128_to_64(
        folly::hasher<int>{}(1), folly::hasher<int>{}(2)));
} // namespace

TEST(Hash, pairAndTupleHashersPropagateAMemberHasherException) {
  // hash_sequence used to be noexcept whenever its first element's hasher was,
  // so a throwing later member called std::terminate.
  EXPECT_THROW(
      folly::hasher<ThrowingSecond>{}(ThrowingSecond{1, {}}),
      std::runtime_error);
  EXPECT_THROW(
      folly::hasher<ThrowingLast>{}(ThrowingLast{1, 2, {}}),
      std::runtime_error);
}
