# `folly-coro-task-of-result`

When a task returns a `folly::result` or [`folly::Try`](#try), callers must
check for failure twice. `co_await` can throw. Even if it succeeds, the returned
wrapper can hold an error.

If callers need to know whether the task or the wrapper reported the error,
that's a design smell. Don't suppress the warning. Change `now_task<result<T>>`
to `now_task<T>` and let the task propagate errors and cancellation.

`now_task<result<T&&>>` is allowed for now because `now_task<T&&>` doesn't
compile.

## Return the value through the task

```cpp
result<Config> readConfig();

now_task<result<Config>> loadConfig() {
  co_return readConfig(); // Bad! The task succeeds even on a read error.
}
```

For a `result`, use [`co_result`](../../../coro/Result.h) to finish the task or
[`or_unwind`](../../../result/coro.h) to keep working with the value. Both
propagate errors and cancellation.

```cpp
now_task<Config> loadConfig() {
  co_yield co_result(readConfig());
}

now_task<int> loadPort() {
  auto config = co_await or_unwind(readConfig());
  co_return config.port;
}
```

### Avoid holding locks across suspension points

**Release locks before `co_yield co_result(...)` or `co_await or_unwind(...)` to
avoid deadlock.** Either can finish the task while a guard still holds the lock.
The guard lives until the caller destroys the coroutine frame.

Limit the guard's scope to the `try` block and yield the fallback after `catch`.

```cpp
now_task<Config> loadConfig(Cache& cache) {
  try {
    std::lock_guard lock(cache.mutex);
    co_return cache.getConfig();
  } catch (const CacheError& e) {
    logCacheError(e);
  }
  co_yield co_result(readConfig());
}
```

### Caller contract changes

`co_await loadConfig()` now throws on read errors and cancellation.

- `co_await co_nothrow(loadConfig())` forwards both to the parent without
  throwing. Your coroutine continues only on success
  ([`Nothrow.h`](../../../coro/Nothrow.h)).
- `co_await value_or_error(loadConfig())` returns a `result<Config>` for local
  error handling but propagates cancellation. To inspect cancellation, use
  `value_or_error_or_stopped` and check `has_stopped()`
  ([`ValueOrError.h`](../../../coro/ValueOrError.h)).

### Returning lvalue references

`co_result` can't forward a `result<Config&>` directly. Use `or_unwind` and keep
the cached `Config` alive as long as the caller uses the reference.

```cpp
result<Config&> lookup(Cache& cache);

now_task<Config&> loadCached(Cache& cache) {
  co_return co_await or_unwind(lookup(cache));
}
```

### `Try`

`or_unwind` doesn't accept a `Try`. To use `co_result`, the `Try` must hold a
value or a nonempty `exception_wrapper`.

```cpp
Try<Config> readConfigTry();

now_task<Config> loadLegacyConfig() {
  co_yield co_result(readConfigTry());
}
```

For a cached, copyable `Try`, use `co_yield co_result(cached);` to copy it.
Moving from it can leave the cache with an empty `exception_wrapper`.
