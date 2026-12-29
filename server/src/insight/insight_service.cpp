#include "syncbox/insight/insight_service.hpp"

#include <algorithm>
#include <utility>

#include <pqxx/pqxx>

#include "syncbox/models/uuid.hpp"

namespace syncbox::insight {
namespace {

InsightFailure from_db(const db::DbError& error) {
    switch (error.kind) {
        case db::DbErrorKind::NotFound: return InsightFailure::NoSuchError;
        default:                        return InsightFailure::Internal;
    }
}

}  // namespace

std::string_view to_string(InsightFailure failure) {
    switch (failure) {
        case InsightFailure::NoSuchSyncRoot: return "no_such_sync_root";
        case InsightFailure::NoSuchError:    return "no_such_error";
        case InsightFailure::InvalidCursor:  return "invalid_cursor";
        case InsightFailure::Internal:       return "internal";
    }
    return "internal";
}

// ---------------------------------------------------------------------------

struct InsightService::Impl {
    std::shared_ptr<db::ConnectionPool> pool;

    /// Proves a sync root belongs to the caller. "Not yours" and "does not
    /// exist" give the same answer, matching SyncService: a dashboard
    /// endpoint must not become the one place where root ids can be probed.
    Expected<void, InsightFailure> check_root(pqxx::work& tx, std::string_view user_id,
                                               std::string_view sync_root_id) const {
        auto root = db::sync_roots::find_by_id(tx, sync_root_id);
        if (!root) return Unexpected<InsightFailure>{InsightFailure::Internal};
        if (!*root || (*root)->user_id != user_id) {
            return Unexpected<InsightFailure>{InsightFailure::NoSuchSyncRoot};
        }
        return {};
    }
};

InsightService::InsightService(std::shared_ptr<db::ConnectionPool> pool)
    : impl_(std::make_unique<Impl>(Impl{std::move(pool)})) {}

InsightService::~InsightService() = default;

Expected<db::insight::Summary, InsightFailure> InsightService::summarize(
    std::string_view user_id) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    auto summary = db::insight::summarize(tx, user_id);
    if (!summary) return Unexpected<InsightFailure>{from_db(summary.error())};
    tx.commit();
    return *summary;
}

Expected<db::insight::ActivityPage, InsightFailure> InsightService::activity(
    std::string_view user_id, std::optional<std::string_view> sync_root_id,
    std::optional<db::insight::ActivityCursor> before, int limit) {
    if (before && (before->created_at_micros < 0 || before->event_seq < 0 ||
                   !is_uuid(before->sync_root_id))) {
        return Unexpected<InsightFailure>{InsightFailure::InvalidCursor};
    }

    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    if (sync_root_id) {
        auto owned = impl_->check_root(tx, user_id, *sync_root_id);
        if (!owned) return Unexpected<InsightFailure>{owned.error()};
    }

    auto page = db::insight::activity(tx, user_id, sync_root_id, std::move(before), limit);
    if (!page) return Unexpected<InsightFailure>{from_db(page.error())};
    tx.commit();
    return std::move(*page);
}

Expected<models::SyncError, InsightFailure> InsightService::report(
    const db::sync_errors::Report& report) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    // A report naming someone else's root would otherwise attach a row to
    // it, which is both wrong and a way to learn that the root exists.
    if (report.sync_root_id) {
        auto owned = impl_->check_root(tx, report.user_id, *report.sync_root_id);
        if (!owned) return Unexpected<InsightFailure>{owned.error()};
    }

    auto stored = db::sync_errors::report(tx, report);
    if (!stored) return Unexpected<InsightFailure>{from_db(stored.error())};
    tx.commit();
    return *stored;
}

Expected<int, InsightFailure> InsightService::clear(const db::sync_errors::Report& report) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    auto closed = db::sync_errors::resolve_matching(tx, report);
    if (!closed) return Unexpected<InsightFailure>{from_db(closed.error())};
    tx.commit();
    return *closed;
}

Expected<std::vector<models::SyncError>, InsightFailure> InsightService::list_errors(
    std::string_view user_id, bool include_resolved, int limit) {
    const int bounded = std::clamp(limit <= 0 ? kDefaultErrorLimit : limit, 1, kMaxErrorLimit);

    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    auto errors = db::sync_errors::list_for_user(tx, user_id, include_resolved, bounded);
    if (!errors) return Unexpected<InsightFailure>{from_db(errors.error())};
    tx.commit();
    return std::move(*errors);
}

Expected<models::SyncError, InsightFailure> InsightService::resolve_error(
    std::string_view user_id, std::string_view error_id) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    auto changed = db::sync_errors::resolve(tx, user_id, error_id);
    if (!changed) return Unexpected<InsightFailure>{from_db(changed.error())};
    if (!*changed) return Unexpected<InsightFailure>{InsightFailure::NoSuchError};

    // Read it back in the same transaction, so the caller is told the
    // resolved_at that was actually written rather than one this process
    // guessed from its own clock.
    auto stored = db::sync_errors::find_by_id(tx, error_id);
    if (!stored) return Unexpected<InsightFailure>{from_db(stored.error())};
    if (!*stored) return Unexpected<InsightFailure>{InsightFailure::NoSuchError};
    tx.commit();
    return **stored;
}

Expected<int, InsightFailure> InsightService::resolve_all_errors(std::string_view user_id) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<InsightFailure>{InsightFailure::Internal};
    pqxx::work tx{**lease};

    auto count = db::sync_errors::resolve_all(tx, user_id);
    if (!count) return Unexpected<InsightFailure>{from_db(count.error())};
    tx.commit();
    return *count;
}

}  // namespace syncbox::insight
