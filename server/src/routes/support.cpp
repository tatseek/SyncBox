#include "syncbox/routes/support.hpp"

namespace syncbox::routes {

nlohmann::json parse_json_object(const http::Request& request) {
    if (request.body.empty()) {
        throw http::HttpError{http::bad_request("a JSON body is required")};
    }

    auto parsed = nlohmann::json::parse(request.body, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded()) {
        throw http::HttpError{http::bad_request("body is not valid JSON")};
    }
    if (!parsed.is_object()) {
        throw http::HttpError{http::bad_request("body must be a JSON object")};
    }
    return parsed;
}

std::string require_string(const nlohmann::json& body, std::string_view field,
                           std::size_t max_length) {
    const std::string key{field};

    if (!body.contains(key)) {
        throw http::HttpError{http::unprocessable(
            "missing required field", nlohmann::json{{"field", key}})};
    }
    if (!body[key].is_string()) {
        throw http::HttpError{http::unprocessable(
            "field must be a string", nlohmann::json{{"field", key}})};
    }

    std::string value = body[key].get<std::string>();
    if (value.empty()) {
        throw http::HttpError{http::unprocessable(
            "field must not be empty", nlohmann::json{{"field", key}})};
    }
    if (value.size() > max_length) {
        throw http::HttpError{http::unprocessable(
            "field is too long", nlohmann::json{{"field", key}, {"max_length", max_length}})};
    }
    return value;
}

std::string optional_string(const nlohmann::json& body, std::string_view field,
                            std::string fallback, std::size_t max_length) {
    const std::string key{field};
    if (!body.contains(key) || body[key].is_null()) return fallback;
    return require_string(body, field, max_length);
}

http::Problem to_problem(auth::AuthFailure failure) {
    switch (failure) {
        case auth::AuthFailure::InvalidCredentials:
            // One message for a wrong address and a wrong password alike.
            return http::unauthorized("email or password is incorrect");
        case auth::AuthFailure::EmailTaken:
            return http::conflict("that email is already registered");
        case auth::AuthFailure::WeakPassword:
            return http::unprocessable("password does not meet the minimum length");
        case auth::AuthFailure::InvalidEmail:
            return http::unprocessable("that does not look like an email address");
        case auth::AuthFailure::TokenInvalid:
            return http::unauthorized("the token is not valid");
        case auth::AuthFailure::TokenExpired:
            return http::unauthorized("the token has expired");
        case auth::AuthFailure::TokenReused:
            // Said plainly: the user needs to know a credential leaked, and
            // that their device was signed out as a result.
            return http::unauthorized(
                "this token was already used; every session for the device has been revoked");
        case auth::AuthFailure::DeviceRevoked:
            return http::unauthorized("this device has been revoked");
        case auth::AuthFailure::NotAuthenticated:
            return http::unauthorized("authentication is required");
        case auth::AuthFailure::Internal:
            return http::internal_error();
    }
    return http::internal_error();
}

auth::Principal require_auth(auth::AuthService& service, const http::Request& request) {
    const std::string* header = request.header("Authorization");
    if (header == nullptr) {
        throw http::HttpError{http::unauthorized("authentication is required")};
    }

    const auto token = auth::AuthService::parse_bearer(*header);
    if (!token) {
        throw http::HttpError{http::unauthorized("expected an Authorization: Bearer header")};
    }

    auto principal = service.authenticate(*token);
    if (!principal) throw http::HttpError{to_problem(principal.error())};

    return *principal;
}

}  // namespace syncbox::routes
