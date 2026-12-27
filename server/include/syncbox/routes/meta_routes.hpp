#pragma once

/// @file
/// Operational endpoints: liveness, readiness and build identity.
///
/// These carry no authentication because an orchestrator has to reach them
/// before any credential exists, so they must not disclose anything a
/// prospective attacker could use: no configuration, no dependency hostnames,
/// no error detail from a failed readiness check.

#include <functional>

#include "syncbox/http/router.hpp"

namespace syncbox::routes {

struct MetaOptions {
    /// Returns true when the server can serve real traffic. The default says
    /// yes because there is nothing to depend on yet; M3 replaces it with a
    /// database ping so a server with no database reports 503 instead of
    /// accepting work it cannot complete.
    std::function<bool()> is_ready = [] { return true; };
};

/// Registers:
///   GET /healthz               liveness: is the process up at all
///   GET /readyz                readiness: 200 or 503 from `is_ready`
///   GET /api/v1/meta/version   build identity
void register_meta_routes(http::Router& router, MetaOptions options = {});

}  // namespace syncbox::routes
