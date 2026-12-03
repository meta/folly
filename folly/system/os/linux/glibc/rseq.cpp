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

#include <folly/system/os/linux/glibc/rseq.h>

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ && !FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT
#include <dlfcn.h>
#endif

namespace folly {
namespace detail {

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ && !FOLLY_DETAIL_LINUX_GLIBC_RSEQ_DIRECT
constinit relaxed_atomic<std::ptrdiff_t> linux_glibc_rseq_abi_offset{
    linux_glibc_rseq_unprobed};

std::ptrdiff_t linux_glibc_rseq_find_abi_offset_slow() noexcept {
  auto result = linux_glibc_rseq_unavailable;
  const auto* const size =
      static_cast<const unsigned int*>(dlsym(RTLD_DEFAULT, "__rseq_size"));
  if (size != nullptr && *size != 0) {
    const auto* const offset = static_cast<const std::ptrdiff_t*>(
        dlsym(RTLD_DEFAULT, "__rseq_offset"));
    if (offset != nullptr && (*offset & 1) == 0) {
      result = *offset;
    }
  }
  // Concurrent probes may repeat the lookup; the offset publishes no data.
  linux_glibc_rseq_abi_offset.store(result);
  return result;
}

int linux_glibc_rseq_getcpu_slow() noexcept {
  const auto offset = linux_glibc_rseq_offset();
  return offset == linux_glibc_rseq_unavailable
      ? -1
      : linux_glibc_rseq_read_cpu_id(offset);
}
#endif

} // namespace detail
} // namespace folly
