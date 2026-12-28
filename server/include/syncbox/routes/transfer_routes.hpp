#pragma once

/// @file
/// Upload and download endpoints (spec 15.4).

#include <memory>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"
#include "syncbox/transfer/upload_service.hpp"

namespace syncbox::routes {

/// Registers:
///   POST   /api/v1/uploads
///   GET    /api/v1/uploads/{sessionId}
///   PUT    /api/v1/uploads/{sessionId}/chunks/{index}
///   POST   /api/v1/uploads/{sessionId}/complete
///   DELETE /api/v1/uploads/{sessionId}
///   GET    /api/v1/downloads/{versionId}
void register_transfer_routes(http::Router& router, std::shared_ptr<auth::AuthService> auth,
                              std::shared_ptr<transfer::UploadService> uploads);

}  // namespace syncbox::routes
