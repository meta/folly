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

#include <folly/Indestructible.h>

#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>

#include <folly/Memory.h>
#include <folly/portability/GTest.h>

using namespace std;
using namespace folly;

namespace {

struct Magic {
  function<void()> dtor_;
  function<void()> move_;
  Magic(function<void()> ctor, function<void()> dtor, function<void()> move)
      : dtor_(std::move(dtor)), move_(std::move(move)) {
    ctor();
  }
  Magic(Magic&& other) /* may throw */ { *this = std::move(other); }
  Magic& operator=(Magic&& other) {
    dtor_ = std::move(other.dtor_);
    move_ = std::move(other.move_);
    move_();
    return *this;
  }
  ~Magic() { dtor_(); }
};

template <typename T>
struct DeferredDtor {
  folly::Indestructible<T>& obj_;
  explicit constexpr DeferredDtor(folly::Indestructible<T>& obj) noexcept
      : obj_{obj} {}
  ~DeferredDtor() { obj_->~T(); }
};

class IndestructibleTest : public testing::Test {};
} // namespace

TEST_F(IndestructibleTest, access) {
  Indestructible<map<string, int>> data{
      map<string, int>{{"key1", 17}, {"key2", 19}, {"key3", 23}}};
  DeferredDtor s{data};

  auto& m = *data;
  EXPECT_EQ(19, m.at("key2"));
}

TEST_F(IndestructibleTest, no_destruction) {
  int state = 0;
  int value = 0;

  Indestructible<Magic> sing(
      [&] {
        ++state;
        value = 7;
      },
      [&] { state = -1; },
      [] {});
  EXPECT_EQ(1, state);
  EXPECT_EQ(7, value);

  sing.~Indestructible();
  EXPECT_EQ(1, state);
}

TEST_F(IndestructibleTest, empty) {
  const Indestructible<map<string, int>> data;
  auto& m = *data;
  EXPECT_EQ(0, m.size());
}

TEST_F(IndestructibleTest, disabled_default_ctor) {
  EXPECT_TRUE((std::is_constructible<Indestructible<int>>::value)) << "sanity";

  struct Foo {
    Foo(int) {}
  };
  EXPECT_FALSE((std::is_constructible<Indestructible<Foo>>::value));
  EXPECT_FALSE((std::is_constructible<Indestructible<Foo>, Magic>::value));
  EXPECT_TRUE((std::is_constructible<Indestructible<Foo>, int>::value));
}

TEST_F(IndestructibleTest, private_constructors) {
  class Private {
    friend class folly::Indestructible<Private>;

   public:
    int value() const { return value_; }

   private:
    Private() noexcept : value_(1) {}
    explicit Private(int v) noexcept : value_(v) {}
    Private(int x, int y) noexcept : value_(x + y) {}
    Private(std::initializer_list<int> il, int v) noexcept
        : value_(*il.begin() + v) {}

    int value_;
  };

  using I = Indestructible<Private>;
  static_assert(std::is_nothrow_default_constructible_v<I>);
  static_assert(!std::is_convertible_v<int, I>);

  static I defaultConstructed;
  static I oneArg{2};
  static I twoArgs{3, 4};
  static I initList{{5}, 6};
  EXPECT_EQ(1, defaultConstructed->value());
  EXPECT_EQ(2, oneArg->value());
  EXPECT_EQ(7, twoArgs->value());
  EXPECT_EQ(11, initList->value());
}

TEST_F(IndestructibleTest, initializer_list_forwards_extra_args) {
  struct MoveOnlyExtra {
    int sum = 0;
    MoveOnlyExtra(std::initializer_list<int> il, std::unique_ptr<int> extra) {
      sum = *extra;
      for (int v : il) {
        sum += v;
      }
    }
  };

  Indestructible<MoveOnlyExtra> obj{{1, 2, 3}, std::make_unique<int>(10)};
  DeferredDtor s{obj};
  EXPECT_EQ(16, obj->sum);
}

TEST_F(IndestructibleTest, factory_method_invoked_as_rvalue) {
  struct RvalueOnlyFactory {
    int value;
    explicit RvalueOnlyFactory(int v) : value(v) {}
    RvalueOnlyFactory(const RvalueOnlyFactory&) = delete;
    RvalueOnlyFactory& operator=(const RvalueOnlyFactory&) = delete;
    RvalueOnlyFactory(RvalueOnlyFactory&&) = delete;
    RvalueOnlyFactory& operator=(RvalueOnlyFactory&&) = delete;
    [[maybe_unused]] ~RvalueOnlyFactory() = default;

    int operator()() && { return value; }
  };

  Indestructible<int> obj(folly::factory_constructor, RvalueOnlyFactory{42});
  EXPECT_EQ(42, *obj);
}

TEST_F(IndestructibleTest, deleted_and_private_destructor) {
  struct DeletedDtor {
    int value;
    constexpr DeletedDtor() noexcept : value(1) {}
    constexpr explicit DeletedDtor(int v) noexcept : value(v) {}
    constexpr DeletedDtor(int x, int y) noexcept : value(x + y) {}
    constexpr DeletedDtor(std::initializer_list<int> il, int v) noexcept
        : value(*il.begin() + v) {}
    DeletedDtor(const DeletedDtor&) = delete;
    DeletedDtor& operator=(const DeletedDtor&) = delete;
    DeletedDtor(DeletedDtor&&) = delete;
    DeletedDtor& operator=(DeletedDtor&&) = delete;
    ~DeletedDtor() = delete;
  };

  class PrivateDtor {
   public:
    int value;
    constexpr PrivateDtor() noexcept : value(1) {}
    constexpr explicit PrivateDtor(int v) noexcept : value(v) {}
    [[maybe_unused]] constexpr PrivateDtor(int x, int y) noexcept
        : value(x + y) {}
    [[maybe_unused]] constexpr PrivateDtor(
        std::initializer_list<int> il, int v) noexcept
        : value(*il.begin() + v) {}
    PrivateDtor(const PrivateDtor&) = delete;
    PrivateDtor& operator=(const PrivateDtor&) = delete;
    PrivateDtor(PrivateDtor&&) = delete;
    PrivateDtor& operator=(PrivateDtor&&) = delete;

   private:
    [[maybe_unused]] constexpr ~PrivateDtor() = default;
  };

  // Indestructible uses placement new into raw bytes, so deleted/private dtors
  // remain constructible and usable.
  static_assert(std::is_constructible_v<Indestructible<DeletedDtor>>);
  static_assert(std::is_constructible_v<Indestructible<DeletedDtor>, int>);
  static_assert(std::is_constructible_v<Indestructible<DeletedDtor>, int, int>);
  static_assert( //
      std::is_constructible_v<
          Indestructible<DeletedDtor>,
          std::initializer_list<int>,
          int>);
  static_assert(std::is_constructible_v<Indestructible<PrivateDtor>>);
  static_assert(std::is_constructible_v<Indestructible<PrivateDtor>, int>);

  // ConstexprIndestructible initializes a union member directly, which
  // potentially invokes ~T(), so deleted or inaccessible private dtors must be
  // rejected by constraints.
  static_assert(!std::is_constructible_v<ConstexprIndestructible<DeletedDtor>>);
  static_assert( //
      !std::is_constructible_v<ConstexprIndestructible<DeletedDtor>, int>);
  static_assert( //
      !std::is_constructible_v<ConstexprIndestructible<DeletedDtor>, int, int>);
  static_assert( //
      !std::is_constructible_v<
          ConstexprIndestructible<DeletedDtor>,
          std::initializer_list<int>,
          int>);
  static_assert( //
      !std::is_constructible_v<
          ConstexprIndestructible<DeletedDtor>,
          factory_constructor_t,
          int (*)()>);
  static_assert(!std::is_constructible_v<ConstexprIndestructible<PrivateDtor>>);
  static_assert( //
      !std::is_constructible_v<ConstexprIndestructible<PrivateDtor>, int>);
  static_assert( //
      !std::is_constructible_v<ConstexprIndestructible<PrivateDtor>, int, int>);
  static_assert( //
      !std::is_constructible_v<
          ConstexprIndestructible<PrivateDtor>,
          std::initializer_list<int>,
          int>);
  static_assert( //
      !std::is_constructible_v<
          ConstexprIndestructible<PrivateDtor>,
          factory_constructor_t,
          int (*)()>);

  Indestructible<DeletedDtor> d0;
  Indestructible<DeletedDtor> d1{2};
  Indestructible<DeletedDtor> d2{3, 4};
  Indestructible<DeletedDtor> d3{{5}, 6};
  Indestructible<PrivateDtor> p0;
  Indestructible<PrivateDtor> p1{9};
  EXPECT_EQ(1, d0->value);
  EXPECT_EQ(2, d1->value);
  EXPECT_EQ(7, d2->value);
  EXPECT_EQ(11, d3->value);
  EXPECT_EQ(1, p0->value);
  EXPECT_EQ(9, p1->value);
}

TEST_F(IndestructibleTest, list_initialization) {
  folly::Indestructible<std::map<int, int>> map{{{1, 2}}};
  DeferredDtor s{map};

  EXPECT_EQ(map->at(1), 2);
}

namespace {
class InitializerListConstructible {
 public:
  InitializerListConstructible(InitializerListConstructible&&) = default;
  explicit InitializerListConstructible(std::initializer_list<int>) {}
  InitializerListConstructible(std::initializer_list<double>, double) {}
};
} // namespace

TEST_F(IndestructibleTest, initializer_list_in_place_initialization) {
  using I = InitializerListConstructible;
  std::ignore = Indestructible<I>{{1, 2, 3, 4}};
  std::ignore = Indestructible<I>{{1.2}, 4.2};
}

namespace {
class ExplicitlyMoveConstructible {
 public:
  [[maybe_unused]] ExplicitlyMoveConstructible() = default;
  [[maybe_unused]] explicit ExplicitlyMoveConstructible(
      ExplicitlyMoveConstructible&&) = default;
};
} // namespace

TEST_F(IndestructibleTest, list_initialization_explicit_implicit) {
  using E = ExplicitlyMoveConstructible;
  using I = std::map<int, int>;
  EXPECT_TRUE((!std::is_convertible<E, Indestructible<E>>::value));
  EXPECT_TRUE((std::is_convertible<I, Indestructible<I>>::value));
}

TEST_F(IndestructibleTest, conversion) {
  using I = std::map<string, string>;
  folly::Indestructible<I> map{I{{"foo", "bar"}}};
  DeferredDtor s{map};
  I& r = map;
  EXPECT_TRUE(r.contains("foo"));
  I const& cr = std::as_const(map);
  EXPECT_EQ(1, cr.count("foo"));
}

TEST_F(IndestructibleTest, factory_method) {
  struct Foo {
    Foo(int x) : value(x) {}
    Foo(const Foo&) = delete;

    const int value;
  };

  auto factory = [] { return Foo(42); };

  folly::Indestructible<Foo> foo(folly::factory_constructor, factory);
  EXPECT_EQ(42, foo->value);
}

namespace {

struct PolymorphicBase {
  virtual ~PolymorphicBase() = default;
  virtual int get() = 0;
  virtual int getConst() const = 0;
};

struct PolymorphicDerived final : PolymorphicBase {
  constexpr PolymorphicDerived() noexcept = default;
  int get() override { return 7; }
  int getConst() const override { return 17; }
};

struct NonConstexprAbortDtor {
  int value;
  constexpr explicit NonConstexprAbortDtor(int v) noexcept : value(v) {}
  NonConstexprAbortDtor(const NonConstexprAbortDtor&) = delete;
  NonConstexprAbortDtor& operator=(const NonConstexprAbortDtor&) = delete;
  NonConstexprAbortDtor(NonConstexprAbortDtor&&) = delete;
  NonConstexprAbortDtor& operator=(NonConstexprAbortDtor&&) = delete;
  [[noreturn]] ~NonConstexprAbortDtor() { std::abort(); }
};

struct MultiArgLiteral {
  int a;
  int b;
  constexpr MultiArgLiteral(int x, int y) noexcept : a(x), b(y) {}
  MultiArgLiteral(const MultiArgLiteral&) = delete;
  MultiArgLiteral& operator=(const MultiArgLiteral&) = delete;
  MultiArgLiteral(MultiArgLiteral&&) = delete;
  MultiArgLiteral& operator=(MultiArgLiteral&&) = delete;
  constexpr ~MultiArgLiteral() {}
};

struct ImmobileLiteral {
  int value;
  constexpr explicit ImmobileLiteral(int v) noexcept : value(v) {}
  ImmobileLiteral(const ImmobileLiteral&) = delete;
  ImmobileLiteral& operator=(const ImmobileLiteral&) = delete;
  ImmobileLiteral(ImmobileLiteral&&) = delete;
  ImmobileLiteral& operator=(ImmobileLiteral&&) = delete;
  constexpr ~ImmobileLiteral() {}
};

struct ConstexprInitList {
  int sum;
  static constexpr int sumOf(
      std::initializer_list<int> il, int init = 0) noexcept {
    int total = init;
    for (int v : il) {
      total += v;
    }
    return total;
  }
  constexpr explicit ConstexprInitList(std::initializer_list<int> il) noexcept
      : sum(sumOf(il)) {}
  constexpr ConstexprInitList(std::initializer_list<int> il, int extra) noexcept
      : sum(sumOf(il, extra)) {}
  ConstexprInitList(const ConstexprInitList&) = delete;
  ConstexprInitList& operator=(const ConstexprInitList&) = delete;
  ConstexprInitList(ConstexprInitList&&) = delete;
  ConstexprInitList& operator=(ConstexprInitList&&) = delete;
  constexpr ~ConstexprInitList() {}
};

struct ConstexprAssignsInCtor {
  int value = 0;
  constexpr explicit ConstexprAssignsInCtor(int v) noexcept { value = v; }
  ConstexprAssignsInCtor(const ConstexprAssignsInCtor&) = delete;
  ConstexprAssignsInCtor& operator=(const ConstexprAssignsInCtor&) = delete;
  ConstexprAssignsInCtor(ConstexprAssignsInCtor&&) = delete;
  ConstexprAssignsInCtor& operator=(ConstexprAssignsInCtor&&) = delete;
  constexpr ~ConstexprAssignsInCtor() {}
};

struct HijackedAddressOf {
  int value;
  constexpr explicit HijackedAddressOf(int v) noexcept : value(v) {}
  HijackedAddressOf* operator&() = delete;
  const HijackedAddressOf* operator&() const = delete;
};

struct ConstexprExplicitMove {
  ConstexprExplicitMove(const ConstexprExplicitMove&) = delete;
  ConstexprExplicitMove& operator=(const ConstexprExplicitMove&) = delete;
  [[maybe_unused]] constexpr explicit ConstexprExplicitMove(
      ConstexprExplicitMove&&) = default;
  ConstexprExplicitMove& operator=(ConstexprExplicitMove&&) = delete;
  [[maybe_unused]] constexpr ~ConstexprExplicitMove() = default;
};

struct ConstexprImplicitFromInt {
  int value;
  /* implicit */ constexpr ConstexprImplicitFromInt(int v) noexcept
      : value(v) {}
};

// Compile-time guarantees for ConstexprIndestructible.
static_assert(sizeof(ConstexprIndestructible<int>) == sizeof(int));
static_assert(alignof(ConstexprIndestructible<int>) == alignof(int));
static_assert(
    sizeof(ConstexprIndestructible<PolymorphicDerived>) ==
    sizeof(PolymorphicDerived));
static_assert(
    alignof(ConstexprIndestructible<PolymorphicDerived>) ==
    alignof(PolymorphicDerived));

static_assert(!std::is_copy_constructible_v<ConstexprIndestructible<int>>);
static_assert(!std::is_move_constructible_v<ConstexprIndestructible<int>>);
static_assert(!std::is_copy_assignable_v<ConstexprIndestructible<int>>);
static_assert(!std::is_move_assignable_v<ConstexprIndestructible<int>>);

static_assert(std::is_trivially_destructible_v<ConstexprIndestructible<int>>);
static_assert( //
    !std::is_trivially_destructible_v<
        ConstexprIndestructible<PolymorphicDerived>>);
static_assert( //
    !std::is_trivially_destructible_v<
        ConstexprIndestructible<NonConstexprAbortDtor>>);

static_assert(std::is_constructible_v<ConstexprIndestructible<int>>);
static_assert(
    !std::is_constructible_v<ConstexprIndestructible<MultiArgLiteral>>);
static_assert( //
    std::is_constructible_v< //
        ConstexprIndestructible<MultiArgLiteral>,
        int,
        int>);
static_assert( //
    !std::is_convertible_v<
        ConstexprExplicitMove,
        ConstexprIndestructible<ConstexprExplicitMove>>);
static_assert( //
    std::is_convertible_v<
        int,
        ConstexprIndestructible<ConstexprImplicitFromInt>>);
static_assert(!std::is_copy_constructible_v<Indestructible<int>>);
static_assert(!std::is_copy_assignable_v<Indestructible<int>>);
static_assert(!std::is_move_constructible_v<Indestructible<int>>);
static_assert(!std::is_move_assignable_v<Indestructible<int>>);
static_assert( //
    !std::is_constructible_v<Indestructible<int>, Indestructible<int>&>);
static_assert( //
    !std::is_constructible_v<Indestructible<int>, const Indestructible<int>&>);
static_assert( //
    std::is_trivially_destructible_v<Indestructible<std::string>>);
static_assert( //
    !std::is_constructible_v<Indestructible<int>, factory_constructor_t, int>);
static_assert( //
    !std::is_constructible_v<
        Indestructible<int>,
        factory_constructor_t,
        void (*)()>);
static_assert( //
    !std::is_constructible_v<
        Indestructible<int>,
        factory_constructor_t,
        void* (*)()>);
static_assert( //
    !std::is_constructible_v<
        Indestructible<ImmobileLiteral>,
        factory_constructor_t,
        ImmobileLiteral& (*)()>);
static_assert( //
    !std::is_nothrow_constructible_v<
        Indestructible<std::string>,
        factory_constructor_t,
        const char* (*)() noexcept>);
static_assert( //
    std::is_nothrow_constructible_v<
        Indestructible<ImmobileLiteral>,
        factory_constructor_t,
        ImmobileLiteral (*)() noexcept>);

static_assert( //
    std::is_trivially_destructible_v<ConstexprIndestructible<const int>>);
static_assert( //
    !std::is_trivially_destructible_v<
        ConstexprIndestructible<const PolymorphicDerived>>);
static_assert( //
    !std::is_constructible_v<
        ConstexprIndestructible<int>,
        factory_constructor_t,
        int>);
static_assert( //
    !std::is_constructible_v<
        ConstexprIndestructible<int>,
        factory_constructor_t,
        void (*)()>);
static_assert( //
    !std::is_constructible_v<
        ConstexprIndestructible<int>,
        factory_constructor_t,
        void* (*)()>);
static_assert( //
    !std::is_constructible_v<
        ConstexprIndestructible<ImmobileLiteral>,
        factory_constructor_t,
        ImmobileLiteral& (*)()>);
static_assert( //
    std::is_nothrow_constructible_v<
        ConstexprIndestructible<ImmobileLiteral>,
        factory_constructor_t,
        ImmobileLiteral (*)() noexcept>);
static_assert( //
    std::is_nothrow_constructible_v<
        ConstexprIndestructible<const ImmobileLiteral>,
        factory_constructor_t,
        ImmobileLiteral (*)() noexcept>);
static_assert( //
    !std::is_nothrow_constructible_v<
        ConstexprIndestructible<std::string>,
        factory_constructor_t,
        const char* (*)() noexcept>);
static_assert( //
    std::is_nothrow_constructible_v<
        ConstexprIndestructible<int>,
        factory_constructor_t,
        int (*)() noexcept>);

constexpr ConstexprIndestructible<int> kConstexprInt{42};
static_assert(std::is_same_v<decltype(*kConstexprInt), int&>);
static_assert(std::is_same_v<decltype(kConstexprInt.get()), int*>);

constexpr ConstexprIndestructible<const int> kConstexprConstInt{99};
static_assert(std::is_same_v<decltype(*kConstexprConstInt), const int&>);
static_assert(std::is_same_v<decltype(kConstexprConstInt.get()), const int*>);
static_assert(*kConstexprConstInt == 99);

constexpr ConstexprIndestructible<HijackedAddressOf> kHijacked{11};
constexpr ConstexprIndestructible<MultiArgLiteral> kMultiArg{3, 4};
constexpr ConstexprIndestructible<ConstexprInitList> kInitList1{{1, 2, 3}};
constexpr ConstexprIndestructible<ConstexprInitList> kInitList2{{1, 2}, 10};
constexpr ConstexprIndestructible<ConstexprImplicitFromInt> kImplicitFromInt =
    55;
constexpr ConstexprIndestructible<ImmobileLiteral> kFactoryBuilt{
    folly::factory_constructor, []() constexpr { return ImmobileLiteral(77); }};

// Read-only holders use non-mutable storage and support constant-expression
// reads as well as polymorphic and member-assigning class types across GCC and
// Clang.
constexpr ConstexprIndestructible<const HijackedAddressOf> kConstHijacked{11};
constexpr ConstexprIndestructible<const MultiArgLiteral> kConstMultiArg{3, 4};
constexpr ConstexprIndestructible<const ConstexprInitList> kConstInitList{
    {1, 2}, 10};
constexpr ConstexprIndestructible<const ImmobileLiteral> kConstFactoryBuilt{
    folly::factory_constructor, []() constexpr { return ImmobileLiteral(77); }};
constexpr ConstexprIndestructible<const ConstexprAssignsInCtor> kConstAssigned{
    23};
constexpr ConstexprIndestructible<const PolymorphicDerived> kConstPoly{};

static_assert(kConstHijacked->value == 11);
static_assert(kConstMultiArg->a + kConstMultiArg->b == 7);
static_assert(kConstInitList->sum == 13);
static_assert(kConstFactoryBuilt->value == 77);
static_assert(kConstAssigned->value == 23);

// Constexpr accessors work within the lifetime of a constexpr local. GCC 11/12
// rejects reads of mutable subobjects during constant evaluation even on
// non-const locals; runtime coverage below exercises those instances on all
// compilers.
#if !defined(__GNUC__) || defined(__clang__) || __GNUC__ >= 13
static_assert([] {
  ConstexprIndestructible<int> local{42};
  return *local;
}() == 42);
static_assert([] {
  ConstexprIndestructible<HijackedAddressOf> local{11};
  return local->value;
}() == 11);
static_assert([] {
  ConstexprIndestructible<MultiArgLiteral> local{3, 4};
  return local->a + local->b;
}() == 7);
static_assert([] {
  ConstexprIndestructible<ConstexprInitList> local{{1, 2}, 10};
  return local->sum;
}() == 13);
static_assert([] {
  ConstexprIndestructible<ImmobileLiteral> local{
      folly::factory_constructor,
      []() constexpr { return ImmobileLiteral(77); }};
  return local->value;
}() == 77);
#endif

} // namespace

TEST_F(IndestructibleTest, constexpr_static_instances) {
  EXPECT_EQ(42, *kConstexprInt);
  EXPECT_EQ(99, *kConstexprConstInt);
  EXPECT_EQ(11, kHijacked->value);
  EXPECT_EQ(3, kMultiArg->a);
  EXPECT_EQ(4, kMultiArg->b);
  EXPECT_EQ(6, kInitList1->sum);
  EXPECT_EQ(13, kInitList2->sum);
  EXPECT_EQ(55, kImplicitFromInt->value);
  EXPECT_EQ(77, kFactoryBuilt->value);
}

TEST_F(IndestructibleTest, constexpr_no_destruction) {
  int state = 0;
  int value = 0;
  {
    ConstexprIndestructible<Magic> sing(
        [&] {
          ++state;
          value = 7;
        },
        [&] { state = -1; },
        [] {});
    EXPECT_EQ(1, state);
    EXPECT_EQ(7, value);
  }
  EXPECT_EQ(1, state);
}

TEST_F(IndestructibleTest, constexpr_polymorphic_virtual_dtor) {
  static constexpr ConstexprIndestructible<PolymorphicDerived> instance{};
  PolymorphicBase& base = instance;
  EXPECT_EQ(7, base.get());
  EXPECT_EQ(&*instance, instance.get());
}

TEST_F(IndestructibleTest, constexpr_mutable) {
  static constexpr ConstexprIndestructible<MultiArgLiteral> obj{3, 4};
  EXPECT_EQ(3, obj->a);
  obj->a = 5;
  EXPECT_EQ(5, obj->a);
  obj->a = 3;
}

#if (!defined(_MSC_VER) || defined(__clang__)) && \
    (!defined(__clang__) || __clang_major__ >= 18)
TEST_F(IndestructibleTest, constexpr_non_constexpr_dtor_mutable) {
  static constexpr ConstexprIndestructible<NonConstexprAbortDtor> obj{42};
  EXPECT_EQ(42, obj->value);
  obj->value = 84;
  EXPECT_EQ(84, obj->value);
  obj->value = 42;
}
#endif

#if !defined(_MSVC_STL_VERSION) ||                  \
    defined(_ENABLE_CONSTEXPR_MUTEX_CONSTRUCTOR) || \
    (_MSVC_STL_UPDATE >= 202402L &&                 \
     !defined(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR))
TEST_F(IndestructibleTest, constexpr_mutex) {
  static constexpr ConstexprIndestructible<std::mutex> mtx{};
  std::lock_guard<std::mutex> lock(*mtx);
  EXPECT_NE(nullptr, mtx.get());
}
#endif

TEST_F(IndestructibleTest, constexpr_const_access) {
  static constexpr ConstexprIndestructible<const int> ro{123};
  const int& ref = ro;
  EXPECT_EQ(123, ref);
  EXPECT_EQ(123, *ro);

  const PolymorphicBase& poly = kConstPoly;
  EXPECT_EQ(17, poly.getConst());
  EXPECT_EQ(23, kConstAssigned->value);
}

TEST_F(IndestructibleTest, constexpr_private_constructors) {
  class Private {
    friend class folly::ConstexprIndestructible<Private>;
    friend class folly::ConstexprIndestructible<const Private>;

   public:
    constexpr int value() const noexcept { return value_; }

   private:
    constexpr Private() noexcept : value_(1) {}
    constexpr explicit Private(int v) noexcept : value_(v) {}
    constexpr Private(int x, int y) noexcept : value_(x + y) {}
    constexpr Private(std::initializer_list<int> il, int v) noexcept
        : value_(*il.begin() + v) {}
    Private(const Private&) = delete;
    Private& operator=(const Private&) = delete;
    Private(Private&&) = delete;
    Private& operator=(Private&&) = delete;
    [[maybe_unused]] constexpr ~Private() = default;

    int value_;
  };

  using Mut = ConstexprIndestructible<Private>;
  using Ro = ConstexprIndestructible<const Private>;
  static_assert(std::is_nothrow_default_constructible_v<Mut>);
  static_assert(std::is_nothrow_default_constructible_v<Ro>);
  static_assert(!std::is_convertible_v<int, Mut>);
  static_assert(!std::is_convertible_v<int, Ro>);

  static constexpr Mut defaultConstructed{};
  static constexpr Mut oneArg{2};
  static constexpr Mut twoArgs{3, 4};
  static constexpr Mut initList{{5}, 6};
  EXPECT_EQ(1, defaultConstructed->value());
  EXPECT_EQ(2, oneArg->value());
  EXPECT_EQ(7, twoArgs->value());
  EXPECT_EQ(11, initList->value());

  static constexpr Ro roDefault{};
  static constexpr Ro roOneArg{20};
  static constexpr Ro roTwoArgs{30, 40};
  static constexpr Ro roInitList{{50}, 60};
  static_assert(roDefault->value() == 1);
  static_assert(roOneArg->value() == 20);
  static_assert(roTwoArgs->value() == 70);
  static_assert(roInitList->value() == 110);
  EXPECT_EQ(1, roDefault->value());
  EXPECT_EQ(20, roOneArg->value());
  EXPECT_EQ(70, roTwoArgs->value());
  EXPECT_EQ(110, roInitList->value());
}
