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

//
// Docs: https://fburl.com/fbcref_hash
//

/**
 * folly::hash provides hashing algorithms, as well as algorithms to combine
 * multiple hashes/hashable objects together.
 *
 * @refcode folly/docs/examples/folly/hash/Hash.cpp
 * @file hash/Hash.h
 */

#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <folly/CPortability.h>
#include <folly/Portability.h>
#include <folly/Traits.h>
#include <folly/Utility.h>
#include <folly/hash/MurmurHash.h>
#include <folly/hash/SpookyHashV1.h>
#include <folly/hash/SpookyHashV2.h>
#include <folly/lang/Bits.h>

// This includes are here for backward compatibility as these algorithms were
// kept in this header.
#include <folly/hash/FnvHash.h>
#include <folly/hash/HsiehHash.h>
#include <folly/lang/cstring_view.h>

namespace folly {
namespace hash {

/**
 * Reduce two 64-bit hashes into one.
 *
 * hash_128_to_64 uses the Hash128to64 function from Google's cityhash (under
 * the MIT License).
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint64_t hash_128_to_64(
    const uint64_t upper, const uint64_t lower) noexcept {
  // Murmur-inspired hashing.
  const uint64_t kMul = 0x9ddfea08eb382d69ULL;
  uint64_t a = (lower ^ upper) * kMul;
  a ^= (a >> 47);
  uint64_t b = (upper ^ a) * kMul;
  b ^= (b >> 47);
  b *= kMul;
  return b;
}

namespace detail {

template <typename H>
constexpr uint64_t hash_sequence(const H&) noexcept {
  return 0;
}

template <typename H, typename T>
constexpr uint64_t hash_sequence(const H& h, const T& v) noexcept(
    noexcept(h(v))) {
  return h(v);
}

template <typename H, typename T, typename... Ts>
constexpr uint64_t hash_sequence(
    const H& h,
    const T& v,
    const Ts&... ts) noexcept(noexcept(h(v)) && (noexcept(h(ts)) && ...)) {
  return hash::hash_128_to_64(h(v), hash_sequence(h, ts...));
}

template <typename H, typename Tuple, size_t... Is>
constexpr uint64_t hash_tuple_sequence(
    const H& h,
    const Tuple& t,
    std::index_sequence<
        Is...>) noexcept(noexcept(hash_sequence(h, std::get<Is>(t)...))) {
  return hash_sequence(h, std::get<Is>(t)...);
}

template <typename H, typename... Ts>
constexpr uint64_t
hash_tuple(const H& h, const std::tuple<Ts...>& t) noexcept(noexcept(
    hash_tuple_sequence(h, t, std::make_index_sequence<sizeof...(Ts)>()))) {
  return hash_tuple_sequence(h, t, std::make_index_sequence<sizeof...(Ts)>());
}

} // namespace detail

/**
 * Order-independent reduction of two 64-bit hashes into one.
 *
 * Commutative accumulator taken from this paper:
 * https://www.preprints.org/manuscript/201710.0192/v1/download
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint64_t commutative_hash_128_to_64(
    const uint64_t upper, const uint64_t lower) noexcept {
  return 3860031 + (upper + lower) * 2779 + (upper * lower * 2);
}

/**
 * Pelle Evensen's moremur 64 bit mix function.
 *
 * A bijection over the 64-bit integers with strong avalanche: it passes the
 * full RRC/PractRand mixer test battery, at lower cost, two multiplies and
 * three xorshifts on a shorter dependency chain. Usable as a drop-in finalizer
 * for 64-bit keys; see moremur_unmix64 for the inverse.
 *
 * https://mostlymangling.blogspot.com/2019/12/stronger-better-morer-moremur-better.html
 *
 * @methodset moremur
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint64_t moremur_mix64(uint64_t key) noexcept {
  key ^= key >> 27;
  key *= UINT64_C(0x3c79ac492ba7b653);
  key ^= key >> 33;
  key *= UINT64_C(0x1c69b3f74ac4ae35);
  key ^= key >> 27;
  return key;
}

/**
 * Inverse of moremur_mix64.
 *
 * @methodset moremur
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint64_t moremur_unmix64(uint64_t key) noexcept {
  key ^= (key >> 27) ^ (key >> 54);
  key *= UINT64_C(0xc47c8f6b6bafb41d); // inverse of 0x1c69b3f74ac4ae35
  key ^= key >> 33;
  key *= UINT64_C(0xc09c5fe5bd6dfddb); // inverse of 0x3c79ac492ba7b653
  key ^= (key >> 27) ^ (key >> 54);
  return key;
}

/**
 * Low-bias 32 bit mix function.
 *
 * A bijection over the 32-bit integers with strong avalanche: two multiplies
 * and three xorshifts, with constants found by the hash-prospector search to
 * minimize avalanche bias (~0.107, vs ~0.174 for the widely-cited "lowbias32"
 * constants and far higher for jenkins_rev_mix32, whose sparse (1 + 2^k)
 * multipliers diffuse poorly). Both faster and substantially higher quality
 * than jenkins_rev_mix32; usable as a drop-in finalizer for 32-bit keys. See
 * lowbias_unmix32 for the inverse.
 *
 * https://github.com/skeeto/hash-prospector/issues/19
 *
 * @methodset lowbias
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint32_t lowbias_mix32(uint32_t key) noexcept {
  key ^= key >> 16;
  key *= UINT32_C(0x21f0aaad);
  key ^= key >> 15;
  key *= UINT32_C(0x735a2d97);
  key ^= key >> 15;
  return key;
}

/**
 * Inverse of lowbias_mix32.
 *
 * @methodset lowbias
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint32_t lowbias_unmix32(uint32_t key) noexcept {
  key ^= (key >> 15) ^ (key >> 30);
  key *= UINT32_C(0x97132227); // inverse of 0x735a2d97
  key ^= (key >> 15) ^ (key >> 30);
  key *= UINT32_C(0x333c4925); // inverse of 0x21f0aaad
  key ^= key >> 16;
  return key;
}

/**
 * Thomas Wang 64 bit mix hash function.
 *
 * DEPRECATED: Prefer moremur_mix64() for new code, it's both faster and
 * higher quality.
 *
 * @methodset twang
 */
FOLLY_DISABLE_UNDEFINED_BEHAVIOR_SANITIZER("unsigned-integer-overflow")
constexpr uint64_t twang_mix64(uint64_t key) noexcept {
  key = (~key) + (key << 21); // key *= (1 << 21) - 1; key -= 1;
  key = key ^ (key >> 24);
  key = key + (key << 3) + (key << 8); // key *= 1 + (1 << 3) + (1 << 8)
  key = key ^ (key >> 14);
  key = key + (key << 2) + (key << 4); // key *= 1 + (1 << 2) + (1 << 4)
  key = key ^ (key >> 28);
  key = key + (key << 31); // key *= 1 + (1 << 31)
  return key;
}

/**
 * Inverse of twang_mix64.
 *
 * @methodset twang
 */
constexpr uint64_t twang_unmix64(uint64_t key) noexcept {
  // See the comments in jenkins_rev_unmix32 for an explanation as to how this
  // was generated
  key *= 4611686016279904257U;
  key ^= (key >> 28) ^ (key >> 56);
  key *= 14933078535860113213U;
  key ^= (key >> 14) ^ (key >> 28) ^ (key >> 42) ^ (key >> 56);
  key *= 15244667743933553977U;
  key ^= (key >> 24) ^ (key >> 48);
  key = (key + 1) * 9223367638806167551U;
  return key;
}

/**
 * Thomas Wang downscaling hash function.
 *
 * @methodset twang
 */
constexpr uint32_t twang_32from64(uint64_t key) noexcept {
  key = (~key) + (key << 18);
  key = key ^ (key >> 31);
  key = key * 21;
  key = key ^ (key >> 11);
  key = key + (key << 6);
  key = key ^ (key >> 22);
  return static_cast<uint32_t>(key);
}

/**
 * Robert Jenkins' reversible 32 bit mix hash function.
 *
 * DEPRECATED: Prefer lowbias_mix32() for new code, it's both faster and
 * higher quality.
 *
 * @methodset jenkins
 */
constexpr uint32_t jenkins_rev_mix32(uint32_t key) noexcept {
  key += (key << 12); // key *= (1 + (1 << 12))
  key ^= (key >> 22);
  key += (key << 4); // key *= (1 + (1 << 4))
  key ^= (key >> 9);
  key += (key << 10); // key *= (1 + (1 << 10))
  key ^= (key >> 2);
  // key *= (1 + (1 << 7)) * (1 + (1 << 12))
  key += (key << 7);
  key += (key << 12);
  return key;
}

/**
 * Inverse of jenkins_rev_mix32.
 *
 * @methodset jenkins
 */
constexpr uint32_t jenkins_rev_unmix32(uint32_t key) noexcept {
  // These are the modular multiplicative inverses (in Z_2^32) of the
  // multiplication factors in jenkins_rev_mix32, in reverse order.  They were
  // computed using the Extended Euclidean algorithm, see
  // http://en.wikipedia.org/wiki/Modular_multiplicative_inverse
  key *= 2364026753U;

  // The inverse of a ^= (a >> n) is
  // b = a
  // for (int i = n; i < 32; i += n) {
  //   b ^= (a >> i);
  // }
  key ^= (key >> 2) ^ (key >> 4) ^ (key >> 6) ^ (key >> 8) ^ (key >> 10) ^
      (key >> 12) ^ (key >> 14) ^ (key >> 16) ^ (key >> 18) ^ (key >> 20) ^
      (key >> 22) ^ (key >> 24) ^ (key >> 26) ^ (key >> 28) ^ (key >> 30);
  key *= 3222273025U;
  key ^= (key >> 9) ^ (key >> 18) ^ (key >> 27);
  key *= 4042322161U;
  key ^= (key >> 22);
  key *= 16773121U;
  return key;
}

} // namespace hash

namespace detail {

template <typename Int>
struct integral_hasher {
  using folly_is_avalanching =
      std::bool_constant<(sizeof(Int) >= 8 || sizeof(size_t) == 4)>;

  constexpr size_t operator()(Int const& i) const noexcept {
    static_assert(sizeof(Int) <= 16, "Input type is too wide");
    if constexpr (sizeof(Int) <= 4) {
      auto const i32 = static_cast<int32_t>(i); // impl accident: sign-extends
      auto const u32 = static_cast<uint32_t>(i32);
      return static_cast<size_t>(hash::jenkins_rev_mix32(u32));
    } else if constexpr (sizeof(Int) <= 8) {
      auto const u64 = static_cast<uint64_t>(i);
      return static_cast<size_t>(hash::twang_mix64(u64));
    } else {
      auto const u = to_unsigned(i);
      auto const hi = static_cast<uint64_t>(u >> sizeof(Int) * 4);
      auto const lo = static_cast<uint64_t>(u);
      return static_cast<size_t>(hash::hash_128_to_64(hi, lo));
    }
  }
};

template <typename F>
struct float_hasher {
  using folly_is_avalanching = std::true_type;

  size_t operator()(F const& f) const noexcept {
    static_assert(sizeof(F) <= 8, "Input type is too wide");

    if (f == F{}) { // Ensure 0 and -0 get the same hash.
      return 0;
    }

    uint64_t u64 = 0;
    memcpy(&u64, &f, sizeof(F));
    return static_cast<size_t>(hash::twang_mix64(u64));
  }
};

} // namespace detail

template <class Key, class Enable = void>
struct hasher;

struct Hash {
  template <class T>
  constexpr size_t operator()(const T& v) const
      noexcept(noexcept(hasher<T>()(v))) {
    return hasher<T>()(v);
  }

  template <class... Ts>
  constexpr size_t operator()(const Ts&... ts) const {
    return static_cast<size_t>(hash::detail::hash_sequence(*this, ts...));
  }

  constexpr size_t operator()() const noexcept {
    return static_cast<size_t>(hash::detail::hash_sequence(*this));
  }
};

// IsAvalanchingHasher<H, K> extends std::integral_constant<bool, V>.
// V will be true if it is known that when a hasher of type H computes
// the hash of a key of type K, any subset of B bits from the resulting
// hash value is usable in a context that can tolerate a collision rate
// of about 1/2^B.  (Input bits lost implicitly converting between K and
// the argument of H::operator() are not considered here; K is separate
// to handle the case of generic hashers like folly::Hash).
//
// If std::hash<T> or folly::hasher<T> is specialized for a new type T and
// the implementation avalanches input entropy across all of the bits of a
// std::size_t result, the specialization should be marked as avalanching.
// This can be done either by adding a member type folly_is_avalanching
// to the functor H that contains a constexpr bool value of true, or by
// specializing IsAvalanchingHasher<H, K>.  The member type mechanism is
// more convenient, but specializing IsAvalanchingHasher may be required
// if a hasher is polymorphic on the key type or if its definition cannot
// be modified.
//
// The standard's definition of hash quality is based on the chance hash
// collisions using the entire hash value.  No requirement is made that
// this property holds for subsets of the bits.  In addition, hashed keys
// in real-world workloads are not chosen uniformly from the entire domain
// of keys, which can further increase the collision rate for a subset
// of bits.  For example, std::hash<uint64_t> in libstdc++-v3 and libc++
// is the identity function.  This hash function has no collisions when
// considering hash values in their entirety, but for real-world workloads
// the high bits are likely to always be zero.
//
// Some hash functions provide a stronger guarantee -- the standard's
// collision property is also preserved for subsets of the output bits and
// for sub-domains of keys.  Another way to say this is that each bit of
// the hash value contains entropy from the entire input, changes to the
// input avalanche across all of the bits of the output.  The distinction
// is useful when mapping the hash value onto a smaller space efficiently
// (such as when implementing a hash table).
template <typename Hasher, typename Key>
struct IsAvalanchingHasher;

namespace detail {
template <typename Hasher>
struct IsAvalanchingHasherFromMemberType
    : std::bool_constant<!require_sizeof<Hasher>> {};

template <typename Hasher>
  requires requires { typename Hasher::folly_is_avalanching; }
struct IsAvalanchingHasherFromMemberType<Hasher>
    : std::bool_constant<Hasher::folly_is_avalanching::value> {};
} // namespace detail

template <typename Hasher, typename Key>
struct IsAvalanchingHasher : detail::IsAvalanchingHasherFromMemberType<Hasher> {
};

// It's ugly to put this here, but folly::transparent isn't hash specific
// so it seems even more ugly to put this near its declaration
template <typename H, typename K>
struct IsAvalanchingHasher<transparent<H>, K> : IsAvalanchingHasher<H, K> {};

template <typename K>
struct IsAvalanchingHasher<Hash, K> : IsAvalanchingHasher<hasher<K>, K> {};

template <>
struct hasher<bool> {
  using folly_is_avalanching = std::true_type;

  constexpr size_t operator()(bool key) const noexcept {
    // Make sure that all the output bits depend on the input.
    return key ? std::numeric_limits<size_t>::max() : 0;
  }
};
template <typename K>
struct IsAvalanchingHasher<hasher<bool>, K> : std::true_type {};

template <>
struct hasher<unsigned long long>
    : detail::integral_hasher<unsigned long long> {};

template <>
struct hasher<signed long long> : detail::integral_hasher<signed long long> {};

template <>
struct hasher<unsigned long> : detail::integral_hasher<unsigned long> {};

template <>
struct hasher<signed long> : detail::integral_hasher<signed long> {};

template <>
struct hasher<unsigned int> : detail::integral_hasher<unsigned int> {};

template <>
struct hasher<signed int> : detail::integral_hasher<signed int> {};

template <>
struct hasher<unsigned short> : detail::integral_hasher<unsigned short> {};

template <>
struct hasher<signed short> : detail::integral_hasher<signed short> {};

template <>
struct hasher<unsigned char> : detail::integral_hasher<unsigned char> {};

template <>
struct hasher<signed char> : detail::integral_hasher<signed char> {};

template <> // char is a different type from both signed char and unsigned char
struct hasher<char> : detail::integral_hasher<char> {};

#if FOLLY_HAVE_INT128_T
template <>
struct hasher<signed __int128> : detail::integral_hasher<signed __int128> {};

template <>
struct hasher<unsigned __int128> : detail::integral_hasher<unsigned __int128> {
};
#endif

template <>
struct hasher<float> : detail::float_hasher<float> {};

template <>
struct hasher<double> : detail::float_hasher<double> {};

template <>
struct hasher<std::string> {
  using folly_is_avalanching = std::true_type;
  using folly_libstdcxx_is_fast_hash = std::false_type;

  size_t operator()(const std::string& key) const noexcept {
    return static_cast<size_t>(
        hash::SpookyHashV2::Hash64(key.data(), key.size(), 0));
  }
};
template <typename K>
struct IsAvalanchingHasher<hasher<std::string>, K> : std::true_type {};

template <>
struct hasher<std::string_view> {
  using folly_is_avalanching = std::true_type;
  using folly_libstdcxx_is_fast_hash = std::false_type;

  size_t operator()(const std::string_view& key) const noexcept {
    return static_cast<size_t>(
        hash::SpookyHashV2::Hash64(key.data(), key.size(), 0));
  }
};
template <typename K>
struct IsAvalanchingHasher<hasher<std::string_view>, K> : std::true_type {};

template <>
struct hasher<cstring_view> : hasher<std::string_view> {};
template <typename K>
struct IsAvalanchingHasher<hasher<cstring_view>, K> : std::true_type {};

template <typename T>
  requires std::is_enum_v<T>
struct hasher<T> {
  size_t operator()(T key) const noexcept {
    auto u = to_underlying(key);
    return hasher<decltype(u)>{}(u);
  }
};

template <typename T, typename K>
  requires std::is_enum_v<T>
struct IsAvalanchingHasher<hasher<T>, K>
    : IsAvalanchingHasher<hasher<std::underlying_type_t<T>>, K> {};

namespace detail {
struct hash_one_fn {
  template <typename T>
  constexpr size_t operator()(T const& v) const
      noexcept(noexcept(hasher<T>{}(v))) {
    return hasher<T>{}(v);
  }
};

inline constexpr hash_one_fn hash_one{};
} // namespace detail

template <typename T1, typename T2>
struct hasher<std::pair<T1, T2>> {
  using folly_is_avalanching = std::true_type;
  using folly_libstdcxx_is_fast_hash = std::false_type;

  size_t operator()(const std::pair<T1, T2>& key) const noexcept(noexcept(
      hash::detail::hash_sequence(detail::hash_one, key.first, key.second))) {
    return hash::detail::hash_sequence(detail::hash_one, key.first, key.second);
  }
};

template <typename... Ts>
struct hasher<std::tuple<Ts...>> {
  using folly_libstdcxx_is_fast_hash = std::false_type;
  size_t operator()(const std::tuple<Ts...>& key) const
      noexcept(noexcept(hash::detail::hash_tuple(detail::hash_one, key))) {
    return hash::detail::hash_tuple(detail::hash_one, key);
  }
};

template <typename T>
struct hasher<T*> {
  using folly_is_avalanching = hasher<std::uintptr_t>::folly_is_avalanching;
  using folly_libstdcxx_is_fast_hash = std::false_type;

  size_t operator()(T* key) const noexcept {
    auto val = std::bit_cast<std::uintptr_t>(key);
    return hasher<decltype(val)>{}(val);
  }
};

template <typename T>
struct hasher<std::unique_ptr<T>> {
  using folly_is_avalanching = typename hasher<T*>::folly_is_avalanching;
  using folly_libstdcxx_is_fast_hash = std::false_type;

  size_t operator()(const std::unique_ptr<T>& key) const
      noexcept(noexcept(hasher<T*>{}(key.get()))) {
    return hasher<T*>{}(key.get());
  }
};

template <typename T>
struct hasher<std::shared_ptr<T>> {
  using folly_is_avalanching = typename hasher<T*>::folly_is_avalanching;
  using folly_libstdcxx_is_fast_hash = std::false_type;

  size_t operator()(const std::shared_ptr<T>& key) const
      noexcept(noexcept(hasher<T*>{}(key.get()))) {
    return hasher<T*>{}(key.get());
  }
};

// combiner for multi-arg tuple also mixes bits
template <typename T, typename K>
struct IsAvalanchingHasher<hasher<std::tuple<T>>, K>
    : IsAvalanchingHasher<hasher<T>, K> {};
template <typename T1, typename T2, typename... Ts, typename K>
struct IsAvalanchingHasher<hasher<std::tuple<T1, T2, Ts...>>, K>
    : std::true_type {};

namespace hash {

// Compatible with std::hash implementation of hashing for std::string_view.
// We use hash::murmurHash64 as a replacement of libstdc++ implementation
// for better performance, for other implementations of C++ Standard Libraries
// we fallback to std::hash.
#if defined(_GLIBCXX_STRING) && FOLLY_X64
FOLLY_ALWAYS_INLINE size_t stdCompatibleHash(std::string_view sv) noexcept {
  static_assert(sizeof(size_t) == sizeof(uint64_t));
  return hash::libstdcxxStringHash(sv);
}
#else
FOLLY_ALWAYS_INLINE size_t stdCompatibleHash(std::string_view sv) noexcept(
    noexcept(std::hash<std::string_view>{}(sv))) {
  return std::hash<std::string_view>{}(sv);
}
#endif // defined(_GLIBCXX_STRING) && FOLLY_X64

// Simply uses std::hash to hash.  Note that std::hash is not guaranteed
// to be a very good hash function; provided std::hash doesn't collide on
// the individual inputs, you are fine, but that won't be true for, say,
// strings or pairs
class StdHasher {
 public:
  // The standard requires all explicit and partial specializations of std::hash
  // supplied by either the standard library or by users to be default
  // constructible.
  template <typename T>
  size_t operator()(const T& t) const noexcept(noexcept(std::hash<T>()(t))) {
    return std::hash<T>()(t);
  }

  size_t operator()(std::string_view sv) const
      noexcept(noexcept(stdCompatibleHash(FOLLY_DECLVAL(std::string_view)))) {
    return stdCompatibleHash(sv);
  }

  size_t operator()(const std::string& s) const
      noexcept(noexcept(stdCompatibleHash(FOLLY_DECLVAL(const std::string&)))) {
    return stdCompatibleHash(s);
  }
};

// This is a general-purpose way to create a single hash from multiple
// hashable objects. hash_combine_generic takes a class Hasher implementing
// hash<T>; hash_combine uses a default hasher StdHasher that uses std::hash.
// hash_combine_generic hashes each argument and combines those hashes in
// an order-dependent way to yield a new hash; hash_range does so (also in an
// order-dependent way) for items in the range [first, last);
// commutative_hash_combine_* hashes values but combines them in an
// order-independent way to yield a new hash.

/**
 * Hash a value, and combine it with a seed. Commutative.
 *
 * @param hasher  The function/callable which will hash the value.
 *
 * @methodset ranges
 */
template <class Hash, class Value>
uint64_t commutative_hash_combine_value_generic(
    uint64_t seed, Hash const& hasher, Value const& value) {
  auto const x = hasher(value);
  auto const y = IsAvalanchingHasher<Hash, Value>::value ? x : twang_mix64(x);
  return commutative_hash_128_to_64(seed, y);
}

/**
 * Combine hashes of items in the range [first, last), order-dependently.
 *
 * For order-independent hashing, such as for hashing an unordered container
 * (e.g. folly::dynamic::object) use commutative_hash_combine_range instead.
 *
 * @param hash  The base-case hash to use.
 * @param hasher  The function/callable which will hash the value.
 *
 * @methodset ranges
 */
template <
    class Iter,
    class Hash = std::hash<typename std::iterator_traits<Iter>::value_type>>
uint64_t hash_range(
    Iter begin, Iter end, uint64_t hash = 0, Hash hasher = Hash()) {
  for (; begin != end; ++begin) {
    hash = hash_128_to_64(hash, hasher(*begin));
  }
  return hash;
}

/**
 * Create a hash from multiple hashable objects, order-independently.
 *
 * For order-dependent hashing use hash_range.
 *
 * @param seed  The base-case hash to use.
 * @param hasher  The function/callable which will hash the value.
 *
 * @methodset ranges
 */
template <class Hash, class Iter>
uint64_t commutative_hash_combine_range_generic(
    uint64_t seed, Hash const& hasher, Iter first, Iter last) {
  while (first != last) {
    seed = commutative_hash_combine_value_generic(seed, hasher, *first++);
  }
  return seed;
}

/**
 * Create a hash from multiple hashable objects, order-independently.
 *
 * @methodset ranges
 */
template <class Iter>
uint64_t commutative_hash_combine_range(Iter first, Iter last) {
  return commutative_hash_combine_range_generic(0, Hash{}, first, last);
}

namespace detail {
using c_array_size_t = size_t[];
} // namespace detail

// Never used, but gcc demands it.
template <class Hasher>
inline size_t hash_combine_generic(const Hasher&) noexcept {
  return 0;
}

/**
 * Combine hashes of multiple items, order-dependently.
 *
 * @param h  The function/callable which will hash the value.
 *
 * @methodset ranges
 */
template <class Hasher, typename T, typename... Ts>
size_t
hash_combine_generic(const Hasher& h, const T& t, const Ts&... ts) noexcept(
    noexcept(detail::c_array_size_t{h(t), h(ts)...})) {
  size_t seed = h(t);
  if (sizeof...(ts) == 0) {
    return seed;
  }
  size_t remainder = hash_combine_generic(h, ts...);
  if constexpr (sizeof(size_t) == sizeof(uint32_t)) {
    return twang_32from64((uint64_t(seed) << 32) | remainder);
  } else {
    return static_cast<size_t>(hash_128_to_64(seed, remainder));
  }
}

/**
 * Combine hashes of multiple items, order-independently.
 *
 * @param hasher  The function/callable which will hash the value.
 *
 * @methodset ranges
 */
template <typename Hash, typename... Value>
uint64_t commutative_hash_combine_generic(
    uint64_t seed, Hash const& hasher, Value const&... value) {
  ((seed = commutative_hash_combine_value_generic(seed, hasher, value)), ...);
  return seed;
}

/**
 * Combine hashes of multiple items, order-dependently.
 *
 * @methodset ranges
 */
template <typename T, typename... Ts>
[[nodiscard]] size_t hash_combine(const T& t, const Ts&... ts) noexcept(
    noexcept(hash_combine_generic(StdHasher{}, t, ts...))) {
  return hash_combine_generic(StdHasher{}, t, ts...);
}

/**
 * Combine hashes of multiple items, order-independently.
 *
 */
template <typename... Value>
uint64_t commutative_hash_combine(Value const&... value) {
  return commutative_hash_combine_generic(0, Hash{}, value...);
}
} // namespace hash

// recursion
template <size_t index, typename... Ts>
struct TupleHasher {
  size_t operator()(std::tuple<Ts...> const& key) const {
    return hash::hash_combine(
        TupleHasher<index - 1, Ts...>()(key), std::get<index>(key));
  }
};

// base
template <typename... Ts>
struct TupleHasher<0, Ts...> {
  size_t operator()(std::tuple<Ts...> const& key) const {
    // we could do std::hash here directly, but hash_combine hides all the
    // ugly templating implicitly
    return hash::hash_combine(std::get<0>(key));
  }
};

namespace detail {
template <typename Hasher>
using detect_folly_libstdcxx_is_fast_hash =
    typename Hasher::folly_libstdcxx_is_fast_hash;

// A hasher's `folly_libstdcxx_is_fast_hash`, or true_type (libstdc++'s
// default) when it has none.
template <typename Hasher>
using libstdcxx_is_fast_hash_t =
    detected_or_t<std::true_type, detect_folly_libstdcxx_is_fast_hash, Hasher>;
} // namespace detail

} // namespace folly

// Custom hash functions.
namespace std {
#if defined(__GLIBCXX__)
// Sometimes hashing can be slow. Rehashing a hash table needs the hash of
// every element, so slow hashing makes it slow too.
// libstdc++'s hash-table containers can cache each element's hash alongside
// it. They cache if they must or if it pays: if the hasher is fallible or
// slow. A fallible hasher, one that is not noexcept, could throw during a
// rehash and leave the container corrupt, so its hashes must be cached. A
// slow hasher's hashes are worth caching, since recomputing them costs more
// than the memory. A hasher that is noexcept and fast is not cached: the
// memory would outweigh the saving.
// "Fast" is the opposite of slow and is the specializable libstdc++ trait
// __is_fast_hash, true by default; libstdc++ marks some std::hash
// specializations slow, such as std::hash<std::string>. A folly::hasher sets
// it with the member type folly_libstdcxx_is_fast_hash. The string, pointer,
// pair and tuple hashers set it to false: unlike libstdc++'s identity
// std::hash<T*>, they mix their input, so caching their hashes is faster.
template <typename T>
struct __is_fast_hash<::folly::hasher<T>>
    : ::folly::detail::libstdcxx_is_fast_hash_t<::folly::hasher<T>> {};
#endif

// Specializing std::hash for standard types such as std::pair and std::tuple
// is undefined behavior and conflicts with other libraries that do the same.
// Define FOLLY_STD_HASH_PAIR_TUPLE to 0 to leave them out; folly::hasher hashes
// pairs and tuples.
#ifndef FOLLY_STD_HASH_PAIR_TUPLE
#define FOLLY_STD_HASH_PAIR_TUPLE 1
#endif

#if FOLLY_STD_HASH_PAIR_TUPLE
// Hash function for pairs. Requires default hash functions for both
// items in the pair.
template <typename T1, typename T2>
struct hash<std::pair<T1, T2>> {
  using folly_is_avalanching = std::true_type;

  size_t operator()(const std::pair<T1, T2>& x) const {
    return folly::hash::hash_combine(x.first, x.second);
  }
};

// Hash function for tuples. Requires default hash functions for all types.
template <typename... Ts>
struct hash<std::tuple<Ts...>> {
 private:
  using FirstT = std::decay_t<std::tuple_element_t<0, std::tuple<Ts..., bool>>>;

 public:
  using folly_is_avalanching = std::bool_constant<(
      sizeof...(Ts) != 1 ||
      folly::IsAvalanchingHasher<std::hash<FirstT>, FirstT>::value)>;

  size_t operator()(std::tuple<Ts...> const& key) const {
    folly::TupleHasher<
        sizeof...(Ts) - 1, // start index
        Ts...>
        hasher;

    return hasher(key);
  }
};
#endif // FOLLY_STD_HASH_PAIR_TUPLE
} // namespace std

namespace folly {

// std::hash<std::string> is avalanching on libstdc++-v3 (code checked),
// libc++ (code checked), and MSVC (based on online information).
// std::hash for float and double on libstdc++-v3 are avalanching,
// but they are not on libc++.  std::hash for integral types is not
// avalanching for libstdc++-v3 or libc++.  We're conservative here and
// just mark std::string and std::string_view as avalanching.
template <typename... Args, typename K>
struct IsAvalanchingHasher<std::hash<std::basic_string<Args...>>, K>
    : std::true_type {};

template <typename... Args, typename K>
struct IsAvalanchingHasher<std::hash<std::basic_string_view<Args...>>, K>
    : std::true_type {};

} // namespace folly
