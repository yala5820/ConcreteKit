#include <concrete/contracts/core/value.hpp>
#include <concrete/contracts/core/result.hpp>

#include "ck_test.hpp"

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <type_traits>
#include <utility>

using namespace concrete::core;

namespace {
template <class T, class = void>
struct CanBorrowString : std::false_type {};
template <class T>
struct CanBorrowString<T, std::void_t<decltype(std::declval<T>().template get_if<std::string>())>>
    : std::true_type {};
}  // namespace

CK_TEST(CoreValue, TypedAccessAndOwnership) {
    static_assert(CanBorrowString<const Value&>::value);
    static_assert(!CanBorrowString<Value&&>::value && !CanBorrowString<const Value&&>::value);
    static_assert(!std::is_constructible_v<Value, void*>);
    Value null;
    CK_EXPECT_EQ(null.type(), Value::Type::Null);
    CK_EXPECT_TRUE(null.get_if<std::nullptr_t>());
    CK_EXPECT_EQ(Value{nullptr}, null);
    const Value boolean{false}, integer{-42}, real{2.5};
    CK_EXPECT_EQ(boolean.type(), Value::Type::Bool);
    CK_ASSERT_TRUE(boolean.get_if<bool>());
    CK_EXPECT_FALSE(*boolean.get_if<bool>());
    CK_EXPECT_EQ(integer.type(), Value::Type::Int64);
    CK_ASSERT_TRUE(integer.get_if<std::int64_t>());
    CK_EXPECT_EQ(*integer.get_if<std::int64_t>(), -42);
    CK_EXPECT_EQ(real.type(), Value::Type::Double);
    CK_ASSERT_TRUE(real.get_if<double>());
    CK_EXPECT_EQ(*real.get_if<double>(), 2.5);
    CK_EXPECT_FALSE(real.get_if<std::int64_t>());
    CK_EXPECT_NE(Value{1}, Value{1.0});
    CK_EXPECT_NE(Value{0}, boolean);
    char input[] = "stop";
    Value text{input};
    input[0] = 'S';
    CK_EXPECT_EQ(text.type(), Value::Type::String);
    CK_ASSERT_TRUE(text.get_if<std::string>());
    CK_EXPECT_EQ(*text.get_if<std::string>(), "stop");
    CK_EXPECT_EQ(Value{static_cast<const char*>(nullptr)}, null);
}

CK_TEST(CoreValue, RecursiveEqualityAndDeterministicObjectOrder) {
    Value::Array items{nullptr, true, 17, 3.5, Value::Object{{"id", "a"}}};
    Value::Object fields;
    fields.emplace("z", items);
    fields.emplace("a", "first");
    Value first{fields};
    fields["z"] = 0;
    const Value equal = Value::Object{{"a", "first"}, {"z", items}};
    CK_ASSERT_EQ(first, equal);
    CK_EXPECT_NE(first, Value{fields});
    CK_EXPECT_NE(first, Value{items});
    CK_EXPECT_EQ(first.type(), Value::Type::Object);
    const auto* object = first.get_if<Value::Object>();
    CK_ASSERT_TRUE(object);
    CK_EXPECT_EQ(object->begin()->first, "a");
    CK_EXPECT_EQ(object->rbegin()->first, "z");
    const auto& nested = object->rbegin()->second;
    CK_EXPECT_EQ(nested.type(), Value::Type::Array);
    const auto* array = nested.get_if<Value::Array>();
    CK_ASSERT_TRUE(array);
    CK_ASSERT_EQ(array->size(), 5u);
    CK_EXPECT_EQ(array->back(), Value(Value::Object{{"id", "a"}}));
    Value copy = first;
    Value moved = std::move(first);
    CK_EXPECT_EQ(first.type(), Value::Type::Null);
    CK_EXPECT_EQ(moved, copy);
    moved = 99;
    CK_EXPECT_EQ(copy, equal);
    CK_EXPECT_NE(moved, copy);
    CK_EXPECT_NE(Value(Value::Array{1, 2}), Value(Value::Array{2, 1}));
}

CK_TEST(CoreValue, ObjectCopiesOwnTheirNestedValues) {
    Value::Object fields{{"count", 1}};
    auto& count = fields.at("count");
    const Value original{std::move(fields)};
    const Value copy = original;
    // std::map preserves element references across a move. A retained writer
    // into the original object's storage must never reach a copy or snapshot.
    count = 2;
    CK_EXPECT_EQ(original, Value(Value::Object{{"count", 2}}));
    CK_EXPECT_EQ(copy, Value(Value::Object{{"count", 1}}));
}

CK_TEST(CoreResult, ErrorCodesAreDistinct) {
    using E = ErrorCode;
    const std::set<E> codes{
        E::Ok, E::InvalidArgument, E::NotFound, E::Unauthorized, E::PermissionDenied,
        E::GuardRejected, E::ConfirmationRequired, E::VersionMismatch, E::StaleDecision,
        E::BudgetExhausted, E::Timeout, E::Cancelled, E::ResourceUnavailable, E::QueueFull,
        E::BackendError, E::OutcomeUnknown, E::IllegalStateTransition, E::InternalError
    };
    CK_EXPECT_EQ(codes.size(), 18u);
}

CK_TEST(CoreResult, SuccessFailureAndVoid) {
    const Error error{ErrorCode::PermissionDenied, "access denied"};
    CK_EXPECT_FALSE(error.retryable);
    CK_EXPECT_FALSE(error.source);
    auto value = Result<std::string>::success("ok");
    CK_ASSERT_TRUE(value.ok());
    auto copy = value;
    value.value() += "!";
    CK_EXPECT_EQ(copy.value(), "ok");
    CK_EXPECT_EQ(std::move(value).value(), "ok!");
    copy = Result<std::string>::failure(error);
    CK_ASSERT_TRUE(!copy.ok());
    CK_EXPECT_EQ(copy.error().message, error.message);
    CK_EXPECT_EQ(copy.error().code, error.code);
    const auto done = Result<void>::success();
    CK_ASSERT_TRUE(done.ok());
    done.value();
    auto failed = Result<void>::failure({ErrorCode::QueueFull, "queue full", "scheduler", true});
    CK_ASSERT_TRUE(!failed.ok());
    const auto details = std::move(failed).error();
    CK_EXPECT_EQ(details.source, "scheduler");
    CK_EXPECT_EQ(details.code, ErrorCode::QueueFull);
    CK_EXPECT_TRUE(details.retryable);
}

CK_TEST(CoreResult, MoveOnlyAndErrorValuedSuccess) {
    auto result = Result<std::unique_ptr<int>>::success(std::make_unique<int>(7));
    auto moved = std::move(result);
    CK_ASSERT_TRUE(moved.ok());
    auto owned = std::move(moved).value();
    CK_ASSERT_TRUE(owned);
    CK_EXPECT_EQ(*owned, 7);
    auto as_value = Result<Error>::success({ErrorCode::OutcomeUnknown, "audit"});
    CK_ASSERT_TRUE(as_value.ok());
    CK_EXPECT_EQ(as_value.value().code, ErrorCode::OutcomeUnknown);
    auto as_error = Result<Error>::failure({ErrorCode::StaleDecision, "revision changed"});
    CK_ASSERT_TRUE(!as_error.ok());
    CK_EXPECT_EQ(as_error.error().code, ErrorCode::StaleDecision);
}
