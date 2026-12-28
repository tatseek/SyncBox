#pragma once

/// @file
/// Helpers shared by route handlers: body parsing and the authentication
/// guard.

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/http_types.hpp"
#include "syncbox/http/problem.hpp"

namespace syncbox::routes {

/// Parses a JSON object body, or throws HttpError with a 400.
///
/// Throwing rather than returning keeps handlers readable: the router turns
/// an HttpError into the right response, so there is no error branch to
/// thread through every field access.
[[nodiscard]] nlohmann::json parse_json_object(const http::Request& request);

/// Reads a required string field. Throws HttpError (422) when it is missing,
/// not a string, empty, or longer than @p max_length.
[[nodiscard]] std::string require_string(const nlohmann::json& body, std::string_view field,
                                         std::size_t max_length = 1024);

/// Reads an optional string field, or returns @p fallback.
[[nodiscard]] std::string optional_string(const nlohmann::json& body, std::string_view field,
                                          std::string fallback, std::size_t max_length = 1024);

/// Authenticates the request, or throws HttpError with 401.
///
/// The `WWW-Authenticate` header is set so a client can tell an
/// authentication failure from an authorization one without guessing.
[[nodiscard]] auth::Principal require_auth(auth::AuthService& service,
                                           const http::Request& request);

/// Maps an authentication failure to the status and code a client sees.
[[nodiscard]] http::Problem to_problem(auth::AuthFailure failure);

}  // namespace syncbox::routes
