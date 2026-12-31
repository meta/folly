# Recommended static analysis for `result`

The [`result` contract](result.md#a-summary-of-results-contract) assumes your
project uses static analysis to catch common mistakes before they ship.

Treat the compiler warnings below as errors. Plain warnings are easy to miss.
Use `-Werror` or promote each warning separately, as in `-Werror=dangling` on
Clang.

## Clang flags

- `-Wdangling` helps catch pointers and references that outlive a `result`. If
  `resFn()` returns a `result<int>` by value, Clang can still
  [miss the dangling reference](result.md#known-issue-or_unwindrvalue-and-dangling-references)
  in `auto&& ref = co_await or_unwind(resFn());`.
- `-Wunused-value` warns when you discard a `result` and risk losing an error.

## GCC flags

- `-Wunused-result` warns when you discard a `result` and risk losing an error.

## `clang-tidy` checks

Enable these checks under `Checks` in `.clang-tidy`. At Meta,
[folly's checks](../../llvm/clang/tidy/README.md) are deployed with `fbtidy`.

- `bugprone-use-after-move` helps catch a second move from a `result<V&&>`.
  Moving out its reference twice dereferences a null pointer.
- [`folly-coro-task-of-result`](../../llvm/clang/tidy/folly-coro-task-of-result.md)
  warns when a task returns a `result` or `Try`. `co_await` can throw or return
  a wrapper holding an error. Change `now_task<result<int>>` to `now_task<int>`.

## Linters to _disable_

### False positives on `result` and `now_task` coroutines

A `result` coroutine finishes before the call returns. You must await a
`folly::coro::now_task` in the full-expression that creates it. Both finish
before temporary arguments and temporary lambda closures are destroyed.

- Disable `cppcoreguidelines-avoid-reference-coroutine-parameters`. It flags
  reference parameters regardless of lifetime.
- If you use `result` coroutines heavily, consider disabling
  `cppcoreguidelines-avoid-capturing-lambda-coroutines`. Keep it where
  coroutines can outlive their closures.
