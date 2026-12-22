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

#include <folly/coro/WithMetadata.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <folly/Conv.h>
#include <folly/Executor.h>
#include <folly/OperationCancelled.h>
#include <folly/coro/AsyncScope.h>
#include <folly/coro/AsyncStack.h>
#include <folly/coro/Baton.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Collect.h>
#include <folly/coro/GtestHelpers.h>
#include <folly/coro/Sleep.h>
#include <folly/coro/Task.h>
#include <folly/coro/detail/CurrentAsyncFrame.h>
#include <folly/debugging/symbolizer/StackTrace.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/lang/Hint.h>
#include <folly/portability/GTest.h>
#include <folly/tracing/AsyncStack.h>

#if FOLLY_HAS_COROUTINES && FOLLY_HAS_ASYNC_STACK_METADATA

namespace {

using namespace folly;
using namespace folly::coro;

// Shared fixtures for the tests below.
//
// `co_withMetadata(value, task)` splices two frames above `task`: a *wrapper*
// coroutine, and above that a *marker* frame holding `value`. The wrapper is an
// ordinary frame that stack readers must show; the marker is an implementation
// detail they must hide, reporting `value` on `task`'s own entry instead.

constexpr size_t kMaxStackDepth = 100;

// The two ways production code reads an async stack. Both must honour the same
// wrapper/marker contract, so the reader is a test parameter rather than
// something each test picks.
//
// `AwaitableStackReader` is the in-process API. It walks `AsyncStackFrame`
// parents and nothing else, so it never leaves the async stack.
struct AwaitableStackReader {
  static constexpr std::string_view kName = "Awaitable";

  static movable_task<std::vector<AsyncStackTraceEntry>> readWithMetadata() {
    co_return co_await co_current_async_stack_trace_with_metadata;
  }

  static movable_task<std::vector<std::uintptr_t>> readAddresses() {
    co_return co_await co_current_async_stack_trace;
  }
};

// `getAsyncStackTraceSafe*()` report how many entries they wrote, returning 0
// when no async operation is in progress; they have no negative error sentinel.
// Narrowing in one place fails the test rather than wrapping to a huge count if
// that ever stops holding.
size_t writtenEntryCount(ssize_t size) {
  EXPECT_GE(size, 0);
  return size < 0 ? 0 : static_cast<size_t>(size);
}

// `SignalSafeStackReader` is what a profiler or signal handler uses. It writes
// into caller-provided arrays instead of allocating, and it additionally walks
// the native stack, hopping between native and async segments.
struct SignalSafeStackReader {
  static constexpr std::string_view kName = "SignalSafe";

  static movable_task<std::vector<AsyncStackTraceEntry>> readWithMetadata() {
    std::array<std::uintptr_t, kMaxStackDepth> addresses{};
    std::array<AsyncStackMetadata, kMaxStackDepth> metadata{};
    const auto size = writtenEntryCount(
        symbolizer::getAsyncStackTraceSafeWithMetadata(
            addresses.data(), metadata.data(), addresses.size()));

    std::vector<AsyncStackTraceEntry> trace;
    trace.reserve(size);
    for (size_t i = 0; i < size; ++i) {
      trace.emplace_back(addresses[i], metadata[i]);
    }
    co_return trace;
  }

  static movable_task<std::vector<std::uintptr_t>> readAddresses() {
    std::array<std::uintptr_t, kMaxStackDepth> addresses{};
    const auto size = writtenEntryCount(
        symbolizer::getAsyncStackTraceSafe(addresses.data(), addresses.size()));
    co_return std::vector<std::uintptr_t>(
        addresses.begin(), addresses.begin() + size);
  }
};

// Test parameter: which reader to read with, and what metadata value to
// attach.
//
// Zero is a *present* metadata value rather than an absent one --
// `AsyncStackMetadata` carries a separate presence flag precisely so that zero
// round-trips -- so it is one of the values every reader test runs with, not a
// special case with a test of its own.
template <typename ReaderT, std::uintptr_t kMetadataV>
struct ReaderCase {
  using Reader = ReaderT;
  static constexpr std::uintptr_t kMetadata = kMetadataV;
};

// Named rather than written inline at `TYPED_TEST_SUITE`: the preprocessor
// would split this list on its commas and pass the pieces as separate macro
// arguments.
using MetadataReaderCases = testing::Types<
    ReaderCase<AwaitableStackReader, 0>,
    ReaderCase<AwaitableStackReader, 111>,
    ReaderCase<SignalSafeStackReader, 0>,
    ReaderCase<SignalSafeStackReader, 111>>;

struct ReaderCaseName {
  template <typename Case>
  static std::string GetName(int) {
    return to<std::string>(Case::Reader::kName, "Metadata", Case::kMetadata);
  }
};

template <typename Case>
class WithMetadataReaderTest : public testing::Test {};

TYPED_TEST_SUITE(WithMetadataReaderTest, MetadataReaderCases, ReaderCaseName);

// The value of the innermost annotated frame, or `std::nullopt` when the
// current task is not running under any `co_withMetadata()` at all.
template <typename Reader>
movable_task<AsyncStackMetadata> readInnermostMetadata() {
  for (const auto& entry : co_await Reader::readWithMetadata()) {
    if (entry.metadata.has_value()) {
      co_return entry.metadata;
    }
  }
  co_return std::nullopt;
}

// One entry of an async stack trace, as a value gtest can compare and print.
//
// A reader reports a frame as its return address plus the metadata attached to
// it. The address names the code that frame will resume into -- its *caller*
// -- while the metadata belongs to the frame itself. So a task under
// `co_withMetadata(v, ...)` shows up as "an address inside the wrapper,
// carrying v", which is exactly the contract: wrapper visible, marker
// invisible, value on the child's entry.
struct TraceEntry {
  std::uintptr_t address{};
  AsyncStackMetadata metadata{};

  bool operator==(const TraceEntry&) const = default;
};

std::ostream& operator<<(std::ostream& out, const TraceEntry& entry) {
  out << "{address=0x" << std::hex << entry.address << std::dec;
  if (entry.metadata) {
    out << ", metadata=" << *entry.metadata;
  }
  return out << "}";
}

// The entry a reader will report for `frame`. Every coroutine taking part in a
// test calls this on its own frame, so a test states what it expects in terms
// of the frames it built rather than symbol names it has to resolve.
TraceEntry expectedEntry(
    const AsyncStackFrame& frame, AsyncStackMetadata metadata = std::nullopt) {
  return {reinterpret_cast<std::uintptr_t>(frame.getReturnAddress()), metadata};
}

// Expected entries, innermost frame first -- the order a reader reports them.
using ExpectedTrace = std::vector<TraceEntry>;

// Records the two entries a reader will report for one level of a chain of
// `co_withMetadata()` calls: the current coroutine's frame, carrying
// `metadata`, and above it the wrapper frame, carrying none.
//
// A chain runs outermost level first, so each level *prepends* its pair. Once
// the innermost level has run, `expected` is in the order a reader reports it.
void prependChainLevel(
    ExpectedTrace& expected,
    const AsyncStackFrame& ownFrame,
    AsyncStackMetadata metadata) {
  ASSERT_NE(ownFrame.getParentFrame(), nullptr);
  expected.insert(
      expected.begin(),
      {expectedEntry(ownFrame, metadata),
       expectedEntry(*ownFrame.getParentFrame())});
}

// `CPUThreadPoolExecutor` has cacheline-aligned members, but a coroutine frame
// only guarantees default alignment, so an executor cannot be a local variable
// in a `CO_TEST` body -- it has to live on the heap. One worker keeps the
// tests deterministic: a task queued behind the current one is guaranteed to
// run only after the current one suspends.
std::unique_ptr<CPUThreadPoolExecutor> makeSingleThreadExecutor() {
  return std::make_unique<CPUThreadPoolExecutor>(1);
}

// Returns once `executor` has run a callback queued now. Every caller uses a
// single-worker executor, so the callback runs only after the task currently
// running on `executor` suspends -- which is how a test waits for "the other
// task is now definitely suspended".
movable_task<> waitForExecutorTurn(Executor& executor) {
  coro::Baton callbackRan;
  executor.add([&callbackRan] { callbackRan.post(); });
  co_await callbackRan;
}

// Selects, in trace order, the entries whose address the test recorded.
//
// A test cannot predict a whole trace: the readers contribute frames of their
// own, the signal-safe reader interleaves native frames, and the test
// coroutine itself runs underneath gtest. So a test records only the frames it
// created, and asserts those appear as an ordered subsequence of the trace.
//
// Selection here is by address alone; what makes the subsequence *ordered* is
// that matches come back in the order the trace visited them, so the caller's
// `EXPECT_EQ` fails when the trace reached them in a different order than
// `expected` lists. A caller comparing unordered would give that up.
//
// Entries that are not expected still have to obey the contract, so this also
// fails if the marker cookie surfaced, if an address is null, or if metadata
// turned up on a frame the test never attached any to.
//
// Usage: each coroutine in the chain records `expectedEntry(ownFrame, value)`,
// innermost first, then the test asserts
// `EXPECT_EQ(filterExpected(trace, expected), expected)`.
ExpectedTrace filterExpected(
    const std::vector<AsyncStackTraceEntry>& trace,
    const ExpectedTrace& expected) {
  ExpectedTrace filtered;
  for (const auto& traceEntry : trace) {
    const TraceEntry entry{traceEntry.address, traceEntry.metadata};
    EXPECT_NE(entry.address, 0u);
    EXPECT_NE(entry.address, folly_async_stack_metadata_frame_cookie);

    const auto isExpectedAddress = std::ranges::any_of(
        expected, [&](const auto& e) { return e.address == entry.address; });
    if (isExpectedAddress) {
      filtered.push_back(entry);
    } else {
      EXPECT_FALSE(entry.metadata) << "unexpected metadata on " << entry;
    }
  }
  return filtered;
}

struct CurrentScope {
  bool hasWrapper;
  bool hasMarker;
  AsyncStackMetadata metadata;
};

movable_task<CurrentScope> inspectCurrentScope(
    const AsyncStackFrame& expectedParent) {
  // `co_withMetadata()` builds `child -> wrapper -> marker -> parent`. The
  // marker labels the child's saved return address, which resumes the wrapper.
  auto& childFrame = co_await coro::detail::co_current_async_stack_frame;
  const auto& wrapperFrame = *childFrame.getParentFrame();
  const auto& metadataFrame = *wrapperFrame.getParentFrame();
  // `hasWrapper` means the child reaches its expected parent through one extra
  // frame.
  co_return CurrentScope{
      .hasWrapper = &wrapperFrame != &expectedParent &&
          metadataFrame.getParentFrame() == &expectedParent,
      .hasMarker = folly::detail::isAsyncStackMetadataFrame(metadataFrame),
      .metadata = folly::detail::getAsyncStackTraceEntryMetadata(childFrame)};
}

CO_TEST(WithMetadata, ZeroMetadataAddsMarker) {
  auto& parentFrame = co_await coro::detail::co_current_async_stack_frame;
  const auto scope =
      co_await co_withMetadata(0, inspectCurrentScope(parentFrame));
  EXPECT_TRUE(scope.hasWrapper);
  EXPECT_TRUE(scope.hasMarker);
  EXPECT_EQ(scope.metadata, 0);
}

template <typename SemiAwaitable>
using WithMetadataResult =
    decltype(co_withMetadata(std::uintptr_t{}, FOLLY_DECLVAL(SemiAwaitable)));

static_assert(
    std::is_same_v<WithMetadataResult<movable_task<int>>, movable_task<int>>);
static_assert(std::is_same_v<
              WithMetadataResult<movable_task_with_executor<int>>,
              movable_task<int>>);
static_assert(
    std::is_same_v<WithMetadataResult<movable_task<int&>>, movable_task<int&>>);

CO_TEST(WithMetadata, PreservesTaskWrapperProperties) {
  { // `now_task` remains immediately awaitable.
    static_assert(
        std::is_same_v<WithMetadataResult<now_task<int>>, now_task<int>>);
    static_assert(
        std::is_same_v<
            WithMetadataResult<now_task_with_executor<int>>,
            now_task<int>>);

    auto& parentFrame = co_await coro::detail::co_current_async_stack_frame;
    const auto scope = co_await co_withMetadata(
        17, to_now_task(inspectCurrentScope(parentFrame)));
    EXPECT_EQ(scope.metadata, AsyncStackMetadata{17});
  }
  { // `value_task` retains its safe-alias level.
    static_assert(
        std::is_same_v<WithMetadataResult<value_task<int>>, value_task<int>>);
    static_assert(
        std::is_same_v<
            WithMetadataResult<
                safe_task_with_executor<safe_alias::maybe_value, int>>,
            value_task<int>>);

    auto readMetadata = []() -> value_task<AsyncStackMetadata> {
      auto& frame = co_await coro::detail::co_current_async_stack_frame;
      co_return folly::detail::getAsyncStackTraceEntryMetadata(frame);
    };
    const auto metadata = co_await co_withMetadata(29, readMetadata());
    EXPECT_EQ(metadata, AsyncStackMetadata{29});
  }
}

CO_TEST(WithMetadata, MoveOnlyResult) {
  auto child = []() -> movable_task<std::unique_ptr<int>> {
    co_return std::make_unique<int>(42);
  };

  auto value = co_await co_withMetadata(111, child());
  EXPECT_EQ(*value, 42);
}

CO_TEST(WithMetadata, ReferenceResult) {
  int value = 42;
  auto child = [&]() -> movable_task<int&> { co_return value; };

  auto&& result = co_await co_withMetadata(111, child());
  EXPECT_EQ(&result, &value);
}

CO_TEST(WithMetadata, PropagatesException) {
  auto child = []() -> movable_task<> {
    throw std::runtime_error("test failure");
    co_return;
  };

  CO_ASSERT_THROW(co_await co_withMetadata(111, child()), std::runtime_error);
}

// Cancelling a task suspended inside `co_withMetadata()` must reach the child:
// the wrapper forwards its cancellation token, so the child's sleep ends with
// `OperationCancelled` instead of running out.
CO_TEST(WithMetadata, CancellationReachesSuspendedChild) {
  using namespace std::chrono_literals;

  auto exec = makeSingleThreadExecutor();
  CancellableAsyncScope scope;
  coro::Baton childStarted;
  bool childCancelled = false;

  auto child = [&]() -> movable_task<> {
    childStarted.post();
    const auto slept = co_await co_awaitTry(sleep(10s));
    childCancelled = slept.hasException<OperationCancelled>();
  };

  scope.add(co_withExecutor(exec.get(), co_withMetadata(111, child())));
  co_await childStarted;
  // Ensure the child is suspended before cancellation.
  co_await waitForExecutorTurn(*exec);

  co_await scope.cancelAndJoinAsync();
  EXPECT_TRUE(childCancelled);
}

struct CapturedScope {
  TraceEntry ownEntry;
  std::vector<std::uintptr_t> addresses;
  std::vector<AsyncStackTraceEntry> trace;
};

// Runs as the child of a `co_withMetadata()` wrapper and reports what both
// capture APIs saw, alongside the entry this child expects to find for itself.
template <typename Case>
movable_task<CapturedScope> captureCurrentScope() {
  auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
  auto addresses = co_await Case::Reader::readAddresses();
  auto trace = co_await Case::Reader::readWithMetadata();
  co_return CapturedScope{
      expectedEntry(ownFrame, Case::kMetadata),
      std::move(addresses),
      std::move(trace)};
}

// The wrapper is an ordinary frame: it shows up exactly once, in the
// address-only capture as well as the metadata-aware one. The marker that holds
// the value never shows up at all -- the value rides on the child's own entry
// instead, which is the address-only capture's entry for the same frame.
CO_TYPED_TEST(WithMetadataReaderTest, WrapperIsVisibleAndMarkerIsNot) {
  const auto captured = co_await co_withMetadata(
      TypeParam::kMetadata, captureCurrentScope<TypeParam>());

  EXPECT_EQ(
      std::ranges::count(captured.addresses, captured.ownEntry.address), 1);
  EXPECT_EQ(
      std::ranges::count(
          captured.addresses, folly_async_stack_metadata_frame_cookie),
      0);

  const ExpectedTrace expected{captured.ownEntry};
  EXPECT_EQ(filterExpected(captured.trace, expected), expected);
}

// Two `co_withMetadata()` calls back to back put their wrappers next to each
// other. Both wrappers are the same coroutine, so the two entries can even
// share an address; the readers must still report the inner value and then the
// outer one.
CO_TYPED_TEST(WithMetadataReaderTest, DirectlyNestedValuesAreBothReported) {
  ExpectedTrace expected;
  auto child = [&]() -> movable_task<std::vector<AsyncStackTraceEntry>> {
    auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
    expected = {
        expectedEntry(ownFrame, 222),
        // The inner wrapper is itself the outer wrapper's child, so the entry
        // for its frame is the one that carries the outer value.
        expectedEntry(*ownFrame.getParentFrame(), TypeParam::kMetadata)};
    co_return co_await TypeParam::Reader::readWithMetadata();
  };

  const auto trace = co_await co_withMetadata(
      TypeParam::kMetadata, co_withMetadata(222, child()));

  EXPECT_EQ(filterExpected(trace, expected), expected);
}

// Three levels of `co_withMetadata()`. Each level awaits the next on the
// executor it is handed, or directly when handed null. `co_withExecutor()`
// always goes through the executor's queue and resumes under a new async-stack
// root, even when handed the executor the caller is already on.
template <typename Case>
struct NestedChain {
  using Reader = typename Case::Reader;
  using Executors = std::array<Executor*, 3>;

  struct Capture {
    std::vector<std::uintptr_t> addresses;
    std::vector<AsyncStackTraceEntry> trace;
  };

  // leaf -> wrapper [333] -> middle -> wrapper [222] -> outer ->
  // wrapper [kMetadata].
  static movable_task<Capture> leaf(ExpectedTrace& expected) {
    auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
    prependChainLevel(expected, ownFrame, 333);
    Capture capture;
    capture.addresses = co_await Reader::readAddresses();
    capture.trace = co_await Reader::readWithMetadata();
    co_return capture;
  }

  static movable_task<Capture> middle(
      Executors execs, ExpectedTrace& expected) {
    auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
    prependChainLevel(expected, ownFrame, 222);
    auto next = co_withMetadata(333, leaf(expected));
    if (execs[2] == nullptr) {
      co_return co_await std::move(next);
    }
    co_return co_await co_withExecutor(execs[2], std::move(next));
  }

  static movable_task<Capture> outer(Executors execs, ExpectedTrace& expected) {
    auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
    prependChainLevel(expected, ownFrame, Case::kMetadata);
    auto next = co_withMetadata(222, middle(execs, expected));
    if (execs[1] == nullptr) {
      co_return co_await std::move(next);
    }
    co_return co_await co_withExecutor(execs[1], std::move(next));
  }

  static movable_task<Capture> run(Executors execs, ExpectedTrace& expected) {
    auto next = co_withMetadata(Case::kMetadata, outer(execs, expected));
    if (execs[0] == nullptr) {
      co_return co_await std::move(next);
    }
    co_return co_await co_withExecutor(execs[0], std::move(next));
  }
};

// Both readings of a chain have to agree. The metadata-aware trace reports
// every level's wrapper along with its value; the address-only trace reports
// exactly the same frames, just without the values -- so an address-only
// reader, which is what a plain stack dump uses, still sees the whole chain.
template <typename Capture>
void expectChainReported(
    const Capture& captured, const ExpectedTrace& expected) {
  EXPECT_EQ(filterExpected(captured.trace, expected), expected);

  ExpectedTrace expectedAddresses;
  expectedAddresses.reserve(expected.size());
  for (const auto& entry : expected) {
    expectedAddresses.push_back({entry.address, std::nullopt});
  }
  std::vector<AsyncStackTraceEntry> addressOnlyTrace;
  addressOnlyTrace.reserve(captured.addresses.size());
  for (const auto address : captured.addresses) {
    addressOnlyTrace.emplace_back(address, std::nullopt);
  }
  EXPECT_EQ(
      filterExpected(addressOnlyTrace, expectedAddresses), expectedAddresses);
}

// Three nested scopes awaited directly: the baseline shape, one async-stack
// root with no executor hop to complicate the chain.
CO_TYPED_TEST(WithMetadataReaderTest, NestedMetadataWithoutExecutorHops) {
  ExpectedTrace expected;

  const auto captured = co_await NestedChain<TypeParam>::run(
      {nullptr, nullptr, nullptr}, expected);

  expectChainReported(captured, expected);
}

// The same chain with a hop at every level. Each level resumes under a new
// async-stack root on a different thread, so a reader that stopped at a root
// would report a shorter trace here but still pass the direct case above.
CO_TYPED_TEST(WithMetadataReaderTest, NestedMetadataAcrossThreeExecutors) {
  auto exec1 = makeSingleThreadExecutor();
  auto exec2 = makeSingleThreadExecutor();
  auto exec3 = makeSingleThreadExecutor();
  ExpectedTrace expected;

  const auto captured = co_await NestedChain<TypeParam>::run(
      {exec1.get(), exec2.get(), exec3.get()}, expected);

  expectChainReported(captured, expected);
}

// Two `collectAll()` branches of the same annotated parent, each inside its own
// scope. Each branch captures only after the other has entered its scope, and
// leaves its scope only after the other has captured, so both captures happen
// while both scopes are alive. Each branch must see its own value above the
// parent's and never the other's: `filterExpected()` fails on any annotated
// entry the branch did not record, or on an extra one at a recorded address.
CO_TYPED_TEST(WithMetadataReaderTest, SiblingBranchesStayIsolated) {
  struct Branch {
    coro::Baton started;
    coro::Baton captured;
    ExpectedTrace expected;
    std::vector<AsyncStackTraceEntry> trace;
  };

  struct SiblingBranches {
    using Reader = typename TypeParam::Reader;

    // branch -> wrapper [value] -> `collectAll()` -> parent ->
    // wrapper [kMetadata].
    static movable_task<> branch(
        std::uintptr_t value, Branch& self, Branch& other) {
      auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
      prependChainLevel(self.expected, ownFrame, value);
      self.started.post();
      co_await other.started;
      self.trace = co_await Reader::readWithMetadata();
      self.captured.post();
      co_await other.captured;
    }

    static movable_task<> parent(Branch& second, Branch& third) {
      auto& ownFrame = co_await coro::detail::co_current_async_stack_frame;
      prependChainLevel(second.expected, ownFrame, TypeParam::kMetadata);
      prependChainLevel(third.expected, ownFrame, TypeParam::kMetadata);
      co_await collectAll(
          co_withMetadata(222, branch(222, second, third)),
          co_withMetadata(333, branch(333, third, second)));
    }
  };

  Branch second;
  Branch third;
  co_await co_withMetadata(
      TypeParam::kMetadata, SiblingBranches::parent(second, third));

  EXPECT_EQ(filterExpected(second.trace, second.expected), second.expected);
  EXPECT_EQ(filterExpected(third.trace, third.expected), third.expected);
}

// The whole value range survives the round trip through the marker, up to and
// including the largest representable value -- nothing steals a bit for itself.
//
// This is the one test that ignores `TypeParam::kMetadata` and fixes its own
// value: the property under test *is* a particular value, so parameterizing it
// away would remove the test. The suite still runs it once per reader case, so
// each reader checks it twice.
CO_TYPED_TEST(WithMetadataReaderTest, LargestValueRoundTrips) {
  constexpr auto kMax =
      std::numeric_limits<AsyncStackMetadata::value_type>::max();
  auto child = [kMax]() -> movable_task<> {
    EXPECT_EQ(
        co_await readInnermostMetadata<typename TypeParam::Reader>(), kMax);
  };

  co_await co_withMetadata(kMax, child());
}

// A nested `co_withMetadata()` must shadow the enclosing one only while it is
// running. Both tests observe the outer value, then the inner one, then the
// outer one again -- the second differing only in how the inner scope ends.
//
// The last read starts at `outer`, which never links to the inner frames, so
// it passes even if the inner scope kept its marker. Such a wrapper would
// instead leave the stack root pointing at its destroyed marker once it
// returns, which the next `co_await` in `outer` would trip over.
CO_TYPED_TEST(WithMetadataReaderTest, RestoresOuterAfterInnerReturns) {
  std::array<AsyncStackMetadata, 3> observed;
  auto inner = [&]() -> movable_task<> {
    observed[1] = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };
  auto outer = [&]() -> movable_task<> {
    observed[0] = co_await readInnermostMetadata<typename TypeParam::Reader>();
    co_await co_withMetadata(222, inner());
    observed[2] = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };

  co_await co_withMetadata(TypeParam::kMetadata, outer());

  const std::array<AsyncStackMetadata, 3> expected{
      TypeParam::kMetadata, 222, TypeParam::kMetadata};
  EXPECT_EQ(observed, expected);
}

CO_TYPED_TEST(WithMetadataReaderTest, RestoresOuterAfterInnerThrows) {
  std::array<AsyncStackMetadata, 3> observed;
  auto inner = [&]() -> movable_task<> {
    observed[1] = co_await readInnermostMetadata<typename TypeParam::Reader>();
    throw std::runtime_error("test failure");
  };
  auto outer = [&]() -> movable_task<> {
    observed[0] = co_await readInnermostMetadata<typename TypeParam::Reader>();
    CO_ASSERT_THROW(co_await co_withMetadata(222, inner()), std::runtime_error);
    observed[2] = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };

  co_await co_withMetadata(TypeParam::kMetadata, outer());

  const std::array<AsyncStackMetadata, 3> expected{
      TypeParam::kMetadata, 222, TypeParam::kMetadata};
  EXPECT_EQ(observed, expected);
}

// Metadata is a property of the task, not of the thread it happens to be on, so
// suspending and resuming must not lose it.
CO_TYPED_TEST(WithMetadataReaderTest, SuspensionPreservesMetadata) {
  auto exec = makeSingleThreadExecutor();
  coro::Baton childStarted;
  coro::Baton resumeChild;
  std::array<AsyncStackMetadata, 2> observed;

  // child: read -> suspend -> resume -> read
  auto child = [&]() -> movable_task<> {
    observed[0] = co_await readInnermostMetadata<typename TypeParam::Reader>();
    childStarted.post();
    co_await resumeChild;
    observed[1] = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };
  auto resumeAfterSuspension = [&]() -> movable_task<> {
    co_await childStarted;
    co_await waitForExecutorTurn(*exec);
    resumeChild.post();
  };

  co_await collectAll(
      co_withExecutor(
          exec.get(), co_withMetadata(TypeParam::kMetadata, child())),
      resumeAfterSuspension());

  const std::array<AsyncStackMetadata, 2> expected{
      TypeParam::kMetadata, TypeParam::kMetadata};
  EXPECT_EQ(observed, expected);
}

// Two annotated tasks interleaved on one thread, so that the second is running
// while the first is suspended. Each must read its own value: the metadata
// follows the task, not whatever ran on the thread most recently.
CO_TYPED_TEST(WithMetadataReaderTest, OverlappingTasksKeepSeparateMetadata) {
  auto exec = makeSingleThreadExecutor();
  coro::Baton firstChildStarted;
  coro::Baton resumeFirstChild;
  coro::Baton firstMetadataExited;
  std::array<AsyncStackMetadata, 2> observed;

  // first:  metadata kMetadata -> wait ------------------> read -> finish
  // second:              metadata 222 -> wait for first ---------> read
  auto firstChild = [&]() -> movable_task<> {
    firstChildStarted.post();
    co_await resumeFirstChild;
    observed[0] = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };
  auto firstTask = [&]() -> movable_task<> {
    co_await co_withMetadata(TypeParam::kMetadata, firstChild());
    firstMetadataExited.post();
  };
  auto secondChild = [&]() -> movable_task<> {
    // Queue the first child's resume so this child suspends before it runs.
    exec->add([&resumeFirstChild] { resumeFirstChild.post(); });
    co_await firstMetadataExited;
    observed[1] = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };
  auto secondTask = [&]() -> movable_task<> {
    co_await firstChildStarted;
    co_await co_withMetadata(222, secondChild());
  };

  co_await collectAll(
      co_withExecutor(exec.get(), firstTask()),
      co_withExecutor(exec.get(), secondTask()));

  const std::array<AsyncStackMetadata, 2> expected{TypeParam::kMetadata, 222};
  EXPECT_EQ(observed, expected);
}

// `AsyncScope` starts its children on a fresh async stack, so a child does not
// inherit the launcher's metadata -- it sees only what it was given itself.
CO_TYPED_TEST(
    WithMetadataReaderTest, AsyncScopeChildKeepsOnlyExplicitMetadata) {
  auto exec = makeSingleThreadExecutor();
  AsyncScope scope;
  std::vector<AsyncStackMetadata> observed;

  auto child = [&]() -> movable_task<> {
    for (const auto& entry : co_await TypeParam::Reader::readWithMetadata()) {
      if (entry.metadata) {
        observed.emplace_back(entry.metadata);
      }
    }
  };
  auto launcher = [&]() -> movable_task<> {
    scope.add(co_withExecutor(exec.get(), co_withMetadata(222, child())));
    co_await scope.joinAsync();
  };

  co_await co_withMetadata(TypeParam::kMetadata, launcher());

  const std::vector<AsyncStackMetadata> expected{222};
  EXPECT_EQ(observed, expected);
}

// The `WithMetadataNativeStack` tests below cover only the signal-safe reader.
// They depend on two things the awaitable reader does not do: write into
// caller-provided arrays that can run out of room, and walk the native frames
// between async stacks. So they are not parameterized over the reader.

// A detached child outlives the scope that launched it. Its chain never
// included the launcher's frames (see
// `AsyncScopeChildKeepsOnlyExplicitMetadata` above). Reading it again after
// those frames are destroyed checks that it holds no pointer into them: one
// would fail the `nullopt` check or, under ASAN, report a use-after-free.
CO_TYPED_TEST(WithMetadataReaderTest, DetachedChildDropsLauncherMetadata) {
  auto exec = makeSingleThreadExecutor();
  AsyncScope scope;
  coro::Baton childStarted;
  coro::Baton resumeChild;
  // A nonempty initial value makes a missing child observation fail.
  AsyncStackMetadata observed = 999;

  // launcher: metadata -> start child -> child suspends -> exit
  // child:                      start -> wait --------> read nothing
  auto child = [&]() -> movable_task<> {
    childStarted.post();
    co_await resumeChild;
    observed = co_await readInnermostMetadata<typename TypeParam::Reader>();
  };
  auto launcher = [&]() -> movable_task<> {
    scope.add(co_withExecutor(exec.get(), child()));
    co_await childStarted;
    // Ensure the child is suspended before the launcher exits.
    co_await waitForExecutorTurn(*exec);
  };

  co_await co_withMetadata(TypeParam::kMetadata, launcher());

  resumeChild.post();
  co_await scope.joinAsync();

  EXPECT_EQ(observed, std::nullopt);
}

bool hasMetadata(const TraceEntry& entry) {
  return entry.metadata.has_value();
}

// A capture into output arrays pre-filled with canaries, so that a write past
// `limit` shows up as a clobbered canary.
struct TruncatedCapture {
  ssize_t size{};
  ExpectedTrace entries;
  bool wroteBeyondLimit{};
};

// Every capture in a test must go through this one function. The signal-safe
// reader walks native frames as well as async ones, so capturing from different
// call depths would yield traces that cannot be compared by index.
FOLLY_NOINLINE TruncatedCapture captureTruncated(size_t limit) {
  const auto kAddressCanary = folly_async_stack_metadata_frame_cookie;
  constexpr std::uintptr_t kMetadataCanary = 0x87654321;

  std::array<std::uintptr_t, kMaxStackDepth + 1> addresses{};
  std::array<AsyncStackMetadata, kMaxStackDepth + 1> metadata{};
  addresses.fill(kAddressCanary);
  metadata.fill(kMetadataCanary);

  TruncatedCapture capture;
  capture.size = symbolizer::getAsyncStackTraceSafeWithMetadata(
      addresses.data(), metadata.data(), limit);
  for (ssize_t i = 0; i < capture.size; ++i) {
    capture.entries.emplace_back(addresses[i], metadata[i]);
  }
  capture.wroteBeyondLimit = addresses[limit] != kAddressCanary ||
      metadata[limit] != AsyncStackMetadata{kMetadataCanary};
  return capture;
}

// An annotated wrapper only fits in the output if its own slot does. Truncating
// one entry short of it must leave that slot untouched and report no metadata;
// allowing one more entry must produce the wrapper with its value. Neither
// capture may write past the limit it was given.
CO_TEST(WithMetadataNativeStack, TruncationAroundWrapper) {
  struct TruncationCapture {
    // checkBoundary -> captureThroughParent --[metadata 111]--> wrapper.
    static auto checkBoundary() -> movable_task<> {
      auto& childFrame = co_await coro::detail::co_current_async_stack_frame;
      CO_ASSERT_NE(childFrame.getParentFrame(), nullptr);
      const auto wrapper = expectedEntry(*childFrame.getParentFrame(), 111);

      const auto whole = captureTruncated(kMaxStackDepth);
      CO_ASSERT_GT(whole.size, 0);
      EXPECT_EQ(std::ranges::count_if(whole.entries, hasMetadata), 1);
      const auto wrapperIndex = static_cast<size_t>(
          std::ranges::find(whole.entries, wrapper) - whole.entries.begin());
      CO_ASSERT_LT(wrapperIndex, static_cast<size_t>(whole.size));

      const auto endingBeforeWrapper = captureTruncated(wrapperIndex);
      EXPECT_EQ(endingBeforeWrapper.size, wrapperIndex);
      EXPECT_FALSE(endingBeforeWrapper.wroteBeyondLimit);
      EXPECT_EQ(
          std::ranges::count_if(endingBeforeWrapper.entries, hasMetadata), 0);

      const auto endingAtWrapper = captureTruncated(wrapperIndex + 1);
      CO_ASSERT_EQ(endingAtWrapper.size, wrapperIndex + 1);
      EXPECT_FALSE(endingAtWrapper.wroteBeyondLimit);
      EXPECT_EQ(endingAtWrapper.entries.back(), wrapper);
    }

    static auto captureThroughParent() -> movable_task<> {
      co_return co_await checkBoundary();
    }
  };

  co_await co_withMetadata(111, TruncationCapture::captureThroughParent());
}

// A `blockingWait()` in the middle of the chain puts native frames between two
// async stacks, on top of two executor hops. The reader must splice the two
// async segments around them and still report each wrapper's value against the
// right coroutine.
//
// The native frames are predictable too: a walker reports a frame by the return
// address stored in it, so a callee reading
// `FOLLY_ASYNC_STACK_RETURN_ADDRESS()` sees exactly the entry the walker will
// report for its caller. That is `expectedEntry()`'s trick applied to a native
// frame, which is why this test needs no symbolization either.
CO_TEST(WithMetadataNativeStack, MetadataSurvivesExecutorsAndNativeFrame) {
  auto exec1 = makeSingleThreadExecutor();
  auto exec2 = makeSingleThreadExecutor();
  ExpectedTrace expected;

  struct MixedStackTrace {
    using Capture = std::vector<AsyncStackTraceEntry>;

    static movable_task<Capture> capture(ExpectedTrace& expected) {
      auto& frame = co_await coro::detail::co_current_async_stack_frame;
      prependChainLevel(expected, frame, 444);
      co_return co_await SignalSafeStackReader::readWithMetadata();
    }

    static movable_task<Capture> innerCoroutine(ExpectedTrace& expected) {
      auto& frame = co_await coro::detail::co_current_async_stack_frame;
      // Only this frame. The wrapper above it is rooted inside
      // `blockingWait()`, whose return address the test has no way to predict.
      expected.insert(expected.begin(), expectedEntry(frame, 333));
      co_return co_await co_withMetadata(444, capture(expected));
    }

    // Splitting the `blockingWait()` call into its own frame is what makes the
    // bridge's own entry readable: this callee sees the address the bridge will
    // resume at.
    FOLLY_NOINLINE static Capture runBlocking(
        Executor* exec2, ExpectedTrace& expected) {
      expected.insert(
          expected.begin(),
          TraceEntry{
              reinterpret_cast<std::uintptr_t>(
                  FOLLY_ASYNC_STACK_RETURN_ADDRESS()),
              std::nullopt});
      return blockingWait(co_withExecutor(
          exec2, co_withMetadata(333, innerCoroutine(expected))));
    }

    FOLLY_NOINLINE static Capture nativeBridge(
        Executor* exec2, ExpectedTrace& expected) {
      expected.insert(
          expected.begin(),
          TraceEntry{
              reinterpret_cast<std::uintptr_t>(
                  FOLLY_ASYNC_STACK_RETURN_ADDRESS()),
              std::nullopt});
      auto entries = runBlocking(exec2, expected);
      // Keep this frame on the native stack.
      compiler_must_not_elide(0);
      return entries;
    }

    static movable_task<Capture> outerCoroutine(
        Executor* exec2, ExpectedTrace& expected) {
      auto& frame = co_await coro::detail::co_current_async_stack_frame;
      prependChainLevel(expected, frame, 222);
      co_return nativeBridge(exec2, expected);
    }

    static movable_task<Capture> entryCoroutine(
        Executor* exec2, ExpectedTrace& expected) {
      auto& frame = co_await coro::detail::co_current_async_stack_frame;
      prependChainLevel(expected, frame, 111);
      co_return co_await co_withMetadata(222, outerCoroutine(exec2, expected));
    }
  };

  const auto trace = co_await co_withExecutor(
      exec1.get(),
      co_withMetadata(
          111, MixedStackTrace::entryCoroutine(exec2.get(), expected)));

  EXPECT_EQ(filterExpected(trace, expected), expected);
}

} // namespace

#endif // FOLLY_HAS_COROUTINES && FOLLY_HAS_ASYNC_STACK_METADATA
