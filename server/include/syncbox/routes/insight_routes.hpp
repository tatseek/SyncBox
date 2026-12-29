#pragma once

/// @file
/// The endpoints the dashboard reads (FR-08, spec 20).

#include <memory>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/insight/insight_service.hpp"

namespace syncbox::routes {

/// Registers:
///   GET    /api/v1/overview
///   GET    /api/v1/activity?sync_root_id=&limit=&before_at=&before_root=&before_seq=
///   GET    /api/v1/errors?include_resolved=&limit=
///   POST   /api/v1/errors
///   DELETE /api/v1/errors/{errorId}
///   DELETE /api/v1/errors
///
/// `POST /errors` carries both directions: a report of a failure and, with
/// `"status": "recovered"`, the news that the same operation has since
/// succeeded. One endpoint rather than two because the two bodies are
/// identical apart from that word -- the identity of an error is the same
/// whether you are opening it or closing it.
///
/// Resolving is DELETE rather than a POST to a sub-path. It is the removal
/// of something from the user's open list, and it keeps `{errorId}` from
/// having to be told apart from a verb in the same position.
void register_insight_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                             std::shared_ptr<insight::InsightService> insight);

}  // namespace syncbox::routes
