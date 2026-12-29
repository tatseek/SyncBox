#include "syncbox/http/router.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

#include <spdlog/spdlog.h>

#include "syncbox/http/url.hpp"

namespace syncbox::http {
namespace {

[[noreturn]] void reject(std::string_view pattern, std::string_view why) {
    throw std::invalid_argument("invalid route pattern '" + std::string{pattern} +
                                "': " + std::string{why});
}

}  // namespace

Router& Router::add(Method method, std::string_view pattern, Handler handler) {
    if (!handler) reject(pattern, "handler is empty");
    if (pattern.empty() || pattern.front() != '/') reject(pattern, "must begin with '/'");
    if (pattern.find('?') != std::string_view::npos) {
        reject(pattern, "must not contain a query string");
    }

    std::vector<Segment> segments;
    std::set<std::string> parameter_names;

    for (const auto& raw : split_path(pattern)) {
        const bool opens = raw.front() == '{';
        const bool closes = raw.back() == '}';

        if (opens != closes) reject(pattern, "unbalanced braces in segment '" + raw + "'");

        if (opens) {
            std::string name = raw.substr(1, raw.size() - 2);
            if (name.empty()) reject(pattern, "empty parameter name");
            if (name.find('{') != std::string::npos || name.find('}') != std::string::npos) {
                reject(pattern, "nested braces in '" + raw + "'");
            }
            if (!parameter_names.insert(name).second) {
                reject(pattern, "duplicate parameter '" + name + "'");
            }
            segments.push_back(Segment{std::move(name), true});
        } else {
            if (raw.find('{') != std::string::npos || raw.find('}') != std::string::npos) {
                reject(pattern, "brace inside literal segment '" + raw + "'");
            }
            segments.push_back(Segment{raw, false});
        }
    }

    // Two routes are ambiguous when, for the same method, every segment is
    // either the same literal or a placeholder on both sides: no path could
    // tell them apart. Registering both is a wiring mistake.
    for (const auto& existing : routes_) {
        if (existing.method != method) continue;
        if (existing.segments.size() != segments.size()) continue;

        const bool indistinguishable =
            std::equal(existing.segments.begin(), existing.segments.end(), segments.begin(),
                       [](const Segment& a, const Segment& b) {
                           if (a.is_parameter != b.is_parameter) return false;
                           return a.is_parameter || a.text == b.text;
                       });

        if (indistinguishable) {
            reject(pattern, "is ambiguous with already-registered '" + existing.pattern + "'");
        }
    }

    routes_.push_back(Route{method, std::string{pattern}, std::move(segments), std::move(handler)});
    return *this;
}

Router& Router::get(std::string_view p, Handler h) { return add(Method::Get, p, std::move(h)); }
Router& Router::post(std::string_view p, Handler h) { return add(Method::Post, p, std::move(h)); }
Router& Router::put(std::string_view p, Handler h) { return add(Method::Put, p, std::move(h)); }
Router& Router::patch(std::string_view p, Handler h) { return add(Method::Patch, p, std::move(h)); }
Router& Router::del(std::string_view p, Handler h) { return add(Method::Delete, p, std::move(h)); }

Router::MatchResult Router::match(Method method, std::string_view path) const {
    const std::vector<std::string> segments = split_path(path);

    // Every route whose shape fits the path, regardless of method. Needed in
    // full because a 405 has to list the methods the path does support.
    std::vector<const Route*> path_matches;
    for (const auto& route : routes_) {
        if (route.segments.size() != segments.size()) continue;

        bool fits = true;
        for (std::size_t i = 0; i < segments.size(); ++i) {
            const Segment& s = route.segments[i];
            if (!s.is_parameter && s.text != segments[i]) {
                fits = false;
                break;
            }
            // An empty capture cannot happen: split_path drops empty segments.
        }
        if (fits) path_matches.push_back(&route);
    }

    if (path_matches.empty()) return MatchResult{Outcome::NotFound, nullptr, {}, {}};

    std::set<std::string> allowed;
    for (const auto* route : path_matches) allowed.insert(std::string{to_string(route->method)});

    std::string allow;
    for (const auto& m : allowed) {
        if (!allow.empty()) allow += ", ";
        allow += m;
    }

    // HEAD is served by the GET route when no HEAD route exists; the caller
    // discards the body. Without this every GET would need a HEAD twin.
    auto pick = [&](Method wanted) -> const Route* {
        const Route* best = nullptr;
        for (const auto* route : path_matches) {
            if (route->method != wanted) continue;
            if (best == nullptr) {
                best = route;
                continue;
            }

            // More literal segments, scanned left to right, wins.
            for (std::size_t i = 0; i < route->segments.size(); ++i) {
                const bool a = !best->segments[i].is_parameter;
                const bool b = !route->segments[i].is_parameter;
                if (a == b) continue;
                if (b) best = route;
                break;
            }
        }
        return best;
    };

    const Route* chosen = pick(method);
    if (chosen == nullptr && method == Method::Head) chosen = pick(Method::Get);

    if (chosen == nullptr) {
        return MatchResult{Outcome::MethodNotAllowed, nullptr, {}, std::move(allow)};
    }

    std::map<std::string, std::string> params;
    for (std::size_t i = 0; i < chosen->segments.size(); ++i) {
        if (chosen->segments[i].is_parameter) params[chosen->segments[i].text] = segments[i];
    }

    return MatchResult{Outcome::Matched, &chosen->handler, std::move(params), std::move(allow)};
}

Response Router::dispatch(Request& request) const {
    MatchResult result = match(request.method, request.path);

    if (result.outcome == Outcome::NotFound) {
        return not_found("No route for " + std::string{to_string(request.method)} + " " +
                         request.path)
            .to_response(request.request_id);
    }

    // An OPTIONS with no handler of its own is answered from the route table.
    if (result.outcome == Outcome::MethodNotAllowed && request.method == Method::Options) {
        Response response = Response::no_content();
        response.with_header("Allow", result.allow + ", OPTIONS");
        return response;
    }

    if (result.outcome == Outcome::MethodNotAllowed) {
        return method_not_allowed(result.allow)
            .to_response(request.request_id)
            .with_header("Allow", result.allow);
    }

    request.params = std::move(result.params);

    try {
        return (*result.handler)(request);
    } catch (const HttpError& e) {
        return e.problem().to_response(request.request_id);
    } catch (const std::exception& e) {
        // The detail goes to the log, never to the client (spec 16.4).
        spdlog::error("[{}] unhandled exception in {} {}: {}", request.request_id,
                      to_string(request.method), request.path, e.what());
        return internal_error().to_response(request.request_id);
    } catch (...) {
        spdlog::error("[{}] unhandled non-standard exception in {} {}", request.request_id,
                      to_string(request.method), request.path);
        return internal_error().to_response(request.request_id);
    }
}

std::vector<std::string> Router::routes() const {
    std::vector<std::string> out;
    out.reserve(routes_.size());
    for (const auto& route : routes_) {
        out.push_back(std::string{to_string(route.method)} + " " + route.pattern);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace syncbox::http
