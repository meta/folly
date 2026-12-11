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

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ
#include <dlfcn.h>
#endif

namespace folly {
namespace detail {

#if FOLLY_DETAIL_LINUX_GLIBC_RSEQ
constinit std::ptrdiff_t linux_glibc_rseq_abi_offset =
    linux_glibc_rseq_unavailable;

/// linux_glibc_rseq_init
///
/// Cache the rseq offset before ordinary constructors in this link unit.
/// Use dlsym to avoid requiring rseq symbols at link time. Fully static glibc
/// builds report rseq unavailable because dlsym cannot find those symbols.
[[gnu::constructor(101)]] static void linux_glibc_rseq_init() noexcept {
  const auto* const size =
      static_cast<const unsigned int*>(dlsym(RTLD_DEFAULT, "__rseq_size"));
  if (size != nullptr && *size != 0) {
    const auto* const offset = static_cast<const std::ptrdiff_t*>(
        dlsym(RTLD_DEFAULT, "__rseq_offset"));
    if (offset != nullptr && (*offset & 1) == 0) {
      linux_glibc_rseq_abi_offset = *offset;
    }
  }
}
#endif

} // namespace detail
} // namespace folly
