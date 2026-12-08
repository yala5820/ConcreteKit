#pragma once

#include <concrete/contracts/core/error.hpp>

#include <cstddef>
#include <cstdlib>
#include <optional>
#include <utility>
#include <variant>

namespace concrete::core {

// Inspect ok() before accessing its matching arm. A violated precondition
// terminates in all build modes, including builds with exceptions disabled.
template <class T>
class [[nodiscard]] Result {
public:
    static Result success(T value) { return Result{std::in_place_index<0>, std::move(value)}; }
    static Result failure(Error error) {
        if (error.code == ErrorCode::Ok) std::abort();
        return Result{std::in_place_index<1>, std::move(error)};
    }

    bool ok() const noexcept { return data_.index() == 0; }
    T& value() & noexcept { return checked(std::get_if<0>(&data_)); }
    const T& value() const & noexcept { return checked(std::get_if<0>(&data_)); }
    T value() && { return std::move(value()); }
    T value() const && { return value(); }
    const Error& error() const & noexcept {
        // If assignment of a user-defined T threw during a change of arm,
        // the result still exposes a failure to callers that recover.
        if (data_.valueless_by_exception()) {
            static const Error internal{};
            return internal;
        }
        return checked(std::get_if<1>(&data_));
    }
    Error error() && {
        if (auto* failure = std::get_if<1>(&data_)) return std::move(*failure);
        return error();
    }
    Error error() const && { return error(); }

private:
    template <std::size_t I, class U>
    Result(std::in_place_index_t<I> index, U&& value) : data_(index, std::forward<U>(value)) {}
    template <class U>
    static U& checked(U* ptr) noexcept {
        if (!ptr) std::abort();
        return *ptr;
    }
    std::variant<T, Error> data_;
};

template <>
class [[nodiscard]] Result<void> {
public:
    static Result success() { return Result{std::nullopt}; }
    static Result failure(Error error) {
        if (error.code == ErrorCode::Ok) std::abort();
        return Result{std::move(error)};
    }

    bool ok() const noexcept { return !error_; }
    void value() const noexcept { if (!ok()) std::abort(); }
    const Error& error() const & noexcept {
        if (ok()) std::abort();
        return *error_;
    }
    Error error() && {
        if (ok()) std::abort();
        return std::move(*error_);
    }
    Error error() const && { return error(); }

private:
    explicit Result(std::optional<Error> error) : error_(std::move(error)) {}
    std::optional<Error> error_;
};

}  // namespace concrete::core
