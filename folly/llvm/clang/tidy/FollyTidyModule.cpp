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

#include <folly/llvm/clang/tidy/FollyTidyModule.h>

#include <clang-tidy/ClangTidyModule.h>
#include <folly/llvm/clang/tidy/CoroTaskOfResultCheck.h>

namespace folly::clang_tidy {

void addFollyChecks(clang::tidy::ClangTidyCheckFactories& factories) {
  factories.registerCheck<CoroTaskOfResultCheck>("folly-coro-task-of-result");
}

} // namespace folly::clang_tidy
