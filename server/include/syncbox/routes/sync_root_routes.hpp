#pragma once

/// @file
/// Synchronization roots (FR-03).
///
/// The spec's endpoint table (15.1-15.5) never lists these, because every
/// table in it assumes a root already exists. One has to be creatable before
/// a single file can be uploaded, so the two endpoints that make that
/// possible live here; the richer folder management FR-03 describes belongs
/// with the sync engine.

#include <memory>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/db/connection_pool.hpp"
#include "syncbox/http/router.hpp"

namespace syncbox::routes {

/// Registers:
///   POST /api/v1/sync-roots
///   GET  /api/v1/sync-roots
void register_sync_root_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                               std::shared_ptr<db::ConnectionPool> pool);

}  // namespace syncbox::routes
