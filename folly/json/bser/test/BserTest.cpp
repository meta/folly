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

#include <folly/json/bser/Bser.h>

#include <exception>
#include <string>

#include <folly/String.h>
#include <folly/portability/GTest.h>

using folly::dynamic;

static const dynamic roundtrips[] = {
    1,
    std::numeric_limits<int8_t>::max(),
    std::numeric_limits<int16_t>::max(),
    std::numeric_limits<int32_t>::max(),
    std::numeric_limits<int64_t>::max(),
    std::numeric_limits<int8_t>::min(),
    std::numeric_limits<int16_t>::min(),
    std::numeric_limits<int32_t>::min(),
    std::numeric_limits<int64_t>::min(),
    bool(true),
    bool(false),
    nullptr,
    1.5,
    "hello",
    folly::dynamic::array(1, 2, 3),
    dynamic::object("key", "value")("otherkey", "otherval"),
};

// Here's a blob from the watchman test suite
const uint8_t template_blob[] =
    "\x00\x01\x03\x28"
    "\x0b\x00\x03\x02\x02\x03\x04\x6e\x61\x6d\x65\x02"
    "\x03\x03\x61\x67\x65\x03\x03\x02\x03\x04\x66\x72"
    "\x65\x64\x03\x14\x02\x03\x04\x70\x65\x74\x65\x03"
    "\x1e\x0c\x03\x19";

// and here's what it represents
static const dynamic template_dynamic = folly::dynamic::array(
    dynamic::object("name", "fred")("age", 20),
    dynamic::object("name", "pete")("age", 30),
    dynamic::object("name", nullptr)("age", 25));

TEST(Bser, RoundTrip) {
  dynamic decoded(nullptr);
  folly::fbstring str;

  for (const auto& dyn : roundtrips) {
    try {
      str = folly::bser::toBser(dyn, folly::bser::serialization_opts());
      decoded = folly::bser::parseBser(str);

      EXPECT_EQ(decoded, dyn);
    } catch (const std::exception& err) {
      LOG(ERROR)
          << err.what() << "\nInput: " << dyn.typeName() << ": " << dyn
          << " decoded back as " << decoded.typeName() << ": " << decoded
          << "\n"
          << folly::hexDump(str.data(), str.size());
      throw;
    }
  }
}

TEST(Bser, Template) {
  dynamic decoded(nullptr);
  folly::fbstring str;
  // Decode the template value provided from elsewhere
  decoded = folly::bser::parseBser(
      folly::ByteRange(template_blob, sizeof(template_blob) - 1));
  EXPECT_EQ(decoded, template_dynamic)
      << "Didn't load template value.\n"
      << "Input: " << template_dynamic.typeName() << ": " << template_dynamic
      << " decoded back as " << decoded.typeName() << ": " << decoded << "\n"
      << folly::hexDump(template_blob, sizeof(template_blob) - 1);

  // Now check that we can generate this same data representation
  folly::bser::serialization_opts opts;
  folly::bser::serialization_opts::TemplateMap templates = {std::make_pair(
      &decoded, folly::dynamic(folly::dynamic::array("name", "age")))};
  opts.templates = templates;

  str = folly::bser::toBser(decoded, opts);
  EXPECT_EQ(
      folly::ByteRange((const uint8_t*)str.data(), str.size()),
      folly::ByteRange(template_blob, sizeof(template_blob) - 1))
      << "Expected:\n"
      << folly::hexDump(template_blob, sizeof(template_blob) - 1) << "\nGot:\n"
      << folly::hexDump(str.data(), str.size());
}

TEST(Bser, PduLength) {
  EXPECT_THROW(
      [] {
        // Try to decode PDU for a short buffer that doesn't even have the
        // complete length available
        auto buf = folly::IOBuf::wrapBuffer(template_blob, 3);
        auto len = folly::bser::decodePduLength(&*buf);
        (void)len;
        LOG(ERROR) << "managed to return a length, but only had 3 bytes";
      }(),
      std::out_of_range);

  auto buf = folly::IOBuf::wrapBuffer(template_blob, sizeof(template_blob));
  auto len = folly::bser::decodePduLength(&*buf);
  EXPECT_EQ(len, 44) << "PduLength should be 44, got " << len;
}

TEST(Bser, CursorLength) {
  folly::bser::serialization_opts opts;
  std::string inputStr("hello there please break");

  // This test is exercising the decode logic for pathological
  // fragmentation cases.  We try a few permutations with the
  // BSER header being fragmented to tickle boundary conditions

  auto longSerialized = folly::bser::toBser(inputStr, opts);
  for (uint32_t i = 1; i < longSerialized.size(); ++i) {
    folly::IOBufQueue q;

    q.append(folly::IOBuf::wrapBuffer(longSerialized.data(), i));
    uint32_t j = i;
    while (j < longSerialized.size()) {
      q.append(folly::IOBuf::wrapBuffer(&longSerialized[j], 1));
      ++j;
    }

    auto pdu_len = folly::bser::decodePduLength(q.front());
    auto buf = q.split(pdu_len);

    auto hello = folly::bser::parseBser(buf.get());
    EXPECT_EQ(inputStr, hello.asString());
  }
}

TEST(Bser, RejectsTruncatedStringLengthBeforeAllocating) {
  // Magic (0x00 0x01), header int8 len = 10, String (0x02), int64 len = 2^40,
  // with no string bytes present. Without a pre-check, decodeString calls
  // str.resize(2^40) before noticing the data is missing.
  const uint8_t blob[] = {
      0x00,
      0x01,
      0x03,
      0x0a, // magic + int8 body len
      0x02,
      0x06, // String + Int64 length
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x01,
      0x00,
      0x00, // 2^40 (LE)
  };
  EXPECT_THROW(
      folly::bser::parseBser(folly::ByteRange(blob, sizeof(blob))),
      folly::bser::BserDecodeError);
}

TEST(Bser, RejectsEmptyNamesTemplateWithRows) {
  // Magic, header len, Template (0x0b), Array (0x00) of 0 names, Int64 row
  // count = 2^30. Without a check, decodeTemplate pushes 2^30 empty objects
  // while reading zero bytes.
  const uint8_t blob[] = {
      0x00,
      0x01,
      0x03,
      0x0d, // magic + int8 body len
      0x0b, // Template
      0x00,
      0x03,
      0x00, // Array, int8 size = 0
      0x06,
      0x00,
      0x00,
      0x00,
      0x40,
      0x00,
      0x00,
      0x00,
      0x00, // int64 2^30
  };
  EXPECT_THROW(
      folly::bser::parseBser(folly::ByteRange(blob, sizeof(blob))),
      folly::bser::BserDecodeError);
}

TEST(Bser, RejectsNegativeHeaderLength) {
  // Magic (0x00 0x01), int8 length = -10 (0xf6). Without a negative check,
  // int_size + 3 + (-10) wraps size_t to SIZE_MAX - 5.
  const uint8_t blob[] = {0x00, 0x01, 0x03, 0xf6};
  auto buf = folly::IOBuf::wrapBuffer(blob, sizeof(blob));
  EXPECT_THROW(
      folly::bser::decodePduLength(buf.get()), folly::bser::BserDecodeError);
}

TEST(Bser, MultiWidthHeaderRoundTrip) {
  folly::bser::serialization_opts opts;
  const std::pair<size_t, folly::bser::BserType> cases[] = {
      {16, folly::bser::BserType::Int8},
      {300, folly::bser::BserType::Int16},
      {40000, folly::bser::BserType::Int32},
  };
  for (const auto& [len, expectedHeaderType] : cases) {
    std::string payload(len, 'a');
    auto encoded = folly::bser::toBserIOBuf(payload, opts);
    EXPECT_EQ(
        encoded->computeChainDataLength(),
        folly::bser::decodePduLength(encoded.get()));
    auto decoded = folly::bser::parseBser(encoded.get());
    EXPECT_EQ(payload, decoded.asString());
    auto range = encoded->coalesce();
    ASSERT_GE(range.size(), 3);
    EXPECT_EQ(
        static_cast<int8_t>(expectedHeaderType), static_cast<int8_t>(range[2]));
  }
}

TEST(Bser, RejectsNegativeArrayAndObjectCounts) {
  // Array count = -1 (Int8(-1) = 0xff)
  const uint8_t negArr[] = {0x00, 0x01, 0x03, 0x03, 0x00, 0x03, 0xff};
  EXPECT_THROW(
      folly::bser::parseBser(folly::ByteRange(negArr, sizeof(negArr))),
      folly::bser::BserDecodeError);

  // Array count = INT64_MIN (without a negative check, while (size-- > 0)
  // triggers signed integer overflow UB on INT64_MIN - 1)
  const uint8_t minInt64Arr[] = {
      0x00,
      0x01,
      0x03,
      0x0a,
      0x00,
      0x06,
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x80,
  };
  EXPECT_THROW(
      folly::bser::parseBser(
          folly::ByteRange(minInt64Arr, sizeof(minInt64Arr))),
      folly::bser::BserDecodeError);

  // Object count = -1 (Int8(-1) = 0xff)
  const uint8_t negObj[] = {0x00, 0x01, 0x03, 0x03, 0x01, 0x03, 0xff};
  EXPECT_THROW(
      folly::bser::parseBser(folly::ByteRange(negObj, sizeof(negObj))),
      folly::bser::BserDecodeError);

  // Object count = INT64_MIN (same signed integer overflow UB without check)
  const uint8_t minInt64Obj[] = {
      0x00,
      0x01,
      0x03,
      0x0a,
      0x01,
      0x06,
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x00,
      0x80,
  };
  EXPECT_THROW(
      folly::bser::parseBser(
          folly::ByteRange(minInt64Obj, sizeof(minInt64Obj))),
      folly::bser::BserDecodeError);
}

TEST(Bser, RejectsOversizedArrayAndObjectCounts) {
  // Array count = 127 with only 1 element byte remaining
  const uint8_t hugeArr[] = {0x00, 0x01, 0x03, 0x04, 0x00, 0x03, 0x7f, 0x0a};
  EXPECT_THROW(
      folly::bser::parseBser(folly::ByteRange(hugeArr, sizeof(hugeArr))),
      folly::bser::BserDecodeError);

  // Array count = INT64_MAX with 0 element bytes remaining
  const uint8_t maxInt64Arr[] = {
      0x00,
      0x01,
      0x03,
      0x0a,
      0x00,
      0x06,
      0xff,
      0xff,
      0xff,
      0xff,
      0xff,
      0xff,
      0xff,
      0x7f,
  };
  EXPECT_THROW(
      folly::bser::parseBser(
          folly::ByteRange(maxInt64Arr, sizeof(maxInt64Arr))),
      folly::bser::BserDecodeError);

  // Object count = 1 with only 3 bytes remaining (missing value tag)
  const uint8_t truncObj[] = {
      0x00, 0x01, 0x03, 0x06, 0x01, 0x03, 0x01, 0x02, 0x03, 0x00};
  EXPECT_THROW(
      folly::bser::parseBser(folly::ByteRange(truncObj, sizeof(truncObj))),
      folly::bser::BserDecodeError);

  // Object count = INT64_MAX with 0 bytes remaining (overflow-safe bound)
  const uint8_t maxInt64Obj[] = {
      0x00,
      0x01,
      0x03,
      0x0a,
      0x01,
      0x06,
      0xff,
      0xff,
      0xff,
      0xff,
      0xff,
      0xff,
      0xff,
      0x7f,
  };
  EXPECT_THROW(
      folly::bser::parseBser(
          folly::ByteRange(maxInt64Obj, sizeof(maxInt64Obj))),
      folly::bser::BserDecodeError);
}

TEST(Bser, EmptyAndMinimalCollectionsRoundTrip) {
  folly::bser::serialization_opts opts;
  const dynamic cases[] = {
      dynamic::array(),
      dynamic::array(nullptr),
      dynamic::array(0),
      dynamic::object(),
      dynamic::object("", nullptr),
      dynamic::object("", 0),
  };
  for (const auto& expected : cases) {
    auto encoded = folly::bser::toBser(expected, opts);
    EXPECT_EQ(expected, folly::bser::parseBser(encoded));
  }
}

// A template with one property name of `keyLen` bytes and `rowCount` rows.
// Each row is a single 0xff byte, which is not a valid BSER type, so decoding
// fails on the first row once the template-level size checks pass.
static std::string makeTemplateWithInvalidRows(
    size_t keyLen, uint32_t rowCount) {
  std::string blob = {
      '\x00',
      '\x01',
      '\x03',
      '\x00', // magic + int8 body len (not used by parseBser)
      '\x0b', // Template
      '\x00',
      '\x03',
      '\x01', // Array, int8 size = 1
      '\x02',
      '\x03',
      static_cast<char>(keyLen), // String, int8 length
  };
  blob.append(keyLen, 'k');
  blob.push_back('\x05'); // Int32 row count (LE)
  for (int shift = 0; shift < 32; shift += 8) {
    blob.push_back(static_cast<char>((rowCount >> shift) & 0xff));
  }
  blob.append(rowCount, '\xff');
  return blob;
}

static std::string parseBserError(const std::string& blob) {
  try {
    folly::bser::parseBser(folly::StringPiece(blob));
  } catch (const std::exception& e) {
    return e.what();
  }
  return "";
}

constexpr size_t kExpandedKeyByteLimit = 256ULL * 1024 * 1024;

TEST(Bser, AcceptsLargeTemplateWithShortKeys) {
  // More than 256 MiB of replicated key bytes, but the key is short relative
  // to the bytes each row consumes, as in a Watchman listing of millions of
  // files. The template must not be rejected for key expansion.
  constexpr size_t keyLen = 32;
  const auto blob = makeTemplateWithInvalidRows(
      keyLen, uint32_t(kExpandedKeyByteLimit / keyLen + 1));
  EXPECT_EQ("invalid bser encoding", parseBserError(blob));
}

TEST(Bser, RejectsTemplateKeyAmplification) {
  // A long key replicated over many 1-byte rows amplifies the input past the
  // 256 MiB limit, so the template is rejected before decoding any row.
  constexpr size_t keyLen = 64;
  const auto blob = makeTemplateWithInvalidRows(
      keyLen, uint32_t(kExpandedKeyByteLimit / keyLen + 1));
  EXPECT_NE(
      std::string::npos,
      parseBserError(blob).find("template key expansion exceeds size limit"));
}

/* vim:ts=2:sw=2:et:
 */
