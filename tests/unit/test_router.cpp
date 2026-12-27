#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "syncbox/http/problem.hpp"
#include "syncbox/http/router.hpp"

using syncbox::http::HttpError;
using syncbox::http::Method;
using syncbox::http::Request;
using syncbox::http::Response;
using syncbox::http::Router;

namespace {

Response ok(std::string body) { return Response::text(200, std::move(body)); }

Request make_request(Method method, std::string path) {
    Request r;
    r.method = method;
    r.path = std::move(path);
    r.request_id = "test-request-id";
    return r;
}

}  // namespace

TEST(Router, MatchesLiteralRoute) {
    Router router;
    router.get("/healthz", [](const Request&) { return ok("alive"); });

    auto request = make_request(Method::Get, "/healthz");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "alive");
}

TEST(Router, CapturesPathParameters) {
    Router router;
    router.get("/files/{fileId}/versions/{versionId}", [](const Request& r) {
        return ok(r.param("fileId").value_or("?") + "/" + r.param("versionId").value_or("?"));
    });

    auto request = make_request(Method::Get, "/files/abc/versions/42");
    EXPECT_EQ(router.dispatch(request).body, "abc/42");
    EXPECT_EQ(request.params.at("fileId"), "abc");
    EXPECT_EQ(request.params.at("versionId"), "42");
}

TEST(Router, LiteralSegmentBeatsParameter) {
    Router router;
    router.get("/files/{fileId}", [](const Request&) { return ok("by-id"); });
    router.get("/files/search", [](const Request&) { return ok("search"); });

    auto specific = make_request(Method::Get, "/files/search");
    EXPECT_EQ(router.dispatch(specific).body, "search");

    auto generic = make_request(Method::Get, "/files/other");
    EXPECT_EQ(router.dispatch(generic).body, "by-id");
}

TEST(Router, LiteralWinsRegardlessOfRegistrationOrder) {
    Router reversed;
    reversed.get("/files/search", [](const Request&) { return ok("search"); });
    reversed.get("/files/{fileId}", [](const Request&) { return ok("by-id"); });

    auto request = make_request(Method::Get, "/files/search");
    EXPECT_EQ(reversed.dispatch(request).body, "search");
}

TEST(Router, UnknownPathIs404) {
    Router router;
    router.get("/healthz", [](const Request&) { return ok("alive"); });

    auto request = make_request(Method::Get, "/nope");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(nlohmann::json::parse(response.body)["error"]["code"], "not_found");
}

TEST(Router, WrongMethodOnKnownPathIs405WithAllow) {
    Router router;
    router.get("/devices", [](const Request&) { return ok("list"); });
    router.post("/devices", [](const Request&) { return ok("create"); });

    auto request = make_request(Method::Delete, "/devices");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.status, 405);
    ASSERT_TRUE(response.headers.count("Allow"));
    EXPECT_EQ(response.headers.at("Allow"), "GET, POST");
}

TEST(Router, AllowHeaderIsLookedUpCaseInsensitively) {
    Router router;
    router.get("/x", [](const Request&) { return ok("x"); });

    auto request = make_request(Method::Post, "/x");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.headers.at("allow"), "GET");
    EXPECT_EQ(response.headers.at("ALLOW"), "GET");
}

TEST(Router, HeadFallsBackToGet) {
    Router router;
    router.get("/healthz", [](const Request&) { return ok("alive"); });

    auto request = make_request(Method::Head, "/healthz");
    const Response response = router.dispatch(request);

    // The router returns the GET response; discarding the body is the
    // transport's job, which is why the body is still present here.
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "alive");
}

TEST(Router, ExplicitHeadRouteWinsOverGetFallback) {
    Router router;
    router.get("/x", [](const Request&) { return ok("get"); });
    router.add(Method::Head, "/x", [](const Request&) { return ok("head"); });

    auto request = make_request(Method::Head, "/x");
    EXPECT_EQ(router.dispatch(request).body, "head");
}

TEST(Router, OptionsIsAnsweredFromTheRouteTable) {
    Router router;
    router.get("/devices", [](const Request&) { return ok("list"); });
    router.post("/devices", [](const Request&) { return ok("create"); });

    auto request = make_request(Method::Options, "/devices");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.status, 204);
    EXPECT_EQ(response.headers.at("Allow"), "GET, POST, OPTIONS");
    EXPECT_TRUE(response.body.empty());
}

TEST(Router, OptionsOnUnknownPathIsStill404) {
    Router router;
    router.get("/devices", [](const Request&) { return ok("list"); });

    auto request = make_request(Method::Options, "/nothing");
    EXPECT_EQ(router.dispatch(request).status, 404);
}

TEST(Router, TrailingSlashIsIgnored) {
    Router router;
    router.get("/devices", [](const Request&) { return ok("list"); });

    auto with_slash = make_request(Method::Get, "/devices/");
    EXPECT_EQ(router.dispatch(with_slash).status, 200);
}

TEST(Router, RootPathIsRoutable) {
    Router router;
    router.get("/", [](const Request&) { return ok("root"); });

    auto request = make_request(Method::Get, "/");
    EXPECT_EQ(router.dispatch(request).body, "root");
}

TEST(Router, ParameterNeverSpansASlash) {
    Router router;
    router.get("/files/{fileId}", [](const Request&) { return ok("one"); });

    // Two segments cannot collapse into one parameter.
    auto request = make_request(Method::Get, "/files/a/b");
    EXPECT_EQ(router.dispatch(request).status, 404);
}

TEST(Router, SegmentCountMustMatchExactly) {
    Router router;
    router.get("/a/{x}/c", [](const Request&) { return ok("hit"); });

    auto too_short = make_request(Method::Get, "/a/b");
    EXPECT_EQ(router.dispatch(too_short).status, 404);

    auto too_long = make_request(Method::Get, "/a/b/c/d");
    EXPECT_EQ(router.dispatch(too_long).status, 404);
}

TEST(Router, HttpErrorFromHandlerBecomesItsStatus) {
    Router router;
    router.get("/x", [](const Request&) -> Response {
        throw HttpError{syncbox::http::conflict("version is stale")};
    });

    auto request = make_request(Method::Get, "/x");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.status, 409);
    const auto body = nlohmann::json::parse(response.body);
    EXPECT_EQ(body["error"]["code"], "conflict");
    EXPECT_EQ(body["error"]["message"], "version is stale");
}

TEST(Router, UnexpectedExceptionBecomes500WithoutLeakingDetail) {
    Router router;
    router.get("/x", [](const Request&) -> Response {
        throw std::runtime_error("connection to 10.0.0.5 failed: password=hunter2");
    });

    auto request = make_request(Method::Get, "/x");
    const Response response = router.dispatch(request);

    EXPECT_EQ(response.status, 500);
    // The internal detail must not reach the client (spec 16.4).
    EXPECT_EQ(response.body.find("hunter2"), std::string::npos);
    EXPECT_EQ(response.body.find("10.0.0.5"), std::string::npos);
}

TEST(Router, ErrorBodyCarriesTheRequestId) {
    Router router;
    auto request = make_request(Method::Get, "/missing");
    const Response response = router.dispatch(request);

    EXPECT_EQ(nlohmann::json::parse(response.body)["error"]["request_id"], "test-request-id");
}

TEST(Router, RejectsPatternWithoutLeadingSlash) {
    Router router;
    EXPECT_THROW(router.get("healthz", [](const Request&) { return ok("x"); }),
                 std::invalid_argument);
}

TEST(Router, RejectsUnbalancedBraces) {
    Router router;
    EXPECT_THROW(router.get("/files/{id", [](const Request&) { return ok("x"); }),
                 std::invalid_argument);
    EXPECT_THROW(router.get("/files/id}", [](const Request&) { return ok("x"); }),
                 std::invalid_argument);
}

TEST(Router, RejectsEmptyParameterName) {
    Router router;
    EXPECT_THROW(router.get("/files/{}", [](const Request&) { return ok("x"); }),
                 std::invalid_argument);
}

TEST(Router, RejectsDuplicateParameterName) {
    Router router;
    EXPECT_THROW(router.get("/a/{id}/b/{id}", [](const Request&) { return ok("x"); }),
                 std::invalid_argument);
}

TEST(Router, RejectsAmbiguousRoutes) {
    Router router;
    router.get("/files/{fileId}", [](const Request&) { return ok("a"); });

    // A differently-named parameter in the same position is still ambiguous:
    // no request could say which was meant.
    EXPECT_THROW(router.get("/files/{otherId}", [](const Request&) { return ok("b"); }),
                 std::invalid_argument);
    EXPECT_THROW(router.get("/files/{fileId}", [](const Request&) { return ok("b"); }),
                 std::invalid_argument);
}

TEST(Router, SamePatternOnDifferentMethodsIsFine) {
    Router router;
    router.get("/devices", [](const Request&) { return ok("list"); });
    EXPECT_NO_THROW(router.post("/devices", [](const Request&) { return ok("create"); }));
    EXPECT_NO_THROW(router.del("/devices", [](const Request&) { return ok("delete"); }));
}

TEST(Router, RejectsEmptyHandler) {
    Router router;
    EXPECT_THROW(router.get("/x", nullptr), std::invalid_argument);
}

TEST(Router, RejectsQueryStringInPattern) {
    Router router;
    EXPECT_THROW(router.get("/x?a=1", [](const Request&) { return ok("x"); }),
                 std::invalid_argument);
}

TEST(Router, RoutesAreListedSorted) {
    Router router;
    router.post("/devices", [](const Request&) { return ok("x"); });
    router.get("/healthz", [](const Request&) { return ok("x"); });
    router.get("/devices", [](const Request&) { return ok("x"); });

    const std::vector<std::string> expected{"GET /devices", "GET /healthz", "POST /devices"};
    EXPECT_EQ(router.routes(), expected);
    EXPECT_EQ(router.size(), 3u);
}
