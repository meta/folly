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

#include <functional>
#include <memory>

#include <folly/io/async/AsyncSocket.h>
#include <folly/io/async/EventBaseBackendBase.h>
#include <folly/io/async/testing/AsyncSocketTestCallbacks.h> // @shim
#include <folly/io/async/testing/BlockingSocket.h>
#include <folly/io/async/testing/CallbackStateEnum.h>
#include <folly/io/async/testing/TestServerSocket.h>
#include <folly/net/NetOps.h>
#include <folly/net/NetworkSocket.h>
#include <folly/portability/Sockets.h>

namespace folly::test {

class TestEventBaseBackend : public folly::EventBaseBackendBase {
 public:
  explicit TestEventBaseBackend() : evb_(EventBase::getDefaultBackend()) {}

  event_base* getEventBase() override { return evb_->getEventBase(); }
  int eb_event_base_loop(int flags) override {
    return evb_->eb_event_base_loop(flags);
  }
  int eb_event_base_loopbreak() override {
    return evb_->eb_event_base_loopbreak();
  }

  int eb_event_add(Event& event, const struct timeval* timeout) override {
    return evb_->eb_event_add(event, timeout);
  }
  int eb_event_del(Event& event) override { return evb_->eb_event_del(event); }

  bool eb_event_active(Event& event, int res) override {
    return evb_->eb_event_active(event, res);
  }

  void queueRecvZc(
      int fd,
      void* buf,
      unsigned long nbytes,
      EventBaseBackendBase::RecvZcCallback&& callback) override {
    queued = true;
    bytes = netops::recv(NetworkSocket::fromFd(fd), buf, nbytes, MSG_DONTWAIT);
    recvZcCb = std::move(callback);
  }

  bool queued{false};
  ssize_t bytes{0};
  EventBaseBackendBase::RecvZcCallback recvZcCb;

 private:
  std::unique_ptr<folly::EventBaseBackendBase> evb_;
};

class ReadvCallback : public folly::AsyncTransport::ReadCallback {
 public:
  ReadvCallback(size_t bufferSize, size_t len)
      : state_(STATE_WAITING),
        exception_(folly::AsyncSocketException::UNKNOWN, "none"),
        queue_(folly::IOBufIovecBuilder::Options().setBlockSize(bufferSize)),
        len_(len) {
    setReadMode(folly::AsyncTransport::ReadCallback::ReadMode::ReadVec);
  }

  ~ReadvCallback() override = default;

  void getReadBuffer(void** bufReturn, size_t* lenReturn) override {
    std::ignore = bufReturn;
    std::ignore = lenReturn;

    CHECK(false); // this should not be called
  }

  void getReadBuffers(folly::IOBufIovecBuilder::IoVecVec& iovs) override {
    queue_.allocateBuffers(iovs, len_);
  }

  void readDataAvailable(size_t len) noexcept override {
    auto tmp = queue_.extractIOBufChain(len);
    if (!buf_) {
      buf_ = std::move(tmp);
    } else {
      buf_->prependChain(std::move(tmp));
    }
  }

  bool isBufferMovable() noexcept override { return true; }
  void readBufferAvailable(std::unique_ptr<IOBuf> readBuf) noexcept override {
    if (!buf_) {
      buf_ = std::move(readBuf);
    } else {
      buf_->appendToChain(std::move(readBuf));
    }
  }

  void reset() { buf_.reset(); }

  void readEOF() noexcept override { state_ = STATE_SUCCEEDED; }

  void readErr(const folly::AsyncSocketException& ex) noexcept override {
    state_ = STATE_FAILED;
    exception_ = ex;
  }

  void verifyData(const std::string& data) const {
    CHECK(buf_);
    auto r = buf_->coalesce();
    std::string tmp;
    tmp.assign(reinterpret_cast<const char*>(r.begin()), r.end() - r.begin());
    CHECK_EQ(data, tmp);
  }

  std::unique_ptr<folly::IOBuf> buf_;

 private:
  StateEnum state_;
  folly::AsyncSocketException exception_;
  folly::IOBufIovecBuilder queue_;
  const size_t len_;
};

class BufferCallback : public folly::AsyncTransport::BufferCallback {
 public:
  BufferCallback(folly::AsyncSocket* socket, size_t expectedBytes)
      : socket_(socket),
        expectedBytes_(expectedBytes),
        buffered_(false),
        bufferCleared_(false) {}

  void onEgressBuffered() override {
    size_t bytesWritten = socket_->getAppBytesWritten();
    size_t bytesBuffered = socket_->getAppBytesBuffered();
    CHECK_GT(bytesBuffered, 0);
    CHECK_EQ(expectedBytes_, bytesWritten + bytesBuffered);
    buffered_ = true;
  }

  void onEgressBufferCleared() override {
    size_t bytesWritten = socket_->getAppBytesWritten();
    size_t bytesBuffered = socket_->getAppBytesBuffered();
    CHECK_EQ(0, bytesBuffered);
    CHECK_EQ(expectedBytes_, bytesWritten);
    bufferCleared_ = true;
  }

  bool hasBuffered() const { return buffered_; }

  bool hasBufferCleared() const { return bufferCleared_; }

 private:
  folly::AsyncSocket* socket_{nullptr};
  size_t expectedBytes_{0};
  bool buffered_{false};
  bool bufferCleared_{false};
};

class ZeroCopyReadCallback : public folly::AsyncTransport::ReadCallback {
 public:
  explicit ZeroCopyReadCallback(
      folly::AsyncTransport::ReadCallback::ZeroCopyMemStore* memStore,
      size_t _maxBufferSz = 4096)
      : memStore_(memStore),
        state(STATE_WAITING),
        exception(folly::AsyncSocketException::UNKNOWN, "none"),
        maxBufferSz(_maxBufferSz) {}

  ~ZeroCopyReadCallback() override { currentBuffer.free(); }

  // zerocopy
  folly::AsyncTransport::ReadCallback::ZeroCopyMemStore*
  readZeroCopyEnabled() noexcept override {
    return memStore_;
  }

  void getZeroCopyFallbackBuffer(
      void** bufReturn, size_t* lenReturn) noexcept override {
    if (!currentZeroCopyBuffer.buffer) {
      currentZeroCopyBuffer.allocate(maxBufferSz);
    }
    *bufReturn = currentZeroCopyBuffer.buffer;
    *lenReturn = currentZeroCopyBuffer.length;
  }

  void readZeroCopyDataAvailable(
      std::unique_ptr<folly::IOBuf>&& zeroCopyData,
      size_t additionalBytes) noexcept override {
    auto ioBuf = std::move(zeroCopyData);
    if (additionalBytes) {
      auto tmp = folly::IOBuf::takeOwnership(
          currentZeroCopyBuffer.buffer,
          currentZeroCopyBuffer.length,
          0,
          additionalBytes);
      currentZeroCopyBuffer.reset();
      if (ioBuf) {
        ioBuf->prependChain(std::move(tmp));
      } else {
        ioBuf = std::move(tmp);
      }
    }

    if (!data_) {
      data_ = std::move(ioBuf);
    } else {
      data_->prependChain(std::move(ioBuf));
    }
  }

  void getReadBuffer(void** bufReturn, size_t* lenReturn) override {
    if (!currentBuffer.buffer) {
      currentBuffer.allocate(maxBufferSz);
    }
    *bufReturn = currentBuffer.buffer;
    *lenReturn = currentBuffer.length;
  }

  void readDataAvailable(size_t len) noexcept override {
    auto ioBuf = folly::IOBuf::takeOwnership(
        currentBuffer.buffer, currentBuffer.length, 0, len);
    currentBuffer.reset();

    if (!data_) {
      data_ = std::move(ioBuf);
    } else {
      data_->prependChain(std::move(ioBuf));
    }
  }

  bool isBufferMovable() noexcept override { return true; }
  void readBufferAvailable(std::unique_ptr<IOBuf> readBuf) noexcept override {
    if (!data_) {
      data_ = std::move(readBuf);
    } else {
      data_->prependChain(std::move(readBuf));
    }
  }

  void readEOF() noexcept override { state = STATE_SUCCEEDED; }

  void readErr(const folly::AsyncSocketException& ex) noexcept override {
    state = STATE_FAILED;
    exception = ex;
  }

  void verifyData(const std::string& expected) const {
    verifyData((const unsigned char*)expected.data(), expected.size());
  }

  void verifyData(const unsigned char* expected, size_t expectedLen) const {
    CHECK(!!data_);
    auto len = data_->computeChainDataLength();
    CHECK_EQ(len, expectedLen);

    auto* buf = data_.get();
    auto* current = buf;
    size_t offset = 0;

    do {
      size_t cmpLen = std::min(current->length(), expectedLen - offset);
      CHECK_EQ(cmpLen, current->length());
      CHECK_EQ(memcmp(current->data(), expected + offset, cmpLen), 0);
      offset += cmpLen;

      current = current->next();
    } while (current != buf);

    std::ignore = expected;
    CHECK_EQ(offset, expectedLen);
  }

  class Buffer {
   public:
    Buffer() = default;
    Buffer(char* buf, size_t len) : buffer(buf), length(len) {}
    ~Buffer() {
      if (buffer) {
        ::free(buffer);
      }
    }

    void reset() {
      buffer = nullptr;
      length = 0;
    }
    void allocate(size_t len) {
      CHECK(buffer == nullptr);
      buffer = static_cast<char*>(malloc(len));
      length = len;
    }
    void free() {
      ::free(buffer);
      reset();
    }

    char* buffer{nullptr};
    size_t length{0};
  };
  folly::AsyncTransport::ReadCallback::ZeroCopyMemStore* memStore_;
  StateEnum state;
  folly::AsyncSocketException exception;
  Buffer currentBuffer, currentZeroCopyBuffer;
  std::function<void()> dataAvailableCallback;
  const size_t maxBufferSz;
  std::unique_ptr<folly::IOBuf> data_;
};

class ReadVerifier {};

class TestSendMsgParamsCallback
    : public folly::AsyncSocket::SendMsgParamsCallback {
 public:
  TestSendMsgParamsCallback(int flags, uint32_t dataSize, void* data)
      : flags_(flags),
        writeFlags_(folly::WriteFlags::NONE),
        dataSize_(dataSize),
        data_(data),
        queriedFlags_(false),
        queriedData_(false) {}

  void reset(int flags) {
    flags_ = flags;
    writeFlags_ = folly::WriteFlags::NONE;
    queriedFlags_ = false;
    queriedData_ = false;
  }

  int getFlagsImpl(
      folly::WriteFlags flags, int /*defaultFlags*/) noexcept override {
    queriedFlags_ = true;
    if (writeFlags_ == folly::WriteFlags::NONE) {
      writeFlags_ = flags;
    } else {
      assert(flags == writeFlags_);
    }
    return flags_;
  }

  void getAncillaryData(
      folly::WriteFlags flags,
      void* data,
      const folly::AsyncSocket::WriteRequestTag& tag,
      const bool /* byteEventsEnabled */) noexcept override {
    CHECK_EQ(tag, expectedTag_);
    queriedData_ = true;
    if (writeFlags_ == folly::WriteFlags::NONE) {
      writeFlags_ = flags;
    } else {
      assert(flags == writeFlags_);
    }
    assert(data != nullptr);
    memcpy(data, data_, dataSize_);
  }

  uint32_t getAncillaryDataSize(
      folly::WriteFlags flags,
      const folly::AsyncSocket::WriteRequestTag& tag,
      const bool /* byteEventsEnabled */) noexcept override {
    CHECK_EQ(tag, expectedTag_);
    if (writeFlags_ == folly::WriteFlags::NONE) {
      writeFlags_ = flags;
    } else {
      assert(flags == writeFlags_);
    }
    return dataSize_;
  }

  void wroteBytes(
      const folly::AsyncSocket::WriteRequestTag& tag) noexcept override {
    CHECK_EQ(tag, expectedTag_);
    tagLastWritten_ = tag;
  }

  int flags_;
  folly::WriteFlags writeFlags_;
  uint32_t dataSize_;
  void* data_;
  bool queriedFlags_;
  bool queriedData_;
  folly::AsyncSocket::WriteRequestTag expectedTag_{
      folly::AsyncSocket::WriteRequestTag::EmptyDummy()};
  std::optional<folly::AsyncSocket::WriteRequestTag> tagLastWritten_;
};

class TestServer : public TestServerSocket {
 public:
  using TestServerSocket::TestServerSocket;

  /**
   * Accept a connection, read data from it, and verify that it matches the
   * data in the specified buffer.
   */
  void verifyConnection(const char* buf, size_t len) {
    // accept a connection
    std::shared_ptr<BlockingSocket> acceptedSocket = accept();
    // read the data and compare it to the specified buffer
    std::unique_ptr<uint8_t[]> readbuf(new uint8_t[len]);
    acceptedSocket->readAll(readbuf.get(), len);
    CHECK_EQ(memcmp(buf, readbuf.get(), len), 0);
    // make sure we get EOF next
    uint32_t bytesRead = acceptedSocket->read(readbuf.get(), len);
    CHECK_EQ(bytesRead, 0);
  }
};

} // namespace folly::test
