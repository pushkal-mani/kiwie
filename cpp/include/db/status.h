#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <variant>

namespace db {

enum class ErrorCode : uint8_t {
  kOk = 0,
  kNotFound,
  kInvalidArgument,
  kIOError,
  kChecksumMismatch,
  kCorruption,
  kIncompleteRecord,
  kOutOfRange,
  kAlreadyExists,
  kResourceExhausted,
  kInternal
};

struct Error {
  ErrorCode code;
  std::string message;
};

template <typename T>
class Result {
public:
  Result(T value) : value_(std::move(value)) {}
  explicit Result(Error e) : value_(std::move(e)) {}

  bool ok() const { return value_.index() == 0; }
  const T& value() const { return std::get<0>(value_); }
  T& value() { return std::get<0>(value_); }
  const Error& error() const { return std::get<1>(value_); }

private:
  std::variant<T, Error> value_;
};

template <>
class Result<void> {
public:
  Result() : error_{ErrorCode::kOk, {}} {}
  explicit Result(Error e) : error_(std::move(e)) {}

  bool ok() const { return error_.code == ErrorCode::kOk; }
  const Error& error() const { return error_; }

private:
  Error error_;
};

using Status = Result<void>;

}  // namespace db