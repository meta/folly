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

#include <folly/GroupVarint.h>

#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <folly/Benchmark.h>
#include <folly/init/Init.h>

#if FOLLY_HAVE_GROUP_VARINT

using namespace folly;

namespace {

class StringAppender {
 public:
  /* implicit */ StringAppender(std::string& s) : s_(s) {}
  void operator()(std::string_view sv) { s_.append(sv.data(), sv.size()); }

 private:
  std::string& s_;
};

enum class Widths { kOneByte, kMixed };

// n values that each take 1 byte, or a uniformly random 1 to sizeof(T) bytes.
template <typename T>
std::vector<T> makeValues(size_t n, Widths widths) {
  std::mt19937_64 rng(n);
  std::uniform_int_distribution<size_t> byteCount(1, sizeof(T));
  std::vector<T> values(n);
  for (auto& value : values) {
    const size_t bytes = widths == Widths::kOneByte ? 1 : byteCount(rng);
    const T max = bytes == sizeof(T)
        ? std::numeric_limits<T>::max()
        : (T(1) << (8 * bytes)) - 1;
    value = std::uniform_int_distribution<T>(0, max)(rng);
  }
  return values;
}

template <typename T>
std::string encodeValues(const std::vector<T>& values) {
  std::string encoded;
  GroupVarintEncoder<T, StringAppender> encoder(encoded);
  for (const auto value : values) {
    encoder.add(value);
  }
  encoder.finish();
  return encoded;
}

// Guards against reporting timings for a decoder that produced wrong output.
template <typename T>
void checkDecoded(const std::vector<T>& out, const std::vector<T>& values) {
  if (out != values) {
    throw std::logic_error("GroupVarintDecoder produced wrong values");
  }
}

template <typename T>
size_t decodeWithNext(size_t iters, size_t n, Widths widths) {
  std::vector<T> values;
  std::string encoded;
  std::vector<T> out(n);
  BENCHMARK_SUSPEND {
    values = makeValues<T>(n, widths);
    encoded = encodeValues(values);
  }
  for (size_t i = 0; i < iters; ++i) {
    GroupVarintDecoder<T> decoder(encoded, n);
    for (auto& value : out) {
      decoder.next(&value);
    }
    doNotOptimizeAway(out.back());
  }
  BENCHMARK_SUSPEND {
    checkDecoded(out, values);
  }
  return iters * n;
}

template <typename T>
size_t decodeWithNextN(size_t iters, size_t n, Widths widths) {
  std::vector<T> values;
  std::string encoded;
  std::vector<T> out(n);
  const auto output = range(out);
  size_t decoded = 0;
  BENCHMARK_SUSPEND {
    values = makeValues<T>(n, widths);
    encoded = encodeValues(values);
  }
  for (size_t i = 0; i < iters; ++i) {
    GroupVarintDecoder<T> decoder(encoded, n);
    decoded = decoder.next_n(output);
    doNotOptimizeAway(out.back());
  }
  BENCHMARK_SUSPEND {
    if (decoded != n) {
      throw std::logic_error("GroupVarintDecoder::next_n stopped early");
    }
    checkDecoded(out, values);
  }
  return iters * n;
}

size_t next32(size_t iters, size_t n, Widths widths) {
  return decodeWithNext<uint32_t>(iters, n, widths);
}
size_t nextN32(size_t iters, size_t n, Widths widths) {
  return decodeWithNextN<uint32_t>(iters, n, widths);
}
size_t next64(size_t iters, size_t n, Widths widths) {
  return decodeWithNext<uint64_t>(iters, n, widths);
}
size_t nextN64(size_t iters, size_t n, Widths widths) {
  return decodeWithNextN<uint64_t>(iters, n, widths);
}

} // namespace

// Times are per decoded value.
#define GROUP_VARINT_BENCHMARKS(bits, label, n, widths)               \
  BENCHMARK_NAMED_PARAM_MULTI(next##bits, label, n, widths)           \
  BENCHMARK_RELATIVE_NAMED_PARAM_MULTI(nextN##bits, label, n, widths) \
  BENCHMARK_DRAW_LINE();

GROUP_VARINT_BENCHMARKS(32, 1byte_32, 32, Widths::kOneByte)
GROUP_VARINT_BENCHMARKS(32, 1byte_1024, 1024, Widths::kOneByte)
GROUP_VARINT_BENCHMARKS(32, mixed_32, 32, Widths::kMixed)
GROUP_VARINT_BENCHMARKS(32, mixed_1024, 1024, Widths::kMixed)
GROUP_VARINT_BENCHMARKS(64, 1byte_32, 32, Widths::kOneByte)
GROUP_VARINT_BENCHMARKS(64, 1byte_1024, 1024, Widths::kOneByte)
GROUP_VARINT_BENCHMARKS(64, mixed_32, 32, Widths::kMixed)
GROUP_VARINT_BENCHMARKS(64, mixed_1024, 1024, Widths::kMixed)

#endif

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  folly::runBenchmarks();
  return 0;
}
