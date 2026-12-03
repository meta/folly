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

#include <folly/Chrono.h>

#include <array>
#include <cassert>

namespace folly::chrono::detail {
namespace {

// A numerator term has one 64-bit count and up to four 63-bit period
// factors. The sum of three such magnitudes fits in 318 bits. The denominator
// has four period factors at most, leaving room for a 64-bit shift.
class wide_ticks {
  std::array<uint32_t, 10> words_{};

 public:
  explicit wide_ticks(uint64_t count = 0) {
    words_[0] = static_cast<uint32_t>(count);
    words_[1] = static_cast<uint32_t>(count >> 32);
  }

  int compare(const wide_ticks& other) const {
    for (auto i = words_.size(); i != 0; --i) {
      if (words_[i - 1] != other.words_[i - 1]) {
        return words_[i - 1] < other.words_[i - 1] ? -1 : 1;
      }
    }
    return 0;
  }

  void add(const wide_ticks& other) {
    uint64_t carry = 0;
    for (std::size_t i = 0; i < words_.size(); ++i) {
      const auto sum = uint64_t{words_[i]} + other.words_[i] + carry;
      words_[i] = static_cast<uint32_t>(sum);
      carry = sum >> 32;
    }
    assert(carry == 0);
  }

  void subtract(const wide_ticks& other) {
    uint64_t borrow = 0;
    for (std::size_t i = 0; i < words_.size(); ++i) {
      const auto diff =
          (uint64_t{1} << 32) + words_[i] - other.words_[i] - borrow;
      words_[i] = static_cast<uint32_t>(diff);
      borrow = 1 - (diff >> 32);
    }
    assert(borrow == 0);
  }

  wide_ticks shifted_words(std::size_t n) const {
    wide_ticks result;
    for (std::size_t i = 0; i < words_.size() - n; ++i) {
      result.words_[i + n] = words_[i];
    }
    return result;
  }

  void halve() {
    uint32_t carry = 0;
    for (auto i = words_.size(); i != 0; --i) {
      auto& word = words_[i - 1];
      const auto next = (word & 1u) << 31;
      word = (word >> 1) | carry;
      carry = next;
    }
  }

  void multiply(uint64_t factor) {
    if (factor == 1) {
      return;
    }
    const auto high = static_cast<uint32_t>(factor >> 32);
    const auto low = static_cast<uint32_t>(factor);
    if (high == 0) {
      multiply_word(low);
      return;
    }
    auto upper = *this;
    upper.multiply_word(high);
    multiply_word(low);
    add(upper.shifted_words(1));
  }

 private:
  void multiply_word(uint32_t factor) {
    uint64_t carry = 0;
    for (auto& word : words_) {
      const auto product = uint64_t{word} * factor + carry;
      word = static_cast<uint32_t>(product);
      carry = product >> 32;
    }
    assert(carry == 0);
  }
};

uint64_t divide_and_round(
    wide_ticks numerator, const wide_ticks& denominator, bool round_up) {
  auto divisor = denominator.shifted_words(2);
  constexpr auto max = std::numeric_limits<uint64_t>::max();
  if (numerator.compare(divisor) >= 0) {
    return max;
  }
  if (numerator.compare(denominator) < 0) {
    return round_up && numerator.compare(wide_ticks{}) != 0 ? 1 : 0;
  }
  uint64_t quotient = 0;
  for (auto i = 64; i-- > 0;) {
    divisor.halve();
    if (numerator.compare(divisor) >= 0) {
      numerator.subtract(divisor);
      quotient |= uint64_t{1} << i;
    }
  }
  if (round_up && quotient < max && numerator.compare(wide_ticks{}) != 0) {
    ++quotient;
  }
  return quotient;
}

} // namespace

wait_count wait_ticks_exact(
    const wait_terms& input,
    uint64_t target_num,
    uint64_t target_den,
    wait_rounding rounding) noexcept {
  auto subtrahend = input.subtrahend;
  subtrahend.count.negative = !subtrahend.count.negative;
  const std::array terms{input.base, input.addend, subtrahend};
  wide_ticks positive;
  wide_ticks negative;
  wide_ticks denominator{target_num};
  for (std::size_t i = 0; i < terms.size(); ++i) {
    const auto& term = terms[i];
    if (term.count.magnitude == 0) {
      continue;
    }
    denominator.multiply(term.den);
    wide_ticks numerator{term.count.magnitude};
    numerator.multiply(term.num);
    numerator.multiply(target_den);
    for (std::size_t j = 0; j < terms.size(); ++j) {
      if (j != i && terms[j].count.magnitude != 0) {
        numerator.multiply(terms[j].den);
      }
    }
    (term.count.negative ? negative : positive).add(numerator);
  }
  const bool is_negative = negative.compare(positive) > 0;
  auto& magnitude = is_negative ? negative : positive;
  magnitude.subtract(is_negative ? positive : negative);
  const bool round_magnitude_up = rounding == wait_rounding::away_from_zero ||
      rounding == (is_negative ? wait_rounding::floor : wait_rounding::ceil);
  return {
      divide_and_round(magnitude, denominator, round_magnitude_up),
      is_negative};
}

} // namespace folly::chrono::detail
