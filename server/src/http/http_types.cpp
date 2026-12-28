#include "syncbox/http/http_types.hpp"

#include <algorithm>
#include <array>
#include <cctype>

namespace syncbox::http {

std::string_view to_string(Method method) {
    switch (method) {
        case Method::Get:     return "GET";
        case Method::Post:    return "POST";
        case Method::Put:     return "PUT";
        case Method::Patch:   return "PATCH";
        case Method::Delete:  return "DELETE";
        case Method::Head:    return "HEAD";
        case Method::Options: return "OPTIONS";
    }
    return "GET";
}

std::optional<Method> method_from_string(std::string_view name) {
    if (name == "GET")     return Method::Get;
    if (name == "POST")    return Method::Post;
    if (name == "PUT")     return Method::Put;
    if (name == "PATCH")   return Method::Patch;
    if (name == "DELETE")  return Method::Delete;
    if (name == "HEAD")    return Method::Head;
    if (name == "OPTIONS") return Method::Options;
    return std::nullopt;
}

const std::string* Request::header(std::string_view name) const {
    const auto it = headers.find(name);
    return it == headers.end() ? nullptr : &it->second;
}

std::optional<std::string> Request::query_value(std::string_view key) const {
    for (const auto& [k, v] : query) {
        if (k == key) return v;
    }
    return std::nullopt;
}

std::vector<std::string> Request::query_values(std::string_view key) const {
    std::vector<std::string> out;
    for (const auto& [k, v] : query) {
        if (k == key) out.push_back(v);
    }
    return out;
}

std::optional<std::string> Request::param(std::string_view name) const {
    const auto it = params.find(std::string{name});
    return it == params.end() ? std::nullopt : std::optional<std::string>{it->second};
}

Response Response::json(int status, const nlohmann::json& payload) {
    Response r;
    r.status = status;
    r.body = payload.dump();
    r.headers["Content-Type"] = "application/json; charset=utf-8";
    return r;
}

Response Response::text(int status, std::string body) {
    Response r;
    r.status = status;
    r.body = std::move(body);
    r.headers["Content-Type"] = "text/plain; charset=utf-8";
    return r;
}

Response Response::no_content() {
    Response r;
    r.status = 204;
    return r;
}

Response Response::file(int status, std::filesystem::path path, std::uint64_t size,
                        std::string content_type) {
    Response r;
    r.status = status;
    r.file_path = std::move(path);
    r.file_size = size;
    r.headers["Content-Type"] = std::move(content_type);
    // A download is content a user uploaded. Telling the browser not to
    // sniff it, and not to display it inline, keeps a stored HTML file from
    // running as a page on the server's origin.
    r.headers["X-Content-Type-Options"] = "nosniff";
    r.headers["Content-Disposition"] = "attachment";
    return r;
}

Response& Response::with_header(std::string name, std::string value) {
    headers[std::move(name)] = std::move(value);
    return *this;
}

std::string_view reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 412: return "Precondition Failed";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default:  return "Unknown";
    }
}

}  // namespace syncbox::http
