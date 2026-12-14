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
#include <cstdint>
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
#include <folly/coro/AsyncStack.h>
#include <folly/coro/GtestHelpers.h>
#include <folly/coro/Task.h>
#include <folly/coro/detail/CurrentAsyncFrame.h>
#include <folly/debugging/symbolizer/StackTrace.h>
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

  static Task<std::vector<AsyncStackTraceEntry>> readWithMetadata() {
    co_return co_await co_current_async_stack_trace_with_metadata;
  }

  static Task<std::vector<std::uintptr_t>> readAddresses() {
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

  static Task<std::vector<AsyncStackTraceEntry>> readWithMetadata() {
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

  static Task<std::vector<std::uintptr_t>> readAddresses() {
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

Task<CurrentScope> inspectCurrentScope(const AsyncStackFrame& expectedParent) {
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

static_assert(std::is_same_v<WithMetadataResult<Task<int>>, Task<int>>);
static_assert(
    std::is_same_v<WithMetadataResult<TaskWithExecutor<int>>, Task<int>>);
static_assert(std::is_same_v<WithMetadataResult<Task<int&>>, Task<int&>>);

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
  auto child = []() -> Task<std::unique_ptr<int>> {
    co_return std::make_unique<int>(42);
  };

  auto value = co_await co_withMetadata(111, child());
  EXPECT_EQ(*value, 42);
}

CO_TEST(WithMetadata, ReferenceResult) {
  int value = 42;
  auto child = [&]() -> Task<int&> { co_return value; };

  auto&& result = co_await co_withMetadata(111, child());
  EXPECT_EQ(&result, &value);
}

CO_TEST(WithMetadata, PropagatesException) {
  auto child = []() -> Task<> {
    throw std::runtime_error("test failure");
    co_return;
  };

  CO_ASSERT_THROW(co_await co_withMetadata(111, child()), std::runtime_error);
}

struct CapturedScope {
  TraceEntry ownEntry;
  std::vector<std::uintptr_t> addresses;
  std::vector<AsyncStackTraceEntry> trace;
};

// Runs as the child of a `co_withMetadata()` wrapper and reports what both
// capture APIs saw, alongside the entry this child expects to find for itself.
template <typename Case>
Task<CapturedScope> captureCurrentScope() {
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

} // namespace

#endif // FOLLY_HAS_COROUTINES && FOLLY_HAS_ASYNC_STACK_METADATA
