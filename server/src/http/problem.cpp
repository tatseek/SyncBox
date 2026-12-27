#include "syncbox/http/problem.hpp"

namespace syncbox::http {

Response Problem::to_response(std::string_view request_id) const {
    nlohmann::json error{
        {"code", code},
        {"message", message},
    };
    if (!details.is_null()) error["details"] = details;
    if (!request_id.empty()) error["request_id"] = std::string{request_id};

    return Response::json(status, nlohmann::json{{"error", std::move(error)}});
}

Problem bad_request(std::string message, nlohmann::json details) {
    return {400, "bad_request", std::move(message), std::move(details)};
}

Problem unauthorized(std::string message) {
    return {401, "unauthorized", std::move(message), nullptr};
}

Problem forbidden(std::string message) {
    return {403, "forbidden", std::move(message), nullptr};
}

Problem not_found(std::string message) {
    return {404, "not_found", std::move(message), nullptr};
}

Problem method_not_allowed(std::string allow) {
    return {405, "method_not_allowed", "Method not allowed for this resource",
            nlohmann::json{{"allow", std::move(allow)}}};
}

Problem conflict(std::string message, nlohmann::json details) {
    return {409, "conflict", std::move(message), std::move(details)};
}

Problem payload_too_large(std::string message) {
    return {413, "payload_too_large", std::move(message), nullptr};
}

Problem unsupported_media_type(std::string message) {
    return {415, "unsupported_media_type", std::move(message), nullptr};
}

Problem unprocessable(std::string message, nlohmann::json details) {
    return {422, "unprocessable", std::move(message), std::move(details)};
}

Problem internal_error() {
    return {500, "internal_error", "The server failed to handle this request", nullptr};
}

Problem not_implemented(std::string message) {
    return {501, "not_implemented", std::move(message), nullptr};
}

}  // namespace syncbox::http
