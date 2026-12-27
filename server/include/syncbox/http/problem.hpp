#pragma once

/// @file
/// The single error shape every endpoint returns.
///
/// One shape, always, so a client never has to guess how a failure is encoded:
///
/// ```json
/// { "error": { "code": "not_found", "message": "No such file", "request_id": "a1b2..." } }
/// ```
///
/// `code` is the stable, machine-readable part and is safe to branch on.
/// `message` is for a human reading a log and may be reworded at any time.
/// Per spec 16.4 neither ever carries a secret, a credential, a stack trace or
/// an internal path: see `internal_error`, which deliberately discards detail.

#include <exception>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "syncbox/http/http_types.hpp"

namespace syncbox::http {

/// A failure that can be rendered as a response.
struct Problem {
    int status{500};
    std::string code{"internal_error"};
    std::string message;
    nlohmann::json details{nullptr};  ///< Optional, omitted from the body when null.

    /// Renders the response. @p request_id is echoed so a user reporting a
    /// failure can quote one token that finds the matching log line.
    [[nodiscard]] Response to_response(std::string_view request_id = {}) const;
};

/// Thrown by a handler to abort with a specific status. The dispatcher catches
/// it; any other exception becomes a 500 with its detail logged, not returned.
class HttpError : public std::exception {
public:
    explicit HttpError(Problem problem) : problem_(std::move(problem)) {}

    [[nodiscard]] const Problem& problem() const noexcept { return problem_; }
    [[nodiscard]] const char* what() const noexcept override { return problem_.message.c_str(); }

private:
    Problem problem_;
};

// --- Factories for the statuses this server actually emits -------------------

Problem bad_request(std::string message, nlohmann::json details = nullptr);
Problem unauthorized(std::string message = "Authentication required");
Problem forbidden(std::string message = "Not permitted");
Problem not_found(std::string message = "Resource not found");
Problem method_not_allowed(std::string allow);
Problem conflict(std::string message, nlohmann::json details = nullptr);
Problem payload_too_large(std::string message);
Problem unsupported_media_type(std::string message);
Problem unprocessable(std::string message, nlohmann::json details = nullptr);

/// The only error a caller may not describe. Whatever went wrong is logged
/// server-side; the client is told nothing beyond "it failed", because a
/// message built from an internal failure is exactly how paths, SQL and
/// library versions end up in someone else's logs.
Problem internal_error();

Problem not_implemented(std::string message = "Not implemented");

}  // namespace syncbox::http
