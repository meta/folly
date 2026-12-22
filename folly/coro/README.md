# Coro

## Introduction

[folly::coro](https://github.com/facebook/folly/tree/main/folly/coro) is a developer-friendly asynchronous C++ framework built on [C++20 coroutines](https://en.cppreference.com/w/cpp/language/coroutines.html).

### Basic example

```c++
folly::coro::movable_task<int> task42() {
  co_return 42;
}

folly::coro::movable_task<int> taskSlow43() {
  co_await folly::futures::sleep(std::chrono::seconds{1});
  co_return co_await task42() + 1;
}

int main() {
  ...
  CHECK_EQ(43, folly::coro::blockingWait(co_withExecutor(
      folly::getGlobalCPUExecutor(), taskSlow43())));
  ...
}
```

The same logic implemented with `folly::SemiFuture`:

```c++
folly::SemiFuture<int> task42() {
  return folly::makeSemiFuture().deferValue([](auto) {
    return 42;
  });
}

folly::SemiFuture<int> taskSlow43() {
  return folly::futures::sleep(std::chrono::seconds{1})
      .semi()
      .deferValue([](auto) { return task42(); })
      .deferValue([](auto value) { return value + 1; });
}

int main() {
  ...
  CHECK_EQ(
      43,
      taskSlow43().via(folly::getCPUExecutor().get()).get());
  ...
}
```

### Features

* Better performance than `folly::Future`
* Full-compatibility with `folly::Future` and `folly::SemiFuture`
* Asynchronous synchronization primitives (e.g. `coro::Baton`, `coro::Mutex`, `coro::SharedMutex`)
* Compatible with other libraries based on C++20 coroutines
* [Scoped async-stack metadata](../docs/AsyncStackMetadata.md) for profiler
  and debugger context

## Overview

### Writing a coroutine

Any function that returns a `folly::coro::movable_task` and has at least one use of `co_await` or `co_return` is a coroutine.

Use `co_return` instead of `return` in a coroutine.

```c++
folly::coro::movable_task<int> task42() {
  co_return 42;
}

folly::coro::movable_task<int> task43() {
  auto value = co_await task42();
  co_return value + 1;
}
```

### Starting a coroutine

Calling a `folly::coro::movable_task`-coroutine function captures the arguments, but doesn't start executing the coroutine immediately. Instead the coroutine is lazily started when you `co_await` the task.

Alternatively, you can start executing a coroutine from a normal function by attaching a `folly::Executor` via `co_withExecutor()` and either calling `start()` or using `folly::coro::blockingWait()`.

```c++
folly::coro::movable_task<void> checkArg(int arg42) {
  CHECK_EQ(42, arg42);
  co_return;
}

void runCoroutine1() {
  int arg42 = 42;
  // Coroutine arguments are captured here, not when we start the coroutine.
  auto task = checkArg(arg42);
  arg42 = 43;
  folly::coro::blockingWait(co_withExecutor(
      folly::getCPUExecutor(), std::move(task)));
}

void runCoroutine2() {
  folly::SemiFuture<folly::Unit> f = co_withExecutor(
      folly::getCPUExecutor(), checkArg(42)).start();
}
```

### Executor stickiness

Every `folly::coro::movable_task` will always be running on the `Executor` on which it was launched, even if it `co_await`ed something that completed on a different `Executor`.

You can extract the Executor which the `folly::coro::movable_task` is running on by using `folly::coro::co_current_executor`.

```c++
folly::coro::movable_task<int> task42Slow() {
  // This doesn't suspend the coroutine, just extracts the Executor*.
  folly::Executor* startExecutor = co_await folly::coro::co_current_executor;
  co_await folly::futures::sleep(std::chrono::seconds{1});
  folly::Executor* resumeExecutor = co_await folly::coro::co_current_executor;
  CHECK_EQ(startExecutor, resumeExecutor);
}
```

By default, when a `folly::coro::movable_task` is awaited within the context of another `Task` it inherits the executor from the awaiting coroutine. If you want to run a child coroutine on a different executor then you can call `co_withExecutor()` to explicitly specify an alternative executor.

```c++
folly::coro::movable_task<void> foo() {
  co_await folly::futures::sleep(std::chrono::seconds{1});
  std::cout << "Current executor is " << (co_await folly::coro::co_current_executor) << std::endl;
}

folly::coro::movable_task<void> bar(folly::CPUThreadPoolExecutor* otherExecutor) {
  // Executes foo() on whatever execution context bar() was launched on.
  co_await foo();

  // Launches foo() on 'otherExecutor' and when it's done resumes this
  // coroutine on whatever executor bar() was launched on.
  co_await co_withExecutor(otherExecutor, foo());
}
```

### Awaitables

You can `co_await` anything that follows the C++ [awaitable protocol](https://en.cppreference.com/w/cpp/language/coroutines.html#co_await).
It can be `folly::coro::movable_task`, `folly::Future`, `folly::SemiFuture` etc.

Keep in mind that an `Awaitable` may result in an exception, so you'll have to use try-catch blocks to handle errors.

```c++
folly::coro::movable_task<void> throwCoro() {
  throw std::logic_error("Expected");
  co_return;
}

folly::coro::movable_task<void> coro() {
  auto future42 = folly::makeSemiFuture(42);
  EXPECT_EQ(42, co_await std::move(future42));

  try {
    co_await throwCoro();
    LOG(FATAL) << "Unreachable";
  } catch (const std::logic_error&) {
  } catch (...) {
    LOG(FATAL) << "Unreachable";
  }
}
```

### Concurrently awaiting multiple Tasks

When you invoke a coroutine that returns a `folly::coro::movable_task`, the coroutine
doesn't begin execution immediately. It only starts when you apply `co_await`
to the returned task. Applying `co_await` also suspends the coroutine that is
awaiting, until the awaited operation is complete.

This means that you cannot perform two operations concurrently by simply calling
the two coroutines and later awaiting them both.

**SLOWER: The following will execute the two operations sequentially**

```c++
folly::coro::movable_task<int> task1();
folly::coro::movable_task<int> task2();

folly::coro::movable_task<int> example() {
  auto t1 = task1();
  auto t2 = task2();
  int result1 = co_await std::move(t1);
  int result2 = co_await std::move(t2);
  co_return result1 + result2;
}
```

If, instead, you want to perform these operations concurrently and wait until
both of the operations complete you can use `folly::coro::collectAll()`.

**FASTER: The following _may_ execute the two operations concurrently**

```c++
folly::coro::movable_task<int> task1();
folly::coro::movable_task<int> task2();

folly::coro::movable_task<int> example() {
  auto [result1, result2] =
      co_await folly::coro::collectAll(task1(), task2());
  co_return result1 + result2;
}
```

Note that in the above example, when the `co_await` expression is evaluated
it first launches the `task1()` coroutine and it will execute in the current
thread until it reaches its first suspend-point, at which point it will then
launch `task2()`. Once both sub-tasks are complete then the `example()`
coroutine is resumed with a tuple of the individual results.

Note that if both `task1()` and `task2()` complete synchronously then they
will still be executed sequentially.

### Handling partial failure

When executing multiple sub-tasks concurrently it's possible that some of those
tasks will fail with an exception and some will succeed.

If you use the `folly::coro::collectAll()` function to concurrently wait for
multiple tasks to complete then any partial results are discarded if any of
the tasks complete with an exception. If multiple sub-tasks complete with an
exception then one of the exceptions is rethrown as the result and the others
are discarded.

If you need to be able determine which sub-operation failed or if you need
to be able to retrieve partial results then you can use `folly::coro::collectAllTry()`
instead. Instead of producing a tuple of the results it produces a tuple of
`folly::Try<T>` values, one for each input task.

```c++
folly::coro::movable_task<int> task1();
folly::coro::movable_task<int> task2();

folly::coro::movable_task<int> example() {
  auto [try1, try2] = co_await folly::coro::collectAllTry(task1(), task2());
  int result = 0;

  if (try1.hasValue()) {
    result += try1.value();
  } else {
    LOG(ERROR) << "Error in task1(): " << try1.exception().what();
  }

  if (try2.hasValue()) {
    result += try2.value();
  } else {
    LOG(ERROR) << "Error in task2(): " << try2.exception().what();
  }

  co_return result;
}
```

### folly::SemiFuture

Any `folly::coro::movable_task` can be converted to a `folly::SemiFuture` by calling `.semi()`. Use this for interoperability with APIs that require `folly::Future` or `folly::SemiFuture`; otherwise, prefer coroutine-native primitives.

```c++
folly::coro::movable_task<int> task1();
folly::coro::movable_task<int> task2();

folly::coro::movable_task<int> sumTask() {
  auto f1 = task1().semi();
  auto f2 = task2().semi();

  folly::Try<int> r1, r2;
  std::tie(r1, r2) = co_await folly::collectAllSemiFuture(std::move(f1), std::move(f2));

  co_return *r1 + *r2;
}
```

### Lambdas

A lambda can be a coroutine, but its return type must be specified explicitly because the compiler cannot deduce it from the body.

IMPORTANT: You need to be very careful about the lifetimes of temporary lambda objects. Invoking a lambda coroutine returns a `folly::coro::movable_task` that captures a reference to the lambda and so if the returned Task is not immediately `co_await`ed then the task will be left with a dangling reference when the temporary lambda goes out of scope.

Use the `folly::coro::co_invoke()` helper when immediately invoking a lambda coroutine to keep the lambda alive as long as the `Task`.

**BAD:** The following code has undefined behavior.

```c++
folly::coro::movable_task<Reply> coro_send(const Request&);

folly::SemiFuture<Reply> semifuture_send(const Request& request) {
  auto task = [request]() -> folly::coro::movable_task<Reply> {
    auto reply = co_await coro_send(request);
    if (reply.isError()) {
      LOG(reply.error().message());
    }
    co_return reply;
  }(); // <-- Whoops, lambda is destroyed at semicolon.

  return std::move(task).semi();
}
```

**GOOD:** Use `co_invoke` to invoke the lambda to prevent the lambda from being destroyed.

```c++
folly::SemiFuture<Reply> semifuture_send(const Request& request) {
  auto task = folly::coro::co_invoke([request]() -> folly::coro::movable_task<Reply> {
    auto reply = co_await coro_send(request);
    if (reply.isError()) {
      LOG(reply.error().message());
    }
    co_return reply;
  });

  return std::move(task).semi();
}
```

### Writing loops with coroutines

#### Sequential retry loop

```c++
folly::coro::movable_task<void> pingServer();

folly::coro::movable_task<void> pingServerWithRetry(int retryCount) {
  for (int retry = 0; retry <= retryCount; ++retry) {
    try {
      co_await pingServer();
      co_return;
    } catch (...) {
      LOG(WARNING) << "Ping attempt " << retry << " failed";
      if (retry == retryCount) throw;
    }
    // Wait before trying again.
    co_await folly::futures::sleep(10ms);
  }
}
```

#### Concurrently execute many operations

Operations with side-effects:

```c++
folly::coro::movable_task<void> doWork(int i);

folly::coro::movable_task<void> example(int count) {
  std::vector<folly::coro::movable_task<void>> tasks;
  for (int i = 0; i < count; ++i) {
    tasks.push_back(doWork(i));
  }
  co_await folly::coro::collectAllRange(std::move(tasks));
}
```

Operations that return values:

```c++
folly::coro::movable_task<std::string> getString(int i);

folly::coro::movable_task<void> example(int count) {
  std::vector<folly::coro::movable_task<std::string>> tasks;
  for (int i = 0; i < count; ++i) {
    tasks.push_back(getString(i));
  }

  // Concurrently wait for all of these tasks.
  std::vector<std::string> strings =
      co_await folly::coro::collectAllRange(std::move(tasks));

  // ... use 'strings'
}
```
