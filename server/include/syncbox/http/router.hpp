#pragma once

/// @file
/// Path-pattern routing, with no dependency on the transport.
///
/// Patterns are literal segments and `{name}` placeholders:
///
/// ```
/// /api/v1/files/{fileId}/versions/{versionId}
/// ```
///
/// A placeholder matches exactly one segment and never spans a `/`, so a
/// path parameter cannot smuggle extra segments into a route.

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/http/http_types.hpp"
#include "syncbox/http/problem.hpp"

namespace syncbox::http {

/// A route handler. Throwing HttpError is the way to abort with a status;
/// any other exception becomes a 500 and is logged, never returned.
using Handler = std::function<Response(const Request&)>;

class Router {
public:
    /// Registers @p handler. Throws std::invalid_argument when the pattern is
    /// malformed, or when it would be ambiguous with one already registered.
    ///
    /// Both are programming errors, so they are raised at wiring time: a route
    /// table that cannot say which handler owns a path should stop the server
    /// at startup, not pick one at random on the first request.
    Router& add(Method method, std::string_view pattern, Handler handler);

    Router& get(std::string_view pattern, Handler handler);
    Router& post(std::string_view pattern, Handler handler);
    Router& put(std::string_view pattern, Handler handler);
    Router& patch(std::string_view pattern, Handler handler);
    Router& del(std::string_view pattern, Handler handler);

    enum class Outcome { Matched, MethodNotAllowed, NotFound };

    struct MatchResult {
        Outcome outcome{Outcome::NotFound};
        const Handler* handler{nullptr};
        std::map<std::string, std::string> params;
        std::string allow;  ///< Comma-separated methods, set when the path matched.
    };

    /// Finds the handler for @p method and @p path.
    ///
    /// A literal segment outranks a placeholder, so `/files/search` wins over
    /// `/files/{fileId}` no matter which was registered first.
    ///
    /// HEAD falls back to the GET route when no HEAD route exists; the caller
    /// is responsible for discarding the body.
    [[nodiscard]] MatchResult match(Method method, std::string_view path) const;

    /// Matches, invokes, and converts a failure into a Problem response.
    ///
    /// Fills `request.params` on the way in. Answers OPTIONS automatically for
    /// any path that matched, with an `Allow` header.
    [[nodiscard]] Response dispatch(Request& request) const;

    /// Every registered route as "METHOD /pattern", sorted. For startup logs.
    [[nodiscard]] std::vector<std::string> routes() const;

    [[nodiscard]] std::size_t size() const noexcept { return routes_.size(); }

private:
    struct Segment {
        std::string text;      ///< Literal text, or the parameter name.
        bool is_parameter{false};
    };

    struct Route {
        Method method{Method::Get};
        std::string pattern;
        std::vector<Segment> segments;
        Handler handler;
    };

    std::vector<Route> routes_;
};

}  // namespace syncbox::http
