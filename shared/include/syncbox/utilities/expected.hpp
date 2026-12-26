#pragma once

/// A single alias for the project's fallible-return type.
///
/// The project targets C++20 (ADR-001), where std::expected is not available;
/// it arrived in C++23. tl::expected is an API-compatible implementation of
/// the same proposal, so switching to the standard type later means changing
/// only this header.
///
/// Prefer Expected over exceptions for errors a caller is expected to handle,
/// such as an invalid path or an unreadable file. Exceptions remain for
/// programming errors and unrecoverable conditions.

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
namespace syncbox {
template <typename T, typename E>
using Expected = std::expected<T, E>;
template <typename E>
using Unexpected = std::unexpected<E>;
}  // namespace syncbox
#else
#include <tl/expected.hpp>
namespace syncbox {
template <typename T, typename E>
using Expected = tl::expected<T, E>;
template <typename E>
using Unexpected = tl::unexpected<E>;
}  // namespace syncbox
#endif
