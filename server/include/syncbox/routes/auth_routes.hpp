#pragma once

/// @file
/// Authentication endpoints (spec 15.1).

#include <memory>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/http/router.hpp"

namespace syncbox::routes {

/// Registers:
///   POST /api/v1/auth/register
///   POST /api/v1/auth/login
///   POST /api/v1/auth/refresh
///   POST /api/v1/auth/logout
void register_auth_routes(http::Router& router, std::shared_ptr<auth::AuthService> service);

}  // namespace syncbox::routes
