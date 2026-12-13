#pragma once
#include <concepts>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace Aquarium::Common {

using TaskId = std::int64_t;
using UserId = std::int64_t;

enum class AppErrorCode : std::uint8_t {
    OK,
    UNAUTHENTICATED,
    PERMISSION_DENIED,
    NOT_FOUND,
    UNAVAILABLE,
    INVALID_ARGUMENT,
    INTERNAL_ERROR,
};

[[nodiscard]]
constexpr std::string_view ErrorCodeToString(AppErrorCode code) {
    switch (code) {
    case AppErrorCode::OK:
        return "OK";
    case AppErrorCode::UNAUTHENTICATED:
        return "UNAUTHENTICATED";
    case AppErrorCode::PERMISSION_DENIED:
        return "PERMISSION_DENIED";
    case AppErrorCode::NOT_FOUND:
        return "NOT_FOUND";
    case AppErrorCode::UNAVAILABLE:
        return "UNAVAILABLE";
    case AppErrorCode::INVALID_ARGUMENT:
        return "INVALID_ARGUMENT";
    case AppErrorCode::INTERNAL_ERROR:
        return "INTERNAL_ERROR";
    }
    return "UNKNOWN_ERROR";
}

struct AppError {
    AppErrorCode code{AppErrorCode::OK};
    std::string message;
    std::string details;

    [[nodiscard]]
    bool IsOk() const noexcept {
        return code == AppErrorCode::OK;
    }

    [[nodiscard]]
    bool IsAuthError() const noexcept {
        return code == AppErrorCode::UNAUTHENTICATED;
    }

    [[nodiscard]]
    bool IsPermissionDenied() const noexcept {
        return code == AppErrorCode::PERMISSION_DENIED;
    }

    [[nodiscard]]
    bool IsNotFound() const noexcept {
        return code == AppErrorCode::NOT_FOUND;
    }

    [[nodiscard]]
    bool IsUnavailable() const noexcept {
        return code == AppErrorCode::UNAVAILABLE;
    }

    [[nodiscard]]
    std::string ToString() const {
        if (IsOk()) {
            return "OK";
        }
        std::ostringstream oss;
        oss << "[" << ErrorCodeToString(code) << "] " << message;
        if (!details.empty()) {
            oss << " (" << details << ")";
        }
        return oss.str();
    }

    bool operator==(const AppError& other) const = default;
};

template <typename T>
class Result {
private:
    std::variant<T, AppError> _data;

public:
    explicit Result(T value) : _data(std::move(value)) {}
    explicit Result(AppError error) : _data(std::move(error)) {}

    [[nodiscard]]
    bool HasValue() const noexcept {
        return std::holds_alternative<T>(_data);
    }

    template <typename OkFn, typename ErrFn>
        requires std::invocable<OkFn, T&> &&
                 std::invocable<ErrFn, const AppError&> &&
                 std::same_as<std::invoke_result_t<OkFn, T&>,
                              std::invoke_result_t<ErrFn, const AppError&>>
    constexpr decltype(auto) Match(OkFn&& okFn, ErrFn&& errFn) {
        if (HasValue()) {
            return std::invoke(std::forward<OkFn>(okFn), Value());
        }

        return std::invoke(std::forward<ErrFn>(errFn), Error());
    }

    template <typename Fn>
        requires std::invocable<Fn, T&>
    Result& OnValue(Fn&& fn) {
        if (HasValue()) {
            std::invoke(std::forward<Fn>(fn), Value());
        }

        return *this;
    }

    template <typename Fn>
        requires std::invocable<Fn, const AppError&>
    Result& OnError(Fn&& fn) {
        if (!HasValue()) {
            std::invoke(std::forward<Fn>(fn), Error());
        }

        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return HasValue();
    }

    [[nodiscard]]
    const T& Value() const {
        return std::get<T>(_data);
    }

    [[nodiscard]]
    T& Value() {
        return std::get<T>(_data);
    }

    [[nodiscard]]
    const AppError& Error() const {
        return std::get<AppError>(_data);
    }

    [[nodiscard]]
    T ValueOr(T fallback) const {
        if (HasValue()) {
            return Value();
        }
        return fallback;
    }
};

template <>
class Result<void> {
private:
    AppError _error;

public:
    Result() : _error(AppError{}) {}
    explicit Result(AppError error) : _error(std::move(error)) {}

    [[nodiscard]]
    bool HasValue() const noexcept {
        return _error.IsOk();
    }

    [[nodiscard]]
    explicit operator bool() const noexcept {
        return HasValue();
    }

    [[nodiscard]]
    const AppError& Error() const noexcept {
        return _error;
    }
};

struct DetachedTask {
    struct promise_type {
        DetachedTask get_return_object() noexcept {
            return {};
        }

        std::suspend_never initial_suspend() noexcept {
            return {};
        }

        std::suspend_never final_suspend() noexcept {
            return {};
        }

        void return_void() noexcept {}

        void unhandled_exception() noexcept {
            std::terminate();
        }
    };
};
} // namespace Aquarium::Common
