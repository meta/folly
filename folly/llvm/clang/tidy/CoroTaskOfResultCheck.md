# `CoroTaskOfResultCheck` implementation

See [`folly-coro-task-of-result`](folly-coro-task-of-result.md) for why the
check warns and how to fix the code. The check offers no fix-it.

## Which declarations warn?

The check examines aliases and explicit return types of functions and lambdas,
including trailing return types. It checks templates before substitution.

The check matches a task in [`TaskTypes`](#tasktypes) if its immediate value
type is in [`ValueOrErrorTypes`](#valueorerrortypes). For example,
`now_task<result<int>>` matches but `now_task<std::tuple<result<int>>>` doesn't.
The check skips wrappers whose first type argument is an rvalue reference, such
as `result<int&&>`.

```cpp
using RTask = now_task<result<int>>; // warning
RTask f(); // already warned at `RTask`
// `value_task<T>` is an alias for `safe_task<safe_alias::maybe_value, T>`.
value_task<result<int>> g(); // `g` supplies the value type, so warn here

template <typename T>
now_task<result<T>> make(); // warning
template <typename T>
now_task<T> pass(); // no warning even for `pass<result<int>>()`
```

- Only the first declaration of a function can warn. The check skips deduced
  return types, `decltype(...)`, and declarations expanded in system headers
  (even with `--system-headers`).
- The check skips overrides because the base method fixes the return type. If
  Clang can't resolve a dependent base yet, the check relies on `override` or
  `final` without `virtual`.
- The check can miss tasks selected through a class template's member typedef or
  member alias template, including `std::enable_if_t` and `std::conditional_t`
  (used by `auto_safe_task`).

## Options

Each option replaces its entire default list. Separate fully qualified class
template names with semicolons and omit the leading `::`. The check expands
direct aliases and names the underlying classes in warnings. For example, to
match `folly::coro::Task`, list `folly::coro::movable_task`.

### `TaskTypes`

The first type argument is the task's value type. For `safe_task<S, T>`, that's
`T` because `S` is a non-type argument. For non-dependent types the check
includes default template arguments.

**Default**

```text
folly::coro::movable_task;folly::coro::movable_task_with_executor;folly::coro::now_task;folly::coro::now_task_with_executor;folly::coro::safe_task;folly::coro::safe_task_with_executor
```

### `ValueOrErrorTypes`

The default is `folly::result;folly::Try`. To check `folly::Expected` too, use
`folly::result;folly::Try;folly::Expected`.

## TODO

- After Folly coroutines switch from `Try` to `result`, consider supporting
  `now_task<T&&>` and revisiting the exemption for `result<T&&>`.
- Recognize new task wrappers by their base classes in
  `folly/coro/TaskWrapper.h`. Account for incomplete and dependent types.
  Exclude `value_or_fatal` even when nested. Only its returned value can report
  errors.
- Follow member typedefs and alias templates without repeating warnings.
- When migrating from `Expected` to `result`, remove redundant `Expected`
  wrappers from tasks. Then consider checking `Expected` by default.
- Consider futures such as `SemiFuture<Try<T>>`.
