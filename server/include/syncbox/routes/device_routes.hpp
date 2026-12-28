#pragma once

/// @file
/// Device management endpoints (spec 15.2).

#include <memory>

#include "syncbox/auth/auth_service.hpp"
#include "syncbox/db/connection_pool.hpp"
#include "syncbox/http/router.hpp"

namespace syncbox::routes {

/// Registers:
///   GET    /api/v1/devices
///   DELETE /api/v1/devices/{deviceId}
///
/// Device creation is not here: a device is registered as part of login or
/// registration, because a device with no credential cannot do anything and
/// a separate endpoint would need one to call it.
void register_device_routes(http::Router& router, std::shared_ptr<auth::AuthService> service,
                            std::shared_ptr<db::ConnectionPool> pool);

}  // namespace syncbox::routes
