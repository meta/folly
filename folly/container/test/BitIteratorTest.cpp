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

#include <folly/container/BitIterator.h>

#include <cstdint>
#include <forward_list>
#include <limits>
#include <list>
#include <type_traits>
#include <vector>

#include <folly/portability/GTest.h>

using namespace folly;

namespace {

template <class INT, class IT>
void checkIt(INT exp, IT& it) {
  using utype = typename std::make_unsigned<INT>::type;
  size_t bits = std::numeric_limits<utype>::digits;
  utype uexp = exp;
  for (size_t i = 0; i < bits; ++i) {
    bool e = uexp & 1;
    EXPECT_EQ(e, *it++);
    uexp >>= 1;
  }
}

template <class INT, class IT>
void checkRange(INT exp, IT begin, IT end) {
  using utype = typename std::make_unsigned<INT>::type;
  utype uexp = exp;
  size_t i = 0;
  auto bitEnd = makeBitIterator(end);
  for (BitIterator<IT> it = makeBitIterator(begin); it != bitEnd; ++it, ++i) {
    bool e = uexp & 1;
    EXPECT_EQ(e, *it);
    uexp >>= 1;
  }
}

} // namespace

TEST(BitIterator, Simple) {
  std::vector<int> v;
  v.push_back(0x10);
  v.push_back(0x42);
  auto bi(makeBitIterator(v.begin()));
  checkIt(0x10, bi);
  checkIt(0x42, bi);
  checkRange(0x0000004200000010ULL, v.begin(), v.end());

  v[0] = 0;
  bi = v.begin();
  *bi++ = true; // 1
  *bi++ = false;
  *bi++ = true; // 4
  *bi++ = false;
  *bi++ = false;
  *bi++ = true; // 32
  *++bi = true; // 128 (note pre-increment)

  EXPECT_EQ(165, v[0]);
}

TEST(BitIterator, Const) {
  std::vector<int> v;
  v.push_back(0x10);
  v.push_back(0x42);
  auto bi(makeBitIterator(v.cbegin()));
  checkIt(0x10, bi);
  checkIt(0x42, bi);
}

TEST(BitIterator, AssignFromBaseIter) {
  // Regression test: operator=(const BaseIter&) previously used placement new
  // on this, which is undefined behavior. Verify assignment works correctly
  // and resets bitOffset to 0.
  std::vector<int> v{0x10, 0x42};
  auto bi = makeBitIterator(v.begin());
  ++bi; // advance to bitOffset 1
  ++bi; // advance to bitOffset 2
  EXPECT_EQ(2u, bi.bitOffset());

  // Assign from a different base iterator -- should reset bitOffset to 0
  bi = v.begin() + 1;
  EXPECT_EQ(0u, bi.bitOffset());
  EXPECT_EQ(v.begin() + 1, bi.base());

  // Verify the iterator works correctly after assignment
  checkIt(0x42, bi);
}

TEST(BitIterator, IteratorCategory) {
  EXPECT_TRUE( //
      (std::is_same<
          std::iterator_traits<BitIterator<uint64_t*>>::iterator_category,
          std::random_access_iterator_tag>::value));
  EXPECT_TRUE(
      (std::is_same<
          std::iterator_traits<
              BitIterator<std::vector<uint64_t>::iterator>>::iterator_category,
          std::random_access_iterator_tag>::value));
  EXPECT_TRUE(
      (std::is_same<
          std::iterator_traits<
              BitIterator<std::list<uint64_t>::iterator>>::iterator_category,
          std::bidirectional_iterator_tag>::value));
  EXPECT_TRUE( //
      (std::is_same<
          std::iterator_traits<BitIterator<
              std::forward_list<uint64_t>::iterator>>::iterator_category,
          std::forward_iterator_tag>::value));
}

TEST(BitIterator, SubtractInsideBlockMatchesDecrement) {
  std::vector<uint32_t> words{0x10, 0x42, 0};
  BitIterator start{words.begin(), 2};
  auto expected = start;
  --expected;

  const auto actual = start - 1;
  EXPECT_EQ(words.begin(), actual.base());
  EXPECT_EQ(1u, actual.bitOffset());
  EXPECT_EQ(expected, actual);
}

TEST(BitIterator, SubtractBorrowsFromPreviousBlock) {
  std::vector<uint32_t> words{0x10, 0x42, 0};
  BitIterator actual{words.begin() + 1};
  BitIterator expected{words.begin(), 31};

  actual -= 1;
  EXPECT_EQ(words.begin(), actual.base());
  EXPECT_EQ(31u, actual.bitOffset());
  EXPECT_EQ(expected, actual);
}

TEST(BitIterator, NegativeAdvanceAcrossBlockPreservesOffset) {
  std::vector<uint32_t> words{0x10, 0x42, 0};
  BitIterator actual{words.begin() + 1, 2};
  BitIterator expected{words.begin(), 1};

  actual += -33;
  EXPECT_EQ(words.begin(), actual.base());
  EXPECT_EQ(1u, actual.bitOffset());
  EXPECT_EQ(expected, actual);
}

TEST(BitIterator, ForwardAdvanceAcrossBlockPreservesOffset) {
  std::vector<uint32_t> words{0x10, 0x42, 0};
  BitIterator actual{words.begin(), 2};
  BitIterator expected{words.begin() + 1, 3};

  actual += 33;
  EXPECT_EQ(words.begin() + 1, actual.base());
  EXPECT_EQ(3u, actual.bitOffset());
  EXPECT_EQ(expected, actual);
}

TEST(BitIterator, ExactBlockBackwardAndRoundTrip) {
  std::vector<uint32_t> words{0x10, 0x42, 0};
  BitIterator start{words.begin() + 1, 2};
  auto actual = start;

  actual += -32;
  EXPECT_EQ(words.begin(), actual.base());
  EXPECT_EQ(2u, actual.bitOffset());
  actual += 32;
  EXPECT_EQ(start, actual);
  actual += 0;
  EXPECT_EQ(start, actual);
}
