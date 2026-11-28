#pragma once

#include <stdexcept>
#include <string>

namespace tarn {

// All recoverable failures in tarn are reported with this exception type.
class Error : public std::runtime_error {
public:
    explicit Error(const std::string& msg) : std::runtime_error(msg) {}
};

// Raised when on-disk data fails a checksum or structural check.
class CorruptionError : public Error {
public:
    explicit CorruptionError(const std::string& msg) : Error("corruption: " + msg) {}
};

}  // namespace tarn
