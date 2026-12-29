#pragma once

/// @file
/// What the dashboard reads: account totals, the activity feed, and the
/// errors clients report (FR-08, spec 20).
///
/// This is deliberately a separate service rather than more methods on
/// SyncService. Nothing here participates in the change-event ordering that
/// ADR-006 is careful about: every read is a snapshot taken for a human to
/// look at, and the one write -- an error report -- is not part of any
/// file's history. Keeping them apart means a dashboard query can never be
/// the reason a synchronization transaction holds a row lock.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/db/connection_pool.hpp"
#include "syncbox/db/repositories.hpp"
#include "syncbox/models/entities.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::insight {

enum class InsightFailure : std::uint8_t {
    NoSuchSyncRoot,  ///< Unknown, or owned by someone else -- one case, so ids cannot be probed.
    NoSuchError,
    InvalidCursor,
    Internal,
};

std::string_view to_string(InsightFailure failure);

/// Largest error page the service will return, whatever the caller asks.
inline constexpr int kMaxErrorLimit = 200;
inline constexpr int kDefaultErrorLimit = 50;

class InsightService {
public:
    explicit InsightService(std::shared_ptr<db::ConnectionPool> pool);
    ~InsightService();

    InsightService(const InsightService&) = delete;
    InsightService& operator=(const InsightService&) = delete;

    /// The overview page's numbers, taken in one snapshot.
    [[nodiscard]] Expected<db::insight::Summary, InsightFailure> summarize(
        std::string_view user_id);

    /// Recent changes across the account, newest first.
    ///
    /// @p sync_root_id narrows to one root and is checked for ownership;
    /// nullopt spans every root the user has.
    [[nodiscard]] Expected<db::insight::ActivityPage, InsightFailure> activity(
        std::string_view user_id, std::optional<std::string_view> sync_root_id,
        std::optional<db::insight::ActivityCursor> before, int limit);

    /// Records a failure a client hit, or bumps the open row describing it.
    ///
    /// The device is the caller's own, taken from the token rather than the
    /// body: a client must not be able to pin its failures on another
    /// device. The sync root, if given, is checked for ownership.
    [[nodiscard]] Expected<models::SyncError, InsightFailure> report(
        const db::sync_errors::Report& report);

    /// Closes the open error matching an operation that has now succeeded.
    /// Returns how many were closed: 0 or 1.
    [[nodiscard]] Expected<int, InsightFailure> clear(const db::sync_errors::Report& report);

    [[nodiscard]] Expected<std::vector<models::SyncError>, InsightFailure> list_errors(
        std::string_view user_id, bool include_resolved, int limit);

    /// Marks one error resolved. NoSuchError covers "already resolved" and
    /// "not yours" as well as "no such row".
    [[nodiscard]] Expected<models::SyncError, InsightFailure> resolve_error(
        std::string_view user_id, std::string_view error_id);

    /// Resolves every open error for the user. Returns how many.
    [[nodiscard]] Expected<int, InsightFailure> resolve_all_errors(std::string_view user_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace syncbox::insight
