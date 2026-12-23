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

#include <limits>

#include <folly/io/Cursor.h>

using namespace folly;
using folly::io::Cursor;

namespace folly {
namespace bser {
static dynamic parseBser(Cursor& curs, size_t remaining_depth);

template <typename... ARGS>
[[noreturn]] static void throwDecodeError(Cursor& curs, ARGS&&... args) {
  throw BserDecodeError(
      folly::to<std::string>(
          std::forward<ARGS>(args)...,
          " with ",
          curs.length(),
          " bytes remaining in cursor"));
}

static int64_t decodeInt(Cursor& curs) {
  auto enc = (BserType)curs.read<int8_t>();
  switch (enc) {
    case BserType::Int8:
      return curs.read<int8_t>();
    case BserType::Int16:
      return curs.read<int16_t>();
    case BserType::Int32:
      return curs.read<int32_t>();
    case BserType::Int64:
      return curs.read<int64_t>();
    case BserType::Array:
    case BserType::Object:
    case BserType::String:
    case BserType::Real:
    case BserType::True:
    case BserType::False:
    case BserType::Null:
    case BserType::Template:
    case BserType::Skip:
    default:
      throwDecodeError(
          curs, "invalid integer encoding detected (", (int8_t)enc, ")");
  }
}

static std::string decodeString(Cursor& curs) {
  auto len = decodeInt(curs);
  std::string str;

  if (len < 0) {
    throw std::range_error("string length must not be negative");
  }

  // Check that the declared length is actually present before allocating, so
  // a few wire bytes cannot ask for a multi-gigabyte string.
  if (uint64_t(len) > std::numeric_limits<size_t>::max() ||
      !curs.canAdvance(size_t(len))) {
    throwDecodeError(
        curs,
        "no data available while decoding a string, header was "
        "not decoded properly");
  }

  // We could use Cursor::readFixedString() here, but we'd like
  // to throw our own exception with some increased diagnostics.
  str.resize(size_t(len));

  // The start of the string data, mutable.
  auto* dest = &str[0];

  auto pulled = curs.pullAtMost(dest, len);
  if (pulled != size_t(len)) {
    // Saw this case when decodeHeader was returning the incorrect length
    // and we were splitting off too few bytes from the IOBufQueue
    throwDecodeError(
        curs,
        "no data available while decoding a string, header was "
        "not decoded properly");
  }

  return str;
}

static dynamic decodeArray(Cursor& curs, size_t remaining_depth) {
  dynamic arr = dynamic::array();
  auto size = decodeInt(curs);
  if (size < 0) {
    throwDecodeError(curs, "array length must not be negative");
  }
  // Each array element consumes at least 1 byte (e.g. Null/True/False tag).
  if (uint64_t(size) > std::numeric_limits<size_t>::max() ||
      !curs.canAdvance(size_t(size))) {
    throwDecodeError(curs, "not enough data for array elements");
  }
  while (size-- > 0) {
    arr.push_back(parseBser(curs, remaining_depth));
  }
  return arr;
}

static dynamic decodeObject(Cursor& curs, size_t remaining_depth) {
  dynamic obj = dynamic::object;
  auto size = decodeInt(curs);
  if (size < 0) {
    throwDecodeError(curs, "object length must not be negative");
  }
  // Each object entry consumes at least 4 bytes: String tag (1), Int8 length
  // tag and value (2), and value tag (1).
  constexpr size_t kMinObjectEntryBytes = 4;
  if (uint64_t(size) >
          std::numeric_limits<size_t>::max() / kMinObjectEntryBytes ||
      !curs.canAdvance(size_t(size) * kMinObjectEntryBytes)) {
    throwDecodeError(curs, "not enough data for object entries");
  }
  while (size-- > 0) {
    if ((BserType)curs.read<int8_t>() != BserType::String) {
      throwDecodeError(curs, "expected String");
    }
    auto key = decodeString(curs);
    auto keyv = StringPiece(key); // to evade MSVC C4866
    obj[keyv] = parseBser(curs, remaining_depth);
  }
  return obj;
}

static dynamic decodeTemplate(Cursor& curs, size_t remaining_depth) {
  dynamic arr = folly::dynamic::array;

  // List of property names
  if ((BserType)curs.read<int8_t>() != BserType::Array) {
    throw std::runtime_error("Expected array encoding for property names");
  }
  auto names = decodeArray(curs, remaining_depth);

  auto size = decodeInt(curs);
  if (size < 0) {
    throwDecodeError(curs, "template length must not be negative");
  }
  if (names.empty() && size > 0) {
    // With no property names, each row would consume zero bytes and loop
    // up to INT64_MAX times from a tiny input.
    throwDecodeError(
        curs, "template with empty property list cannot have rows");
  }
  if (!names.empty()) {
    if (uint64_t(size) > std::numeric_limits<size_t>::max() / names.size() ||
        !curs.canAdvance(size_t(size) * names.size())) {
      throwDecodeError(curs, "not enough data for template rows");
    }
    // Each row duplicates every template property name into its own object.
    // Every cell consumes at least one input byte (checked above), so bound
    // the replicated key bytes relative to the input: past
    // kMaxTemplateExpandedKeyBytes, reject only templates whose average key
    // is longer than kMaxTemplateKeyBytesPerCell. A tiny payload with a long
    // key and many 1-byte Skip cells is still rejected, while a large reply
    // with short keys (e.g. a Watchman file listing of more than ~10.7M rows
    // with "name", "exists" and "content.sha1hex") decodes in proportion to
    // its own size.
    constexpr size_t kMaxTemplateExpandedKeyBytes = 256ULL * 1024 * 1024;
    constexpr size_t kMaxTemplateKeyBytesPerCell = 32;
    size_t rowKeyBytes = 0;
    for (const auto& name : names) {
      if (!name.isString()) {
        throwDecodeError(curs, "template property names must be strings");
      }
      const size_t keyLen = name.getString().size();
      if (keyLen > kMaxTemplateExpandedKeyBytes - rowKeyBytes) {
        throwDecodeError(curs, "template property names exceed size limit");
      }
      rowKeyBytes += keyLen;
    }
    if (rowKeyBytes > kMaxTemplateKeyBytesPerCell * names.size() &&
        uint64_t(size) > kMaxTemplateExpandedKeyBytes / rowKeyBytes) {
      throwDecodeError(curs, "template key expansion exceeds size limit");
    }
  }

  while (size-- > 0) {
    dynamic obj = dynamic::object;

    for (auto& name : names) {
      StringPiece keyv = name.getString(); // to evade MSVC C4866
      auto bytes = curs.peekBytes();
      if ((BserType)bytes.at(0) == BserType::Skip) {
        obj[keyv] = nullptr;
        curs.skipAtMost(1);
        continue;
      }

      obj[keyv] = parseBser(curs, remaining_depth);
    }

    arr.push_back(std::move(obj));
  }

  return arr;
}

static dynamic parseBser(Cursor& curs, size_t remaining_depth) {
  if (remaining_depth == 0) {
    throw BserDecodeError("BSER recursion depth limit exceeded");
  }
  switch ((BserType)curs.read<int8_t>()) {
    case BserType::Int8:
      return curs.read<int8_t>();
    case BserType::Int16:
      return curs.read<int16_t>();
    case BserType::Int32:
      return curs.read<int32_t>();
    case BserType::Int64:
      return curs.read<int64_t>();
    case BserType::Real: {
      double dval;
      curs.pull((void*)&dval, sizeof(dval));
      return dval;
    }
    case BserType::Null:
      return nullptr;
    case BserType::True:
      return (bool)true;
    case BserType::False:
      return (bool)false;
    case BserType::String:
      return decodeString(curs);
    case BserType::Array:
      return decodeArray(curs, remaining_depth - 1);
    case BserType::Object:
      return decodeObject(curs, remaining_depth - 1);
    case BserType::Template:
      return decodeTemplate(curs, remaining_depth - 1);
    case BserType::Skip:
      throw std::runtime_error(
          "Skip not valid at this location in the bser stream");
    default:
      throw std::runtime_error("invalid bser encoding");
  }
}

static size_t decodeHeader(Cursor& curs) {
  char header[sizeof(kMagic)];
  curs.pull(header, sizeof(header));
  if (memcmp(header, kMagic, sizeof(kMagic))) {
    throw std::runtime_error("invalid BSER magic header");
  }

  auto enc = (BserType)curs.peekBytes().at(0);
  size_t int_size;
  switch (enc) {
    case BserType::Int8:
      int_size = 1;
      break;
    case BserType::Int16:
      int_size = 2;
      break;
    case BserType::Int32:
      int_size = 4;
      break;
    case BserType::Int64:
      int_size = 8;
      break;
    case BserType::Array:
    case BserType::Object:
    case BserType::String:
    case BserType::Real:
    case BserType::True:
    case BserType::False:
    case BserType::Null:
    case BserType::Template:
    case BserType::Skip:
    default:
      int_size = 0;
  }

  auto bodyLen = decodeInt(curs);
  if (bodyLen < 0) {
    throwDecodeError(curs, "PDU length must not be negative");
  }
  const size_t headerSize = size_t(int_size) + 3;
  if (uint64_t(bodyLen) > std::numeric_limits<size_t>::max() - headerSize) {
    throwDecodeError(curs, "PDU length overflow");
  }
  return headerSize + size_t(bodyLen);
}

size_t decodePduLength(const folly::IOBuf* buf) {
  Cursor curs(buf);
  return decodeHeader(curs);
}

folly::dynamic parseBser(const IOBuf* buf) {
  return parseBser(buf, bser_deserialization_options{});
}

folly::dynamic parseBser(ByteRange str) {
  return parseBser(str, bser_deserialization_options{});
}

folly::dynamic parseBser(StringPiece str) {
  return parseBser(str, bser_deserialization_options{});
}

folly::dynamic parseBser(const IOBuf* buf, bser_deserialization_options opts) {
  Cursor curs(buf);

  decodeHeader(curs);
  return parseBser(curs, opts.max_depth);
}

folly::dynamic parseBser(ByteRange str, bser_deserialization_options opts) {
  auto buf = IOBuf::wrapBuffer(str.data(), str.size());
  return parseBser(&*buf, opts);
}

folly::dynamic parseBser(StringPiece str, bser_deserialization_options opts) {
  return parseBser(ByteRange((uint8_t*)str.data(), str.size()), opts);
}
} // namespace bser
} // namespace folly

/* vim:ts=2:sw=2:et:
 */
