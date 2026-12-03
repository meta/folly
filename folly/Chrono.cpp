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

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <utility>
#include <vector>

namespace folly::chrono::detail {
namespace {

// Three 64-bit counts with four 63-bit period factors fit in 318 bits.
// Only floating-point operands with widely separated exponents need more.
constexpr std::size_t inline_tick_words = 10;

template <bool Dynamic = false>
class wide_ticks {
  static auto make_words(std::size_t words) {
    if constexpr (Dynamic) {
      return std::vector<uint32_t>(words);
    } else {
      assert(words == inline_tick_words);
      (void)words;
      return std::array<uint32_t, inline_tick_words>{};
    }
  }

  using Storage = decltype(make_words(0));
  Storage words_;

 public:
  explicit wide_ticks(
      uint64_t count = 0,
      std::size_t words = inline_tick_words,
      uint64_t high = 0)
      : words_(make_words(words)) {
    words_[0] = static_cast<uint32_t>(count);
    words_[1] = static_cast<uint32_t>(count >> 32);
    words_[2] = static_cast<uint32_t>(high);
    words_[3] = static_cast<uint32_t>(high >> 32);
  }

  bool is_zero() const {
    return std::all_of(words_.begin(), words_.end(), [](auto word) {
      return word == 0;
    });
  }

  void shift_left(std::size_t shift) {
    if (shift == 0) {
      return;
    }
    const auto word_shift = shift / 32;
    const auto bit_shift = shift % 32;
    for (auto i = words_.size(); i != 0; --i) {
      const auto out = i - 1;
      if (out < word_shift) {
        words_[out] = 0;
        continue;
      }
      const auto in = out - word_shift;
      const auto carry =
          bit_shift != 0 && in != 0 ? words_[in - 1] >> (32 - bit_shift) : 0;
      words_[out] = (words_[in] << bit_shift) | carry;
    }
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
    wide_ticks result{0, words_.size()};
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

template <bool Dynamic>
uint64_t divide_and_round(
    wide_ticks<Dynamic> numerator,
    const wide_ticks<Dynamic>& denominator,
    bool round_up) {
  auto divisor = denominator.shifted_words(2);
  constexpr auto max = std::numeric_limits<uint64_t>::max();
  if (numerator.compare(divisor) >= 0) {
    return max;
  }
  if (numerator.compare(denominator) < 0) {
    return round_up && !numerator.is_zero() ? 1 : 0;
  }
  uint64_t quotient = 0;
  for (auto i = 64; i-- > 0;) {
    divisor.halve();
    if (numerator.compare(divisor) >= 0) {
      numerator.subtract(divisor);
      quotient |= uint64_t{1} << i;
    }
  }
  if (round_up && quotient < max && !numerator.is_zero()) {
    ++quotient;
  }
  return quotient;
}

bool is_before(wait_count start, wait_count cutoff) {
  if (start.negative != cutoff.negative) {
    return start.negative;
  }
  return start.negative
      ? start.magnitude > cutoff.magnitude
      : start.magnitude < cutoff.magnitude;
}

// Ordered counts in the same integral rep are at most UINT64_MAX apart.
uint64_t ticks_between(wait_count start, wait_count cutoff) {
  if (!start.negative) {
    return cutoff.magnitude - start.magnitude;
  }
  return cutoff.negative
      ? start.magnitude - cutoff.magnitude
      : start.magnitude + cutoff.magnitude;
}

wait_count advance_ticks(wait_count start, uint64_t delta) {
  if (!start.negative) {
    return {start.magnitude + delta, false};
  }
  return delta < start.magnitude
      ? wait_count{start.magnitude - delta, true}
      : wait_count{delta - start.magnitude, false};
}

// Use a common denominator and binary exponent so cancellation is exact.
struct wait_fraction {
  const wait_operand& value;
  const wait_operand& reference;
  const wait_term& start;
  int exponent;

  template <bool Dynamic>
  wide_ticks<Dynamic> numerator(
      const wait_operand& term, uint64_t other_den, std::size_t words) const {
    wide_ticks<Dynamic> result{term.term.count.magnitude, words, term.high};
    result.multiply(term.term.num);
    result.multiply(other_den);
    result.multiply(start.den);
    result.shift_left(term.exponent - exponent);
    return result;
  }

  std::size_t word_count() const {
    const auto numerator_bits = [&](const wait_operand& term, uint64_t den) {
      const auto count_bits = term.high != 0
          ? 64 + std::bit_width(term.high)
          : std::bit_width(term.term.count.magnitude);
      return static_cast<int>(count_bits) +
          static_cast<int>(
                 std::bit_width(term.term.num) + std::bit_width(den) +
                 std::bit_width(start.den)) +
          term.exponent - exponent;
    };
    const auto denominator_bits = static_cast<int>(
        std::bit_width(value.term.den) + std::bit_width(reference.term.den) +
        std::bit_width(start.num));
    const auto bits = std::max({
        numerator_bits(value, reference.term.den) + 1,
        numerator_bits(reference, value.term.den) + 1,
        denominator_bits - exponent + 64,
    });
    return static_cast<std::size_t>((bits + 31) / 32);
  }
};

template <bool Dynamic>
wait_deadline_result<wait_count> normalize_fraction(
    const wait_fraction& fraction, wait_count cutoff, std::size_t words) {
  using Status = wait_deadline_status;
  const auto& value = fraction.value;
  const auto& reference = fraction.reference;
  const auto& start = fraction.start;
  auto remaining =
      fraction.numerator<Dynamic>(value, reference.term.den, words);
  auto other = fraction.numerator<Dynamic>(reference, value.term.den, words);
  if (value.term.count.negative != reference.term.count.negative) {
    if (value.term.count.negative) {
      return {Status::expired};
    }
    remaining.add(other);
  } else {
    if (value.term.count.negative) {
      std::swap(remaining, other);
    }
    if (remaining.compare(other) <= 0) {
      return {Status::expired};
    }
    remaining.subtract(other);
  }
  if (!is_before(start.count, cutoff)) {
    return {Status::at_or_above_cutoff};
  }
  wide_ticks<Dynamic> denominator{start.num, words};
  denominator.multiply(value.term.den);
  denominator.multiply(reference.term.den);
  denominator.shift_left(-fraction.exponent);
  auto limit = denominator;
  limit.multiply(ticks_between(start.count, cutoff));
  if (remaining.compare(limit) >= 0) {
    return {Status::at_or_above_cutoff};
  }
  return {
      Status::finite,
      advance_ticks(
          start.count,
          divide_and_round(std::move(remaining), denominator, true)),
  };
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

wait_operand to_wait_operand(
    long double count, uint64_t num, uint64_t den) noexcept {
  using Limits = std::numeric_limits<long double>;
  static_assert(Limits::radix == 2 && Limits::digits <= 128);
  wait_operand result{
      .term = {{0, std::signbit(count) && count != 0}, num, den}};
  if (std::isnan(count)) {
    result.type = wait_operand::kind::invalid;
  } else if (std::isinf(count)) {
    result.type = wait_operand::kind::infinity;
  } else if (count != 0) {
    int exponent = 0;
    const auto fraction = std::frexp(std::fabs(count), &exponent);
    result.exponent = exponent - Limits::digits;
    if constexpr (Limits::digits <= 64) {
      result.term.count.magnitude =
          static_cast<uint64_t>(std::ldexp(fraction, Limits::digits));
    } else {
      // The digits-bit significand is top * 2^extra + low. Split it into
      // the low 64 bits and the upper bits for the wide-ticks layout, in
      // which high sits 64 bits above magnitude.
      constexpr int extra = Limits::digits - 64;
      const auto scaled = std::ldexp(fraction, 64);
      const auto top = static_cast<uint64_t>(scaled);
      const auto low = static_cast<uint64_t>(
          std::ldexp(scaled - static_cast<long double>(top), extra));
      if constexpr (extra < 64) {
        result.high = top >> (64 - extra);
        result.term.count.magnitude = (top << extra) | low;
      } else {
        result.high = top;
        result.term.count.magnitude = low;
      }
    }
  }
  return result;
}

wait_deadline_result<wait_count> normalize_wait_ticks(
    const wait_operand& value,
    const wait_operand& reference,
    const wait_term& start,
    wait_count cutoff) {
  using Status = wait_deadline_status;
  using Kind = wait_operand::kind;
  const bool value_inf = value.type == Kind::infinity;
  const bool reference_inf = reference.type == Kind::infinity;
  if (value.type == Kind::invalid || reference.type == Kind::invalid ||
      (value_inf && reference_inf &&
       value.term.count.negative == reference.term.count.negative)) {
    return {Status::expired};
  }
  if (value_inf) {
    return {
        value.term.count.negative
            ? Status::expired
            : Status::at_or_above_cutoff};
  }
  if (reference_inf) {
    return {
        reference.term.count.negative
            ? Status::at_or_above_cutoff
            : Status::expired};
  }
  const wait_fraction fraction{
      .value = value,
      .reference = reference,
      .start = start,
      .exponent = std::min({0, value.exponent, reference.exponent}),
  };
  const auto words = fraction.word_count();
  if (words <= inline_tick_words) {
    return normalize_fraction<false>(fraction, cutoff, inline_tick_words);
  }
  return normalize_fraction<true>(fraction, cutoff, words);
}

} // namespace folly::chrono::detail
