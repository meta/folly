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

#include <concepts>
#include <initializer_list>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <folly/CppAttributes.h>
#include <folly/Traits.h>
#include <folly/Utility.h>

namespace folly {

/***
 *  Indestructible
 *
 *  When you need an object with static storage duration that will not get
 *  destructed, even at shutdown, and you also want the object stored inline.
 *
 *  Use it for a static that may be accessed during or after exit-time
 *  destruction: by threads still running at exit, by the destructors of other
 *  statics, or by atexit or signal handlers. Other threads keep running while
 *  statics are destroyed, in reverse order of construction, which is
 *  unspecified across translation units, so an ordinary static can be accessed
 *  after it has been destroyed.
 *
 *  Use like:
 *
 *      void doSomethingWithExpensiveData();
 *
 *      void doSomethingWithExpensiveData() {
 *        static const Indestructible<map<string, int>> data{
 *          map<string, int>{{"key1", 17}, {"key2", 19}, {"key3", 23}},
 *        };
 *        callSomethingTakingAMapByRef(*data);
 *      }
 *
 *  Or at namespace scope, where it is constructed during dynamic
 *  initialization rather than on first use:
 *
 *      namespace {
 *      Indestructible<Synchronized<vector<string>>> names;
 *      } // namespace
 *
 *      void addName(string name) {
 *        names->wlock()->push_back(std::move(name));
 *      }
 *
 *  For a string constant, prefer `constexpr std::string_view` when every use
 *  accepts one, since it has no destructor at all:
 *
 *      constexpr std::string_view kKey = "key1";
 *
 *  For a `constexpr`-constructible type that must be constant-initialized with
 *  no runtime guard (`__cxa_guard_acquire`) and no teardown registration, use
 *  `ConstexprIndestructible<T>` below instead.
 *
 *  This should be used only for objects with static storage duration, and,
 *  even then, only when the instance does not need to be destructed ever.
 *
 *  This should not be used more generally, e.g., as member fields, etc.
 *
 *  This is designed as an alternative, but with one fewer allocation at
 *  construction time and one fewer pointer dereference at access time, to the
 *  Meyers singleton pattern of:
 *
 *    void doSomethingWithExpensiveData() {
 *      static const auto data =  // never `delete`d
 *          new map<string, int>{{"key1", 17}, {"key2", 19}, {"key3", 23}};
 *      callSomethingTakingAMapByRef(*data);
 *    }
 */

struct factory_constructor_t {
  explicit factory_constructor_t() = default;
};

constexpr factory_constructor_t factory_constructor{};

template <typename T>
class Indestructible final {
  template <typename... Args>
  static constexpr bool can_construct = requires(void* p) {
    ::new (p) T(std::declval<Args>()...);
  };

  template <typename... Args>
  static constexpr bool is_nothrow_constructible = requires(void* p) {
    { ::new (p) T(std::declval<Args>()...) } noexcept;
  };

 public:
  constexpr Indestructible() noexcept(
      noexcept(::new (static_cast<void*>(nullptr)) T()))
    requires requires(void* p) { ::new (p) T(); }
      : storage_{std::in_place} {}

  /**
   * Constructor accepting a single argument by forwarding reference, this
   * allows using list initialization without the overhead of things like
   * std::in_place, etc and also works with std::initializer_list constructors
   * which can't be deduced, the default parameter helps there.
   *
   *    auto i = folly::Indestructible<std::map<int, int>>{{{1, 2}}};
   *
   * This provides convenience
   *
   * The constructor is implicit when the element is implicitly constructible
   * from the given argument and explicit otherwise.
   */
  template <typename U = T>
    requires(
        !std::same_as<Indestructible<T>, std::remove_cvref_t<U>> &&
        can_construct<U &&>)
  explicit(!std::is_convertible_v<U&&, T>) constexpr Indestructible(
      U&& u) noexcept(is_nothrow_constructible<U&&>)
      : storage_{std::in_place, std::forward<U>(u)} {}

  template <typename... Args>
    requires(sizeof...(Args) >= 2 && can_construct<Args && ...>)
  explicit constexpr Indestructible(Args&&... args) noexcept(
      is_nothrow_constructible<Args&&...>)
      : storage_{std::in_place, std::forward<Args>(args)...} {}

  template <typename U, typename... Args>
    requires can_construct<std::initializer_list<U>&, Args&&...>
  explicit constexpr Indestructible( //
      std::initializer_list<U> il,
      Args&&... args) noexcept( //
      is_nothrow_constructible<std::initializer_list<U>&, Args&&...>)
      : storage_{std::in_place, il, std::forward<Args>(args)...} {}

  template <typename Factory>
    requires requires(Factory&& factory, void* p) {
      ::new (p) T(std::forward<Factory>(factory)());
    }
  constexpr Indestructible(
      factory_constructor_t,
      Factory&& factory) noexcept( //
      noexcept( //
          ::new (static_cast<void*>(nullptr))
              T(std::forward<Factory>(factory)())))
      : storage_(factory_constructor, std::forward<Factory>(factory)) {}

  Indestructible(Indestructible const&) = delete;
  Indestructible& operator=(Indestructible const&) = delete;
  Indestructible(Indestructible&&) = delete;
  Indestructible& operator=(Indestructible&&) = delete;
  constexpr ~Indestructible() = default;

  T* get() noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return reinterpret_cast<T*>(&storage_.bytes);
  }
  T const* get() const noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return reinterpret_cast<T const*>(&storage_.bytes);
  }
  T& operator*() noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] { return *get(); }
  T const& operator*() const noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return *get();
  }
  T* operator->() noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] { return get(); }
  T const* operator->() const noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return get();
  }

  /* implicit */ operator T&() noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return *get();
  }
  /* implicit */ operator T const&() const noexcept
      [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return *get();
  }

 private:
  struct Storage {
    aligned_storage_for_t<T> bytes;

    template <typename... Args>
    explicit constexpr Storage(std::in_place_t, Args&&... args) noexcept(
        is_nothrow_constructible<Args&&...>) {
      ::new (&bytes) T(std::forward<Args>(args)...);
    }

    template <typename Factory>
    constexpr Storage(factory_constructor_t, Factory&& factory) noexcept( //
        noexcept( //
            ::new (static_cast<void*>(nullptr))
                T(std::forward<Factory>(factory)()))) {
      ::new (&bytes) T(std::forward<Factory>(factory)());
    }
  };

  Storage storage_;
};

/***
 *  ConstexprIndestructible
 *
 *  Constant-initialized, immortal inline storage for static objects with no
 *  runtime initialization guard (`__cxa_guard_acquire`) and no shutdown
 *  teardown registration (`__cxa_atexit`), portable across C++20 compilers
 *  without `clang::no_destroy`.
 *
 *  Use like:
 *
 *      SymbolCacheBase& nullSymbolCache() {
 *        static constexpr folly::ConstexprIndestructible<NullSymbolCache> c{};
 *        return *c;
 *      }
 *
 *  Always declare static instances `constexpr` (not plain `static` or
 *  `constinit`). Express read-only vs. mutable access through `T` itself
 *  (`ConstexprIndestructible<const T>` vs. `ConstexprIndestructible<T>`), since
 *  `constexpr` forces the outer wrapper to be `const`.
 *
 *  Why a separate class from `Indestructible<T>`:
 *  - `const` propagation: `const Indestructible<T>` exposes `T const&` (used
 *    widely for `static const Indestructible<T>`). Because `constexpr` makes
 *    the wrapper itself `const`, `ConstexprIndestructible<T>` marks its
 *    storage `mutable` for non-const `T` so callers can obtain non-const `T&`
 *    (such as `std::mutex&` or a mutable polymorphic interface). Making
 *    `Indestructible<T>`'s storage `mutable` would silently drop `const` from
 *    existing `static const Indestructible<T>` callers; keeping it non-mutable
 *    would prevent `static constexpr` instances from returning non-const `T&`.
 *  - Trivial destructibility and GCC `__cxa_atexit`: `Indestructible<T>` stores
 *    raw bytes (`aligned_storage_for_t<T>`), so it is trivially destructible
 *    for every `T` and emits no `__cxa_atexit` on dynamic statics on any
 *    compiler, at the cost of placement `new` preventing C++20 `constexpr`
 *    initialization. `ConstexprIndestructible<T>`'s `union` has a
 *    user-provided `constexpr ~Storage() noexcept {}` when `T` is not trivially
 *    destructible, which makes `std::is_trivially_destructible_v` `false` and
 *    causes GCC to emit `__cxa_atexit` if used on a non-`constexpr` static
 *    (which would regress existing dynamic `Indestructible<T>` callers).
 *
 *  Constraints:
 *  - `T` must be constructible in a constant expression (no escaping dynamic
 *    allocations during initialization). For dynamically initialized types
 *    (such as `std::map` or non-empty `std::vector`), use `Indestructible<T>`.
 *  - Unlike plain `constinit`, which still registers `__cxa_atexit` on
 *    compilers without `clang::no_destroy` whenever `T` has a non-trivial or
 *    `virtual` destructor, `ConstexprIndestructible<T>` relies on `constexpr`
 *    declaration so the compiler proves destruction is a side-effect-free
 *    constant expression. Declaring a non-`constexpr` static of a non-trivially
 *    destructible `T` can emit a no-op `__cxa_atexit` on GCC.
 *  - For non-const `T`, older GCC (11/12) rejects constant-expression reads of
 *    `mutable` subobjects (including constructors that read their own members);
 *    prefer `ConstexprIndestructible<const T>` for read-only values, which uses
 *    non-`mutable` storage and supports constant-expression reads as well as
 *    read-only data placement.
 *  - In C++20, portable code requires `T`'s destructor to be `constexpr`
 *    (trivial or `constexpr`, including defaulted `virtual` destructors): MSVC
 *    (`cl`) and Clang < 18 enforce C++20 [dcl.constexpr] for union subobjects;
 *    GCC 11+ and Clang 18+ also allow non-`constexpr` destructors.
 *
 *  Techniques:
 *  - `constexpr` static declaration mandates C++20 constant initialization
 *    ([basic.start.static]) and constant destruction ([expr.const]): init runs
 *    statically before any dynamic initialization, with no runtime guard or
 *    teardown hook.
 *  - `Storage` is a `union` holding `char dummy` alongside
 *    `std::remove_const_t<T> value` with a defaulted destructor when `T` is
 *    trivially destructible and an empty `constexpr ~Storage() noexcept {}`
 *    otherwise. Under [basic.types.general], a `union` is a literal type as
 *    long as at least one member (`dummy`) is a literal type, so `T` may have a
 *    non-trivial or `virtual` destructor, and a non-`constexpr` one where the
 *    compiler allows it (see Constraints). Because `~Storage()` never invokes
 *    `~T()`, `T`'s vptr is never overwritten and older-GCC `constexpr` virtual
 *    destructor synthesis bugs are avoided.
 *  - For non-const `T`, holding `storage` as `mutable` inside the `constexpr`
 *    (`const`) wrapper legally exposes non-const `T&` ([basic.type.qualifier])
 *    without `const_cast`. For `const U`, `storage` is non-`mutable` and holds
 *    non-const `U value` internally so `U`'s constructor can initialize
 *    members and vptrs in constant expressions on GCC while `get()` yields
 *    `const U*`.
 *
 *  Immortality guarantee:
 *  - Under [basic.life], a union member's lifetime ends only when its
 *    destructor is invoked or its storage is released/reused. Because
 *    `~Storage()` never invokes `~T()` and static storage endures until
 *    process termination, `value`'s own lifetime never ends during static
 *    teardown. Under [basic.start.term], constant-initialized static objects
 *    also have no dynamic-init destructor ordering dependency ahead of
 *    dynamically initialized statics; callers remain responsible for any
 *    external state `T` references during shutdown.
 *  - Note on C++26 constant destruction: `~Storage()` is empty and does not
 *    access `mutable` subobjects; `ConstexprIndestructible<const T>` has no
 *    `mutable` subobjects at all.
 */
template <typename T>
class ConstexprIndestructible final {
  using Value = std::remove_const_t<T>;

  static constexpr bool can_destroy =
      std::is_destructible_v<Value> || requires(Value* v) { v->~Value(); };

  template <typename... Args>
  static constexpr bool can_construct = can_destroy && requires(void* p) {
    ::new (p) Value(std::declval<Args>()...);
  };

  template <typename... Args>
  static constexpr bool is_nothrow_constructible = requires(void* p) {
    { ::new (p) Value(std::declval<Args>()...) } noexcept;
  };

 public:
  constexpr ConstexprIndestructible() noexcept(
      noexcept(::new (static_cast<void*>(nullptr)) Value()))
    requires(can_destroy && requires(void* p) { ::new (p) Value(); })
      : holder_{Storage{std::in_place}} {}

  template <typename U = Value>
    requires(
        !std::same_as<ConstexprIndestructible<T>, std::remove_cvref_t<U>> &&
        can_construct<U &&>)
  explicit(!std::is_convertible_v<U&&, Value>) constexpr ConstexprIndestructible(
      U&& u) noexcept(is_nothrow_constructible<U&&>)
      : holder_{Storage{std::in_place, std::forward<U>(u)}} {}

  template <typename... Args>
    requires(sizeof...(Args) >= 2 && can_construct<Args && ...>)
  explicit constexpr ConstexprIndestructible(Args&&... args) noexcept(
      is_nothrow_constructible<Args&&...>)
      : holder_{Storage{std::in_place, std::forward<Args>(args)...}} {}

  template <typename U, typename... Args>
    requires can_construct<std::initializer_list<U>&, Args&&...>
  explicit constexpr ConstexprIndestructible( //
      std::initializer_list<U> il,
      Args&&... args) noexcept( //
      is_nothrow_constructible<std::initializer_list<U>&, Args&&...>)
      : holder_{Storage{std::in_place, il, std::forward<Args>(args)...}} {}

  template <typename Factory>
    requires(
        can_destroy &&
        requires(Factory&& factory, void* p) {
          ::new (p) Value(std::forward<Factory>(factory)());
        })
  constexpr ConstexprIndestructible(
      factory_constructor_t,
      Factory&& factory) noexcept( //
      noexcept( //
          ::new (static_cast<void*>(nullptr))
              Value(std::forward<Factory>(factory)())))
      : holder_{Storage{factory_constructor, std::forward<Factory>(factory)}} {}

  ConstexprIndestructible(ConstexprIndestructible const&) = delete;
  ConstexprIndestructible& operator=(ConstexprIndestructible const&) = delete;
  ConstexprIndestructible(ConstexprIndestructible&&) = delete;
  ConstexprIndestructible& operator=(ConstexprIndestructible&&) = delete;
  constexpr ~ConstexprIndestructible() = default;

  constexpr T* get() const noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return std::addressof(holder_.storage.value);
  }
  constexpr T& operator*() const noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return *get();
  }
  constexpr T* operator->() const noexcept [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return get();
  }

  /* implicit */ constexpr operator T&() const noexcept
      [[FOLLY_ATTR_CLANG_LIFETIMEBOUND]] {
    return *get();
  }

 private:
  union Storage {
    char dummy;
    Value value;

    template <typename... Args>
    explicit constexpr Storage(std::in_place_t, Args&&... args) noexcept(
        is_nothrow_constructible<Args&&...>)
        : value(std::forward<Args>(args)...) {}

    template <typename Factory>
    constexpr Storage(factory_constructor_t, Factory&& factory) noexcept( //
        noexcept( //
            ::new (static_cast<void*>(nullptr))
                Value(std::forward<Factory>(factory)())))
        : value(std::forward<Factory>(factory)()) {}

    constexpr ~Storage() noexcept
      requires std::is_trivially_destructible_v<Value>
    = default;
    constexpr ~Storage() noexcept
      requires(!std::is_trivially_destructible_v<Value>)
    {}

    Storage(Storage const&) = delete;
    Storage& operator=(Storage const&) = delete;
    Storage(Storage&&) = delete;
    Storage& operator=(Storage&&) = delete;
  };

  template <typename S, bool IsConst>
  struct Holder {
    mutable S storage;
  };
  template <typename S>
  struct Holder<S, true> {
    S storage;
  };

  Holder<Storage, std::is_const_v<T>> holder_;
};
} // namespace folly
