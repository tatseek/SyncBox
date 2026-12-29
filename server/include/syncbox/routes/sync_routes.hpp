#pragma once

/// @file
/// The change feed and metadata commits (spec 15.3, 15.5).

#include <memory>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/sync/sync_service.hpp"

namespace syncbox::routes {

/// Registers:
///   GET    /api/v1/sync/changes?sync_root_id=&cursor=&limit=
///   POST   /api/v1/sync/ack
///   POST   /api/v1/sync/commit
///   GET    /api/v1/files?sync_root_id=
///   GET    /api/v1/files/{fileId}
///   GET    /api/v1/files/{fileId}/versions
///   POST   /api/v1/files/{fileId}/restore
///   DELETE /api/v1/files/{fileId}
///
/// `/sync/commit` carries renames and deletions. A content change is not
/// here: it needs bytes transferred first, so it commits through the upload
/// path instead (spec 15.4).
///
/// The WebSocket at `/events` is not implemented. It is an optimisation over
/// polling this feed, not a second source of truth (spec 15.8), so the
/// client works without it.
void register_sync_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                          std::shared_ptr<sync::SyncService> sync);

}  // namespace syncbox::routes
