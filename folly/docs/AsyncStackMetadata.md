# Scoped async-stack metadata

A native stack shows only calls active on the current thread. After a coroutine
suspends and later resumes, that stack no longer shows the coroutine callers
that started the work. Folly's async stack records this logical caller chain so
crash handlers and profilers can reconstruct it. Stack addresses identify code,
but not which request or tenant a coroutine represents.

`folly::coro::co_withMetadata(value, task)` adds a wrapper entry to the task's
logical caller chain. Metadata-aware readers report the `std::uintptr_t` value
beside that entry.

## Annotate a task

Wrap a `folly::coro::movable_task<T>` as you await it:

```cpp
#include <folly/coro/WithMetadata.h>

co_await folly::coro::co_withMetadata(value, task());
```

Folly copies `value` without interpreting it or keeping any object it identifies
alive. If the value encodes a pointer or handle, keep its target alive until
every consumer has decoded the sample. Zero is valid metadata.

The wrapper is transparent to values, references, exceptions, and cancellation.

## What the scope adds

Folly represents logical coroutine callers as a linked chain of async-stack
entries. `co_withMetadata()` adds a visible wrapper between the wrapped task and
its caller, plus an internal marker that carries the value:

```text
inner -> co_withMetadata wrapper -> marker(M1) -> outer caller
```

Readers omit the marker and attach its value to the wrapper entry. A trace runs
from the currently executing code toward its callers:

| Returned entries, from current code toward its callers | Metadata                                  |
| ------------------------------------------------------ | ----------------------------------------- |
| Code inside `inner()` and tasks it awaits              | Empty unless a nested scope adds metadata |
| `co_withMetadata(M1, inner())` wrapper                 | `M1`                                      |
| Outer callers                                          | Empty unless an outer scope adds metadata |

The value applies to the wrapped task and anything it awaits, but appears only
on the wrapper entry. A nested scope adds another wrapper, so a reader sees the
nearer value before the outer one:

```text
child -> inner wrapper [M2] -> outer wrapper [M1] -> outer caller
```

## Metadata scope behavior

The metadata exists for the wrapper's lifetime. Its scope follows Folly's
logical async caller chain, not a thread:

- Plain function calls add native frames without metadata; the surrounding scope
  remains farther up the trace. Directly awaited coroutines keep their caller's
  chain.
- `Collect.h`'s `collectAll`, `collectAllTry`, and `collectAny` families keep
  the collecting coroutine and its surrounding metadata in each child's caller
  chain.
- Suspending or resuming on another executor does not break the logical chain.
- `AsyncScope::add()` starts a detached chain because its child may outlive the
  caller. It does not inherit the caller's metadata; wrap the task passed to
  `add()` when the child needs a value.

## Read metadata inside a coroutine

`<folly/coro/AsyncStack.h>` provides a metadata-aware capture:

```cpp
auto trace = co_await
    folly::coro::co_current_async_stack_trace_with_metadata;

for (const auto& entry : trace) {
  if (entry.metadata) {
    use(entry.address, *entry.metadata);
  }
}
```

The result is a `std::vector<folly::coro::AsyncStackTraceEntry>` ordered from
the current code toward its callers. Each entry contains an address and
`AsyncStackMetadata`. This optional-like type holds a `std::uintptr_t`; an empty
value means no metadata, while zero is present metadata. The current instruction
is first and has no metadata. The capture currently returns at most 100 entries.

The first present value belongs to the nearest annotated scope. Keep every
present value when outer scopes also matter.

This awaitable reads its own active stack. A cross-thread or out-of-process
reader may walk a chain only while no thread can resume, unlink, or destroy its
frames.

## Read metadata from synchronous code

The signal-safe reader writes addresses and metadata to parallel arrays:

```cpp
#include <folly/debugging/symbolizer/StackTrace.h>
#include <folly/tracing/AsyncStack.h>

constexpr std::size_t kCapacity = 100;
std::uintptr_t addresses[kCapacity];
folly::AsyncStackMetadata metadata[kCapacity];

const auto count = folly::symbolizer::getAsyncStackTraceSafeWithMetadata(
    addresses, metadata, kCapacity);
```

The trace can contain native and async entries. Native entries have no metadata;
a scope's value appears on its wrapper in the async caller chain.

`getAsyncStackTraceSafeWithMetadata()` may walk the current thread directly. A
signal handler may also walk the thread it interrupted because that thread stays
paused. Before a cross-thread or out-of-process walk, stop any thread that could
resume, unlink, or destroy reachable frames.

## Keep metadata with its address

Readers return the prefix that fits, starting at the current code and moving
toward its callers. Each address and its metadata are written together. A
wrapper uses one output slot; its hidden marker uses none. Adding a scope can
therefore push an outer entry past the capture limit.

After capture, treat each address and its metadata as one record. Symbolization,
inline expansion, filtering, and other stack transformations must preserve that
association. If metadata distinguishes samples, include it in the aggregation
key before merging otherwise identical stacks.

Nested `co_withMetadata()` calls can return consecutive wrapper entries with the
same address and different metadata. Preserve both; deduplicating by address
would lose a scope.

## Platform and external readers

Folly produces metadata frames only on x86-64 and Arm64 targets.
`co_withMetadata()` is declared only when both `FOLLY_HAS_ASYNC_STACK_METADATA`
and `FOLLY_HAS_COROUTINES` are true. Portable producer code must guard calls
with both macros.

Reader APIs remain available on targets that cannot produce metadata. The
coroutine reader still requires `FOLLY_HAS_COROUTINES`; both readers return
addresses with empty metadata.

An external ELF reader recognizes metadata markers by the value stored in
`folly_async_stack_metadata_frame_cookie`. Search `.dynsym` and `.symtab` in
every loaded ELF for a definition; it may live in a shared library. Read the
stored value, not the symbol's address. If no loaded ELF defines it, use the
permanent fallback `0xDEADBEEFDEADBEEF`.

That value is fixed for this marker format; a different format must use a new
cookie. The cookie identifies marker frames but does not define where their
payload is stored. An out-of-process payload reader needs a separate, versioned
memory-layout contract.
