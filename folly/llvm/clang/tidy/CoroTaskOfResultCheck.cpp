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

#include <folly/llvm/clang/tidy/CoroTaskOfResultCheck.h>

#include <clang-tidy/utils/OptionsUtils.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/TypeLoc.h>
#include <clang/ASTMatchers/ASTMatchers.h>

using namespace clang;
using namespace clang::ast_matchers;

namespace folly::clang_tidy {

namespace {

constexpr llvm::StringLiteral kDefaultTaskTypes =
    "folly::coro::movable_task;folly::coro::movable_task_with_executor;"
    "folly::coro::now_task;"
    "folly::coro::now_task_with_executor;folly::coro::safe_task;"
    "folly::coro::safe_task_with_executor";

// A dependent type like `result<U>` can name its template before Clang
// has a record declaration for the specialization.
const TemplateDecl* classTemplateOf(QualType T) {
  T = T.getCanonicalType();
  if (const auto* Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
          T->getAsCXXRecordDecl())) {
    return Spec->getSpecializedTemplate();
  }
  if (const auto* TST = T->getAs<TemplateSpecializationType>()) {
    return TST->getTemplateName().getAsTemplateDecl();
  }
  return nullptr;
}

bool isListed(const NamedDecl* D, const std::vector<llvm::StringRef>& Names) {
  return D && llvm::is_contained(Names, D->getQualifiedNameAsString());
}

// The first type argument can follow a non-type argument, as in
// `safe_task<S, T>`.
std::optional<QualType> firstTypeArg(QualType T) {
  T = T.getCanonicalType();
  llvm::ArrayRef<TemplateArgument> Args;
  if (const auto* Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
          T->getAsCXXRecordDecl())) {
    // The specialization includes default arguments omitted at the use site.
    Args = Spec->getTemplateArgs().asArray();
  } else if (const auto* TST = T->getAs<TemplateSpecializationType>()) {
    Args = TST->template_arguments();
  }
  for (const TemplateArgument& Arg : Args) {
    if (Arg.getKind() == TemplateArgument::Type) {
      return Arg.getAsType();
    }
  }
  return std::nullopt;
}

} // namespace

CoroTaskOfResultCheck::CoroTaskOfResultCheck(
    llvm::StringRef Name, clang::tidy::ClangTidyContext* Context)
    : ClangTidyCheck(Name, Context),
      TaskTypes(
          clang::tidy::utils::options::parseStringList(
              Options.get("TaskTypes", kDefaultTaskTypes))),
      ValueOrErrorTypes(
          clang::tidy::utils::options::parseStringList(
              Options.get("ValueOrErrorTypes", "folly::result;folly::Try"))) {}

void CoroTaskOfResultCheck::storeOptions(
    clang::tidy::ClangTidyOptions::OptionMap& Opts) {
  Options.store(
      Opts,
      "TaskTypes",
      clang::tidy::utils::options::serializeStringList(TaskTypes));
  Options.store(
      Opts,
      "ValueOrErrorTypes",
      clang::tidy::utils::options::serializeStringList(ValueOrErrorTypes));
}

void CoroTaskOfResultCheck::registerMatchers(MatchFinder* Finder) {
  // Avoid checking system headers, where clang-tidy normally hides warnings.
  // This skips them even with `--system-headers`.
  // Check the template before substitution. A caller can supply `result<int>`
  // for `T` even when the function only declares `now_task<T>`.
  Finder->addMatcher(
      functionDecl(
          unless(isExpansionInSystemHeader()),
          unless(isImplicit()),
          unless(isInstantiated()))
          .bind("fn"),
      this);
  Finder->addMatcher(
      typedefNameDecl(
          unless(isExpansionInSystemHeader()), unless(isInstantiated()))
          .bind("alias"),
      this);
}

std::optional<CoroTaskOfResultCheck::TaskOfValue>
CoroTaskOfResultCheck::canonicalTaskOfValue(QualType T) const {
  T = T.getCanonicalType();
  const TemplateDecl* Task = classTemplateOf(T);
  if (!isListed(Task, TaskTypes)) {
    return std::nullopt;
  }
  std::optional<QualType> ValueType = firstTypeArg(T);
  if (!ValueType) {
    return std::nullopt;
  }
  const TemplateDecl* Value = classTemplateOf(*ValueType);
  if (!isListed(Value, ValueOrErrorTypes)) {
    return std::nullopt;
  }
  // `TaskPromise` in `Task.h` rejects rvalue references. For example,
  // `now_task<result<U&&>>` can't become `now_task<U&&>`.
  if (std::optional<QualType> Inner = firstTypeArg(*ValueType);
      Inner && (*Inner)->isRValueReferenceType()) {
    return std::nullopt;
  }
  return TaskOfValue{Task, Value};
}

// Match the canonical type first. Only the spelling tells us whether to
// suppress the warning here. Recursing into both the pattern and the
// expansion of each alias template can double the work at each step.
std::optional<CoroTaskOfResultCheck::TaskOfValue>
CoroTaskOfResultCheck::taskOfValue(QualType T) const {
  std::optional<TaskOfValue> Found = canonicalTaskOfValue(T);
  QualType Ty = T;
  while (Found) {
    // Look past qualifiers like `folly::coro::` without losing aliases.
    while (!isa<
           TypedefType,
           TemplateSpecializationType,
           RecordType,
           AutoType,
           DecltypeType>(Ty)) {
      QualType Next = Ty->getLocallyUnqualifiedSingleStepDesugaredType();
      if (Next == Ty) {
        return std::nullopt;
      }
      Ty = Next;
    }
    // A plain alias has its own declaration. Neither `auto` nor `decltype`
    // spells out the task type here.
    if (isa<TypedefType, AutoType, DecltypeType>(Ty)) {
      return std::nullopt;
    }
    const auto* TST = dyn_cast<TemplateSpecializationType>(Ty);
    if (!TST || !TST->isTypeAlias()) {
      return Found;
    }
    const auto* AliasTemplate = dyn_cast_or_null<TypeAliasTemplateDecl>(
        TST->getTemplateName().getAsTemplateDecl());
    // If the pattern already says `now_task<result<T>>`, warn there once.
    // For `value_task<T>`, only the use supplies `result<int>`.
    if (!AliasTemplate ||
        canonicalTaskOfValue(
            AliasTemplate->getTemplatedDecl()->getUnderlyingType())) {
      return std::nullopt;
    }
    Ty = TST->getAliasedType();
  }
  return std::nullopt;
}

void CoroTaskOfResultCheck::check(const MatchFinder::MatchResult& Result) {
  SourceLocation Loc;
  std::optional<TaskOfValue> Found;
  if (const auto* Fn = Result.Nodes.getNodeAs<FunctionDecl>("fn")) {
    const auto* Method = dyn_cast<CXXMethodDecl>(Fn);
    // An override can't change a task returned by value to a different type.
    // For a dependent base, Clang may not know the overridden method yet.
    // A method marked `final` without `virtual` must be an override.
    if (!Fn->isFirstDecl() ||
        (Method &&
         (Method->size_overridden_methods() > 0 ||
          Method->hasAttr<OverrideAttr>() ||
          (Method->hasAttr<FinalAttr>() && !Method->isVirtualAsWritten())))) {
      return;
    }
    Found = taskOfValue(Fn->getReturnType());
    // `getReturnTypeSourceRange()` misses trailing return types on lambdas.
    FunctionTypeLoc FnLoc = Fn->getFunctionTypeLoc();
    Loc = FnLoc ? FnLoc.getReturnLoc().getBeginLoc() : Fn->getLocation();
  } else {
    const auto* Alias = Result.Nodes.getNodeAs<TypedefNameDecl>("alias");
    Found = taskOfValue(Alias->getUnderlyingType());
    Loc = Alias->getLocation();
  }
  if (!Found) {
    return;
  }
  diag(
      Loc,
      "awaiting '%0' can throw or return an error in '%1'; "
      "remove the wrapper and let the task propagate errors")
      << Found->Task->getName() << Found->Value->getName();
}

} // namespace folly::clang_tidy
