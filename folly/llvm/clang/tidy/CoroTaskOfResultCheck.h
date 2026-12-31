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

#include <optional>
#include <vector>

#include <clang-tidy/ClangTidyCheck.h>

namespace folly::clang_tidy {

// See `CoroTaskOfResultCheck.md` for matching rules and options, and
// `folly-coro-task-of-result.md` for how to fix the warning.
class CoroTaskOfResultCheck : public clang::tidy::ClangTidyCheck {
 public:
  CoroTaskOfResultCheck(
      llvm::StringRef Name, clang::tidy::ClangTidyContext* Context);
  bool isLanguageVersionSupported(
      const clang::LangOptions& LangOpts) const override {
    return LangOpts.CPlusPlus20;
  }
  void storeOptions(clang::tidy::ClangTidyOptions::OptionMap& Opts) override;
  void registerMatchers(clang::ast_matchers::MatchFinder* Finder) override;
  void check(
      const clang::ast_matchers::MatchFinder::MatchResult& Result) override;

 private:
  struct TaskOfValue {
    const clang::TemplateDecl* Task;
    const clang::TemplateDecl* Value;
  };
  std::optional<TaskOfValue> canonicalTaskOfValue(clang::QualType T) const;
  std::optional<TaskOfValue> taskOfValue(clang::QualType T) const;

  // Fully qualified class template names, without a leading `::`
  const std::vector<llvm::StringRef> TaskTypes;
  const std::vector<llvm::StringRef> ValueOrErrorTypes;
};

} // namespace folly::clang_tidy
