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

#include <folly/CppAttributes.h> // FOLLY_HAS_ATTRIBUTE

/// Marks a function that returns `result` without being a `result` coroutine.
/// A coroutine catches any exception that escapes its body and returns it as
/// an error.  A plain function has no such implicit catch, so exceptions from
/// its body reach the caller unless it handles them itself.  The marker says
/// so at the declaration:
///
///   FOLLY_RESULT_MAY_THROW result<int> parse(std::string_view);
///   auto f = [](int x) FOLLY_RESULT_MAY_THROW -> result<int> { ... };
///
/// One mark on any declaration covers the definition.
#if FOLLY_HAS_ATTRIBUTE(coro_wrapper)
#define FOLLY_RESULT_MAY_THROW __attribute__((coro_wrapper))
#else
#define FOLLY_RESULT_MAY_THROW
#endif
