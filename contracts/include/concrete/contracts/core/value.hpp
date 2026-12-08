#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace concrete::core {

class Value {
public:
    using Array = std::vector<Value>;
    using Object = std::map<std::string, Value>;
    enum class Type { Null, Bool, Int64, Double, String, Array, Object };

    Value() = default;
    Value(std::nullptr_t) noexcept {}
    Value(bool value) : data_(value) {}
    template <class I, std::enable_if_t<std::is_integral_v<I> && !std::is_same_v<I, bool>, int> = 0>
    Value(I value) : data_(static_cast<std::int64_t>(value)) {
        static_assert(std::numeric_limits<I>::digits <= std::numeric_limits<std::int64_t>::digits,
                      "Check the range before converting a wide unsigned integer to Int64");
    }
    Value(double value) : data_(value) {}
    Value(std::string value) : data_(std::move(value)) {}
    Value(const char* value) {
        if (value) data_.emplace<std::string>(value);
    }
    Value(char* value) : Value(static_cast<const char*>(value)) {}
    template <class T> Value(T*) = delete;  // Prevent accidental pointer-to-bool conversion.
    Value(Array value) : data_(std::move(value)) {}
    Value(Object value);

    Value(const Value& other);
    Value(Value&& other) noexcept : data_(std::move(other.data_)) {
        other.data_.emplace<std::nullptr_t>(nullptr);
    }
    Value& operator=(Value other) noexcept {
        data_ = std::move(other.data_);
        return *this;
    }

    Type type() const noexcept { return static_cast<Type>(data_.index()); }

    // A mismatch yields nullptr. Borrow only from a live, unchanged lvalue.
    template <class T>
    const T* get_if() const & noexcept {
        if constexpr (std::is_same_v<T, Object>) {
            auto ptr = std::get_if<ObjectPtr>(&data_);
            return ptr ? ptr->get() : nullptr;
        } else {
            static_assert(!std::is_same_v<T, ObjectPtr>, "Request Value::Object for object access");
            return std::get_if<T>(&data_);
        }
    }
    template <class T> const T* get_if() const && = delete;

    friend bool operator==(const Value& a, const Value& b);
    friend bool operator!=(const Value& a, const Value& b) { return !(a == b); }

private:
    // Indirection allows the map's mapped type to be complete at instantiation.
    using ObjectPtr = std::unique_ptr<const Object>;
    using Storage = std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, ObjectPtr>;
    Storage data_{nullptr};
};

inline Value::Value(Object value) : data_(std::make_unique<const Object>(std::move(value))) {}

inline Value::Value(const Value& other)
    : data_(std::visit([](const auto& item) -> Storage {
        if constexpr (std::is_same_v<std::decay_t<decltype(item)>, ObjectPtr>) {
            return std::make_unique<const Object>(*item);
        } else {
            return item;
        }
    }, other.data_)) {}

inline bool operator==(const Value& a, const Value& b) {
    if (const auto* object = a.get_if<Value::Object>()) {
        const auto* other = b.get_if<Value::Object>();
        return other && *object == *other;
    }
    return a.data_ == b.data_;
}

}  // namespace concrete::core
