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

#include <folly/python/Weak.h>

#if defined(__APPLE__)
#include <TargetConditionals.h> // @manual
#endif

// Apple mobile OSes ship no Python interpreter; Weak.h defines the helper
// inline there.
#if !(defined(__APPLE__) && (TARGET_OS_SIMULATOR || TARGET_OS_IPHONE))

#if defined(__APPLE__) || defined(__linux__)
// Declared here rather than in Weak.h: each spelling exists only in some
// Python versions, so includers must not be able to call either directly.
extern "C" {
#if defined(__APPLE__)
__attribute__((weak_import)) extern int Py_IsFinalizing(void);
__attribute__((weak_import)) extern int _Py_IsFinalizing(void);
#else
__attribute__((weak)) extern int Py_IsFinalizing(void);
__attribute__((weak)) extern int _Py_IsFinalizing(void);
#endif
} // extern "C"
#endif

namespace folly::python {

bool isFinalizing() {
  if (!isLinked()) {
    return false;
  }
#if defined(__APPLE__) || defined(__linux__)
  if (auto* f = Py_IsFinalizing; f != nullptr) {
    return f() != 0;
  }
  if (auto* g = _Py_IsFinalizing; g != nullptr) {
    return g() != 0;
  }
  return false;
#elif PY_VERSION_HEX < 0x030d0000 // < 3.13
  return _Py_IsFinalizing() != 0;
#else
  return Py_IsFinalizing() != 0;
#endif
}

} // namespace folly::python

#endif // Apple mobile OSes ship no Python interpreter
