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

#include <chrono>
#include <optional>
#include <set>
#include <string>

#if defined(__linux__)
#include <net/if.h>
#endif

#include <folly/Conv.h>
#include <folly/Function.h>
#include <folly/IPAddress.h>
#include <folly/io/async/IoUringZeroCopyBufferPool.h>
#include <folly/lang/Bits.h>

namespace folly {
#if FOLLY_HAS_LIBURING

// Callback types for IoUringBackend configuration
using ResolveNapiIdCallback =
    folly::Function<int(int ifindex, uint32_t queueId)>;
using SrcPortForQueueIdCallback = folly::Function<int(
    const folly::IPAddress& destAddr,
    uint16_t destPort,
    int targetQueueId,
    const char* ifname,
    uint16_t startPort,
    uint16_t minPort,
    uint16_t maxPort)>;

struct IoUringOptions {
  enum class ProvidedBufferRingMode {
    Fixed,
    Dynamic,
  };

  enum Flags {
    POLL_SQ = 0x1,
    POLL_CQ = 0x2,
    POLL_SQ_IMMEDIATE_IO = 0x4, // do not enqueue I/O operations
  };

  IoUringOptions() = default;
  IoUringOptions(const IoUringOptions&) = delete;
  IoUringOptions& operator=(const IoUringOptions&) = delete;
  IoUringOptions(IoUringOptions&&) = default;
  IoUringOptions& operator=(IoUringOptions&&) = default;
  ~IoUringOptions() = default;

  IoUringOptions& setCapacity(uint32_t v) {
    capacity = v;
    return *this;
  }

  IoUringOptions& setMinCapacity(uint32_t v) {
    minCapacity = v;

    return *this;
  }

  IoUringOptions& setMaxSubmit(uint32_t v) {
    maxSubmit = v;

    return *this;
  }

  IoUringOptions& setSqeSize(int32_t v) {
    sqeSize = v;

    return *this;
  }

  IoUringOptions& setMaxGet(uint32_t v) {
    maxGet = v;

    return *this;
  }

  IoUringOptions& setUseRegisteredFds(uint32_t v) {
    registeredFds = v;
    return *this;
  }

  IoUringOptions& setFlags(uint32_t v) {
    flags = v;

    return *this;
  }

  IoUringOptions& setSQIdle(std::chrono::milliseconds v) {
    sqIdle = v;

    return *this;
  }

  IoUringOptions& setCQIdle(std::chrono::milliseconds v) {
    cqIdle = v;

    return *this;
  }

  // Set the CPU as preferred for submission queue poll thread.
  //
  // This only has effect if POLL_SQ flag is specified.
  //
  // Can call multiple times to specify multiple CPUs.
  IoUringOptions& setSQCpu(uint32_t v) {
    sqCpus.insert(v);

    return *this;
  }

  // Set the preferred CPUs for submission queue poll thread(s).
  //
  // This only has effect if POLL_SQ flag is specified.
  IoUringOptions& setSQCpus(std::set<uint32_t> const& cpus) {
    sqCpus.insert(cpus.begin(), cpus.end());

    return *this;
  }

  IoUringOptions& setSQGroupName(const std::string& v) {
    sqGroupName = v;

    return *this;
  }

  IoUringOptions& setSQGroupNumThreads(uint32_t v) {
    sqGroupNumThreads = v;

    return *this;
  }

  IoUringOptions& setInitialProvidedBuffers(uint32_t eachSize, uint32_t count) {
    initialProvidedBuffersCount = count;
    initialProvidedBuffersEachSize = eachSize;
    return *this;
  }

  IoUringOptions& setProvidedBufferRingMode(ProvidedBufferRingMode mode) {
    providedBufferRingMode = mode;
    return *this;
  }

  IoUringOptions& setProvidedBufRings(uint32_t v) {
    if (!folly::isPowTwo(v)) {
      throw std::runtime_error(
          folly::to<std::string>(
              "number of provided buffer rings must be a power of 2"));
    }
    providedBufRings = v;
    return *this;
  }

  IoUringOptions& setRegisterRingFd(bool v) {
    registerRingFd = v;

    return *this;
  }

  IoUringOptions& setTaskRunCoop(bool v) {
    taskRunCoop = v;

    return *this;
  }

  IoUringOptions& setDeferTaskRun(bool v) {
    deferTaskRun = v;

    return *this;
  }

  IoUringOptions& setDisableIoWait(bool v) {
    disableIoWait = v;

    return *this;
  }

  IoUringOptions& setTimeout(std::chrono::microseconds v) {
    timeout = v;

    return *this;
  }

  IoUringOptions& setBatchSize(int v) {
    batchSize = v;

    return *this;
  }

  IoUringOptions& setBatchTimeoutAfterFirstCompletion(bool v) {
    batchTimeoutAfterFirstCompletion = v;

    return *this;
  }

  IoUringOptions& setZeroCopyRx(bool v) {
    zeroCopyRx = v;

    return *this;
  }

  IoUringOptions& setZeroCopyImport(bool v) {
    zcRxImport = v;

    return *this;
  }

  IoUringOptions& setZeroCopyRxNoDev(bool v) {
    zcRxNoDev = v;

    return *this;
  }

  IoUringOptions& setZeroCopyRxInterface(std::string v) {
    zcRxIfname = std::move(v);
    zcRxIfindex = ::if_nametoindex(zcRxIfname.c_str());
    if (zcRxIfindex == 0) {
      throw std::runtime_error(
          folly::to<std::string>(
              "invalid network interface name: ",
              zcRxIfname,
              ", errno: ",
              errno));
    }

    return *this;
  }

  IoUringOptions& setZeroCopyRxQueue(int queueId) {
    zcRxQueueId = queueId;

    return *this;
  }

  IoUringOptions& setResolveNapiCallback(ResolveNapiIdCallback&& v) {
    resolveNapiId = std::move(v);

    return *this;
  }

  IoUringOptions& setZcrxSrcPortCallback(SrcPortForQueueIdCallback&& v) {
    srcPortQueueId = std::move(v);

    return *this;
  }

  IoUringOptions& setZeroCopyRxNumBuffers(int v) {
    zcRxNumBuffers = v;

    return *this;
  }

  IoUringOptions& setZeroCopyRxRefillEntries(int v) {
    zcRxRefillEntries = v;

    return *this;
  }

  IoUringOptions& setZeroCopyRxBufferSizeHint(uint32_t v) {
    zcRxBufferSizeHint = v;

    return *this;
  }

  IoUringOptions& setZeroCopyRxReturnBatchSize(uint32_t v) {
    zcRxReturnBatchSize = v;

    return *this;
  }

  IoUringOptions& setEnableIncrementalBuffers(bool v) {
    enableIncrementalBuffers = v;

    return *this;
  }

  IoUringOptions& setArenaRegion(void* base, size_t size, uint32_t index) {
    arenaRegion.iov_base = base;
    arenaRegion.iov_len = size;
    arenaIndex = index;
    return *this;
  }

  int32_t sqeSize{-1};

  uint32_t capacity{256};
  uint32_t minCapacity{0};
  uint32_t maxSubmit{128};
  uint32_t maxGet{256};
  uint32_t registeredFds{0};
  uint32_t sqGroupNumThreads{1};
  uint32_t initialProvidedBuffersCount{0};
  uint32_t initialProvidedBuffersEachSize{0};
  uint32_t providedBufRings{1};
  ProvidedBufferRingMode providedBufferRingMode{ProvidedBufferRingMode::Fixed};

  uint32_t flags{0};

  // Minimum number of requests (defined as sockets with data to read) to wait
  // for per io_uring_enter
  int batchSize{0};

  bool registerRingFd{false};
  bool taskRunCoop{false};
  bool deferTaskRun{false};

  // Disable io_uring iowait accounting by passing IORING_ENTER_NO_IOWAIT on
  // io_uring_enter, so that waiting for completions is not charged as iowait
  // time. This stops io_uring from inflating cgroup io.pressure / iowait
  // accounting when backend threads park in io_uring_enter with no real I/O
  // outstanding. Requires a kernel with IORING_FEAT_NO_IOWAIT; otherwise
  // io_uring_set_iowait is a no-op that returns -EOPNOTSUPP. Independent of
  // request batching.
  bool disableIoWait{false};

  // Maximum amount of time to wait (in microseconds) per io_uring_enter
  // Both timeout _and_ batchSize must be set for io_uring_enter wait_nr to be
  // set!
  std::chrono::microseconds timeout{0};

  // Request batching only: wait without a deadline for the first completion,
  // then up to `timeout` for the rest of the batch. Idle loops then sleep
  // instead of waking every `timeout`, but a lone completion waits the full
  // `timeout`. When false, `timeout` bounds each whole wait.
  bool batchTimeoutAfterFirstCompletion{false};
  std::chrono::milliseconds sqIdle{0};
  std::chrono::milliseconds cqIdle{0};

  std::set<uint32_t> sqCpus;

  std::string sqGroupName;

  // Zero copy receive
  bool zeroCopyRx{false};
  bool zcRxImport{false};
  // Register zcrx without a netdev (ZCRX_REG_NODEV). All data is copied by the
  // kernel, so no interface, queue or napi steering information is needed.
  bool zcRxNoDev{false};
  std::string zcRxIfname;
  int zcRxQueueId{-1};
  int zcRxIfindex{-1};
  ResolveNapiIdCallback resolveNapiId;
  SrcPortForQueueIdCallback srcPortQueueId;
  int zcRxNumBuffers{-1};
  int zcRxRefillEntries{-1};
  uint32_t zcRxBufferSizeHint{0};
  // Freed zcrx buffers each thread holds per pool before returning them in
  // one batch. 1 returns every buffer when it is freed. At most 64.
  uint32_t zcRxReturnBatchSize{1};

  // Incremental Buffers
  bool enableIncrementalBuffers{false};

  struct iovec arenaRegion{};
  uint32_t arenaIndex{0};
};
#endif

} // namespace folly
