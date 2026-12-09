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

#include <folly/Uri.h>

#include <algorithm>
#include <cctype>

namespace folly {

namespace {

bool isAlpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isDigit(char c) {
  return c >= '0' && c <= '9';
}

bool isSchemeChar(char c) {
  return isAlpha(c) || isDigit(c) || c == '+' || c == '.' || c == '-';
}

// Parses `s` as a host, either an IP literal in brackets or a possibly empty
// run of characters other than '[' and ':', optionally followed by ':' and a
// possibly empty port.
bool parseHostAndPort(StringPiece s, StringPiece& host, StringPiece& port) {
  size_t hostSize = 0;
  if (s.startsWith('[')) {
    hostSize = s.find(']');
    if (hostSize == StringPiece::npos) {
      return false;
    }
    ++hostSize;
  } else {
    hostSize = std::min(s.find_first_of("[:"), s.size());
  }
  host = s.subpiece(0, hostSize);
  port = s.subpiece(hostSize);
  return port.empty() ||
      (port.removePrefix(':') &&
       std::all_of(port.begin(), port.end(), isDigit));
}

} // namespace

// private default constructor
Uri::Uri() : hasAuthority_(false), port_(0) {}

// public string constructor
Uri::Uri(std::string_view str) : hasAuthority_(false), port_(0) {
  auto maybeUri = tryFromString(str);
  if (maybeUri.hasError()) {
    switch (maybeUri.error()) {
      case UriFormatError::INVALID_URI_AUTHORITY:
        throw std::invalid_argument(
            to<std::string>("invalid URI authority: ", str));
      case UriFormatError::INVALID_URI_PORT:
        throw std::invalid_argument(to<std::string>("invalid URI port: ", str));
      case UriFormatError::INVALID_URI:
      default:
        throw std::invalid_argument(to<std::string>("invalid URI: ", str));
    }
  }
  *this = maybeUri.value();
}

Expected<Uri, UriFormatError> Uri::tryFromString(
    std::string_view str) noexcept {
  Uri result;

  auto colon = str.find(':');
  if (colon == std::string_view::npos || !isAlpha(str[0]) ||
      !std::all_of(str.begin() + 1, str.begin() + colon, isSchemeChar))
      [[unlikely]] {
    return makeUnexpected(UriFormatError::INVALID_URI);
  }

  result.scheme_ = std::string(str.substr(0, colon));
  std::transform(
      result.scheme_.begin(),
      result.scheme_.end(),
      result.scheme_.begin(),
      ::tolower);

  StringPiece rest = str.substr(colon + 1);
  auto hash = rest.find('#');
  if (hash != StringPiece::npos) {
    result.fragment_ = rest.subpiece(hash + 1).str();
    rest = rest.subpiece(0, hash);
  }
  auto question = rest.find('?');
  if (question != StringPiece::npos) {
    result.query_ = rest.subpiece(question + 1).str();
    rest = rest.subpiece(0, question);
  }

  if (!rest.removePrefix("//")) {
    // Does not start with //, doesn't have authority
    result.path_ = rest.str();
    return result;
  }

  StringPiece authority = rest.subpiece(0, rest.find('/'));
  result.path_ = rest.subpiece(authority.size()).str();

  // The userinfo ends at the first '@', but only if the rest is a valid host
  // and port, otherwise the whole authority is the host and port.
  StringPiece host;
  StringPiece port;
  auto at = authority.find('@');
  if (at != StringPiece::npos &&
      parseHostAndPort(authority.subpiece(at + 1), host, port)) {
    StringPiece userinfo = authority.subpiece(0, at);
    result.username_ = userinfo.split_step(':').str();
    result.password_ = userinfo.str();
  } else if (!parseHostAndPort(authority, host, port)) {
    return makeUnexpected(UriFormatError::INVALID_URI_AUTHORITY);
  }

  if (!port.empty()) {
    try {
      result.port_ = to<uint16_t>(port);
    } catch (ConversionError const&) {
      return makeUnexpected(UriFormatError::INVALID_URI_PORT);
    }
  }

  result.hasAuthority_ = true;
  result.host_ = host.str();
  return result;
}

std::string Uri::authority() const {
  std::string result;

  // Port is 5 characters max and we have up to 3 delimiters.
  result.reserve(host().size() + username().size() + password().size() + 8);

  if (!username().empty() || !password().empty()) {
    result.append(username());

    if (!password().empty()) {
      result.push_back(':');
      result.append(password());
    }

    result.push_back('@');
  }

  result.append(host());

  if (port() != 0) {
    result.push_back(':');
    toAppend(port(), &result);
  }

  return result;
}

std::string Uri::hostname() const {
  if (!host_.empty() && host_[0] == '[') {
    // If it starts with '[', then it should end with ']', this is ensured by
    // the parser
    return host_.substr(1, host_.size() - 2);
  }
  return host_;
}

const std::vector<std::pair<std::string, std::string>>& Uri::getQueryParams() {
  if (!query_.empty() && queryParams_.empty()) {
    StringPiece query(query_);
    while (!query.empty()) {
      StringPiece value = query.split_step('&');
      StringPiece name = value.split_step('=');
      // Skip parameters without a name or with more than one '='.
      if (!name.empty() && value.find('=') == StringPiece::npos) {
        queryParams_.emplace_back(name.str(), value.str());
      }
    }
  }
  return queryParams_;
}

} // namespace folly
