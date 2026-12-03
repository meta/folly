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

#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include <glog/logging.h>

#include <folly/io/IOBuf.h>
#include <folly/io/async/AsyncSocketException.h>
#include <folly/io/async/AsyncTransport.h>
#include <folly/io/async/testing/CallbackStateEnum.h>

namespace folly::test {

class WriteCallback
    : public folly::AsyncTransport::WriteCallback,
      public folly::AsyncWriter::ReleaseIOBufCallback {
 public:
  explicit WriteCallback(bool enableReleaseIOBufCallback = false)
      : state(STATE_WAITING),
        bytesWritten(0),
        numIoBufCount(0),
        numIoBufBytes(0),
        exception(folly::AsyncSocketException::UNKNOWN, "none"),
        releaseIOBufCallback(enableReleaseIOBufCallback ? this : nullptr) {}

  void writeSuccess() noexcept override {
    state = STATE_SUCCEEDED;
    if (successCallback) {
      successCallback();
    }
  }

  void writeErr(
      size_t nBytesWritten,
      const folly::AsyncSocketException& ex) noexcept override {
    LOG(ERROR) << ex.what();
    state = STATE_FAILED;
    this->bytesWritten = nBytesWritten;
    exception = ex;
    if (errorCallback) {
      errorCallback();
    }
  }

  void writeStarting() noexcept override { writeStartingInvocations++; }

  folly::AsyncWriter::ReleaseIOBufCallback*
  getReleaseIOBufCallback() noexcept override {
    return releaseIOBufCallback;
  }

  void releaseIOBuf(std::unique_ptr<folly::IOBuf> ioBuf) noexcept override {
    numIoBufCount += ioBuf->countChainElements();
    numIoBufBytes += ioBuf->computeChainDataLength();
    releaseIOBufCallbackCalled = true;
  }

  StateEnum state;
  std::atomic<size_t> bytesWritten;
  std::atomic<size_t> numIoBufCount;
  std::atomic<size_t> numIoBufBytes;
  folly::AsyncSocketException exception;
  std::function<void()> successCallback;
  std::function<void()> errorCallback;
  ReleaseIOBufCallback* releaseIOBufCallback;
  size_t writeStartingInvocations{0};
  bool releaseIOBufCallbackCalled{false};
};

class ReadCallback : public folly::AsyncTransport::ReadCallback {
 public:
  explicit ReadCallback(size_t _maxBufferSz = 4096)
      : state(STATE_WAITING),
        exception(folly::AsyncSocketException::UNKNOWN, "none"),
        buffers(),
        maxBufferSz(_maxBufferSz) {}

  ~ReadCallback() override {
    for (auto& buffer : buffers) {
      buffer.free();
    }
    currentBuffer.free();
  }

  void getReadBuffer(void** bufReturn, size_t* lenReturn) override {
    if (!currentBuffer.buffer) {
      currentBuffer.allocate(maxBufferSz);
    }
    *bufReturn = currentBuffer.buffer;
    *lenReturn = currentBuffer.length;
  }

  void readDataAvailable(size_t len) noexcept override {
    currentBuffer.length = len;
    buffers.push_back(std::move(currentBuffer));
    currentBuffer.reset();
    if (dataAvailableCallback) {
      dataAvailableCallback();
    }
  }

  size_t maxBufferSize() const override { return maxBufferSz; }
  bool isBufferMovable() noexcept override { return true; }
  void readBufferAvailable(std::unique_ptr<IOBuf> readBuf) noexcept override {
    if (currentBuffer.buffer && currentBuffer.length > 0) {
      buffers.push_back(std::move(currentBuffer));
    }
    currentBuffer.reset();

    auto coalesced = readBuf->cloneCoalesced();
    currentBuffer.buffer = (char*)coalesced->writableData();
    currentBuffer.length = coalesced->length();
    currentBuffer.ioBuf = std::move(coalesced);
    buffers.push_back(std::move(currentBuffer));
    currentBuffer.reset();
    if (dataAvailableCallback) {
      dataAvailableCallback();
    }
  }

  void readEOF() noexcept override { state = STATE_SUCCEEDED; }

  void readErr(const folly::AsyncSocketException& ex) noexcept override {
    state = STATE_FAILED;
    exception = ex;
  }

  void verifyData(const char* expected, size_t expectedLen) const {
    verifyData((const unsigned char*)expected, expectedLen);
  }

  void verifyData(const unsigned char* expected, size_t expectedLen) const {
    size_t offset = 0;
    for (size_t idx = 0; idx < buffers.size(); ++idx) {
      const auto& buf = buffers[idx];
      size_t cmpLen = std::min(buf.length, expectedLen - offset);
      CHECK_EQ(memcmp(buf.buffer, expected + offset, cmpLen), 0);
      CHECK_EQ(cmpLen, buf.length);
      offset += cmpLen;
    }
    CHECK_EQ(offset, expectedLen);
  }

  void clearData() {
    for (auto& buffer : buffers) {
      buffer.free();
    }
    buffers.clear();
  }

  size_t dataRead() const {
    size_t ret = 0;
    for (const auto& buf : buffers) {
      ret += buf.length;
    }
    return ret;
  }

  void coalesce() {
    if (buffers.empty()) {
      return;
    }

    std::unique_ptr<IOBuf> coalesced;

    for (auto& buf : buffers) {
      if (!buf.ioBuf) {
        return;
      }

      if (!coalesced) {
        coalesced = std::move(buf.ioBuf);
      } else {
        coalesced->appendToChain(std::move(buf.ioBuf));
      }
    }
    buffers.clear();
    coalesced->coalesce();
    buffers.emplace_back(std::move(coalesced));
  }

  class Buffer {
   public:
    Buffer() : buffer(nullptr), length(0) {}
    Buffer(char* buf, size_t len) : buffer(buf), length(len) {}
    explicit Buffer(std::unique_ptr<IOBuf> buf)
        : buffer((char*)buf->writableData()),
          length(buf->length()),
          ioBuf(std::move(buf)) {}

    void reset() {
      buffer = nullptr;
      length = 0;
      ioBuf.reset();
    }
    void allocate(size_t len) {
      assert(buffer == nullptr);
      this->buffer = static_cast<char*>(malloc(len));
      this->length = len;
    }
    void free() {
      if (!ioBuf) {
        ::free(buffer);
      }
      reset();
    }

    char* buffer;
    size_t length;
    std::unique_ptr<IOBuf> ioBuf;
  };

  StateEnum state;
  folly::AsyncSocketException exception;
  std::vector<Buffer> buffers;
  Buffer currentBuffer;
  std::function<void()> dataAvailableCallback;
  const size_t maxBufferSz;
};

} // namespace folly::test
