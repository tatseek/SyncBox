#include "syncbox/sync/sync_service.hpp"

#include <algorithm>
#include <utility>

#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/relative_path.hpp"
#include "syncbox/models/uuid.hpp"

namespace syncbox::sync {
namespace {

SyncFailure from_db(const db::DbError& error) {
    switch (error.kind) {
        case db::DbErrorKind::Conflict:  return SyncFailure::StalePath;
        case db::DbErrorKind::NotFound:  return SyncFailure::NoSuchFile;
        case db::DbErrorKind::Integrity: return SyncFailure::InvalidPath;
        default:                         return SyncFailure::Internal;
    }
}

}  // namespace

std::string_view to_string(SyncFailure failure) {
    switch (failure) {
        case SyncFailure::NoSuchSyncRoot: return "no_such_sync_root";
        case SyncFailure::NoSuchFile:     return "no_such_file";
        case SyncFailure::InvalidPath:    return "invalid_path";
        case SyncFailure::InvalidCursor:  return "invalid_cursor";
        case SyncFailure::StalePath:      return "stale_path";
        case SyncFailure::PathConflict:   return "path_conflict";
        case SyncFailure::NoSuchVersion:  return "no_such_version";
        case SyncFailure::AlreadyCurrent: return "already_current";
        case SyncFailure::Internal:       return "internal";
    }
    return "internal";
}

// ---------------------------------------------------------------------------

struct SyncService::Impl {
    std::shared_ptr<db::ConnectionPool> pool;

    /// Loads a sync root the caller owns. "Not yours" and "does not exist"
    /// give the same answer, so root ids cannot be probed.
    Expected<models::SyncRoot, SyncFailure> owned_root(pqxx::work& tx, std::string_view user_id,
                                                        std::string_view sync_root_id) const {
        auto root = db::sync_roots::find_by_id(tx, sync_root_id);
        if (!root) return Unexpected<SyncFailure>{from_db(root.error())};
        if (!*root || (*root)->user_id != user_id) {
            return Unexpected<SyncFailure>{SyncFailure::NoSuchSyncRoot};
        }
        return **root;
    }

    /// Loads a file and proves it belongs to the caller, by way of its root.
    /// A file id alone says nothing about ownership.
    Expected<std::pair<models::FileRecord, models::SyncRoot>, SyncFailure> owned_file(
        pqxx::work& tx, std::string_view user_id, std::string_view file_id) const {
        auto file = db::files::find_by_id(tx, file_id);
        if (!file) return Unexpected<SyncFailure>{from_db(file.error())};
        if (!*file) return Unexpected<SyncFailure>{SyncFailure::NoSuchFile};

        auto root = owned_root(tx, user_id, (*file)->sync_root_id);
        if (!root) return Unexpected<SyncFailure>{SyncFailure::NoSuchFile};

        return std::pair{**file, *root};
    }
};

// ---------------------------------------------------------------------------

SyncService::SyncService(std::shared_ptr<db::ConnectionPool> pool)
    : impl_(std::make_unique<Impl>(Impl{std::move(pool)})) {}

SyncService::~SyncService() = default;

Expected<ChangePage, SyncFailure> SyncService::changes_since(std::string_view user_id,
                                                              std::string_view device_id,
                                                              std::string_view sync_root_id,
                                                              std::int64_t cursor, int limit) {
    if (cursor < 0) return Unexpected<SyncFailure>{SyncFailure::InvalidCursor};

    const int bounded = std::clamp(limit <= 0 ? kDefaultChangeLimit : limit, 1, kMaxChangeLimit);

    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<SyncFailure>{SyncFailure::Internal};
    pqxx::work tx{**lease};

    auto root = impl_->owned_root(tx, user_id, sync_root_id);
    if (!root) return Unexpected<SyncFailure>{root.error()};

    // One extra row, so "there is more" is a fact rather than the guess that
    // a full page implies more -- which is wrong exactly when the last page
    // is full.
    auto events = db::change_events::after(tx, sync_root_id, cursor, bounded + 1);
    if (!events) return Unexpected<SyncFailure>{from_db(events.error())};

    auto stored = db::device_cursors::get(tx, device_id, sync_root_id);
    if (!stored) return Unexpected<SyncFailure>{from_db(stored.error())};
    tx.commit();

    ChangePage page;
    page.device_cursor = *stored;
    page.head = root->event_counter;
    page.has_more = events->size() > static_cast<std::size_t>(bounded);
    if (page.has_more) events->resize(static_cast<std::size_t>(bounded));

    page.events = std::move(*events);
    // Equal to the request's cursor when nothing came back, so polling an
    // idle root needs no special case on the client.
    page.next_cursor = page.events.empty() ? cursor : page.events.back().event_seq;
    return page;
}

Expected<std::int64_t, SyncFailure> SyncService::acknowledge(std::string_view user_id,
                                                              std::string_view device_id,
                                                              std::string_view sync_root_id,
                                                              std::int64_t cursor) {
    if (cursor < 0) return Unexpected<SyncFailure>{SyncFailure::InvalidCursor};

    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<SyncFailure>{SyncFailure::Internal};
    pqxx::work tx{**lease};

    auto root = impl_->owned_root(tx, user_id, sync_root_id);
    if (!root) return Unexpected<SyncFailure>{root.error()};

    // Acknowledging past the head would park the cursor beyond any event
    // that exists; later events would then be skipped outright.
    if (cursor > root->event_counter) {
        return Unexpected<SyncFailure>{SyncFailure::InvalidCursor};
    }

    auto advanced = db::device_cursors::advance(tx, device_id, sync_root_id, cursor);
    if (!advanced) return Unexpected<SyncFailure>{from_db(advanced.error())};

    auto now = db::device_cursors::get(tx, device_id, sync_root_id);
    if (!now) return Unexpected<SyncFailure>{from_db(now.error())};
    tx.commit();

    return *now;
}

// --- metadata commits -------------------------------------------------------

Expected<SyncService::CommitResult, SyncFailure> SyncService::rename(
    std::string_view user_id, std::string_view file_id, std::string_view new_path,
    std::int64_t expected_generation) {
    auto validated = models::RelativePath::make(new_path);
    if (!validated) return Unexpected<SyncFailure>{SyncFailure::InvalidPath};

    CommitResult result;
    SyncFailure failure = SyncFailure::Internal;
    bool mapped = false;

    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        result = CommitResult{};
        mapped = false;

        auto owned = impl_->owned_file(tx, user_id, file_id);
        if (!owned) {
            failure = owned.error();
            mapped = true;
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::NotFound, "no such file", {}}};
        }

        const auto& [file, root] = *owned;
        if (file.is_deleted) {
            failure = SyncFailure::NoSuchFile;
            mapped = true;
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::NotFound, "the file is deleted", {}}};
        }

        const std::string old_path = file.relative_path;

        auto moved = db::files::rename(tx, file.id, validated->display(), expected_generation);
        if (!moved) {
            // A unique-index violation and a generation mismatch are both
            // Conflict from the repository; they are different things to a
            // client, so they are told apart by the message.
            failure = moved.error().message.find("destination") != std::string::npos
                          ? SyncFailure::PathConflict
                          : SyncFailure::StalePath;
            mapped = true;
            return syncbox::Unexpected<db::DbError>{moved.error()};
        }

        auto reloaded = db::files::find_by_id(tx, file.id);
        if (!reloaded || !*reloaded) {
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::Query, "the renamed file vanished", {}}};
        }
        result.file = **reloaded;

        auto seq = db::sync_roots::allocate_event_seq(tx, root.id);
        if (!seq) return syncbox::Unexpected<db::DbError>{seq.error()};
        result.event_seq = *seq;

        models::ChangeEvent event;
        event.sync_root_id = root.id;
        event.event_seq = *seq;
        event.file_id = file.id;
        // No version_id: a rename changes no content, so it creates no
        // version and points at none (ADR-007).
        event.event_type = models::ChangeEventType::Rename;
        event.path = validated->display();
        event.old_path = old_path;

        auto appended = db::change_events::append(tx, event);
        if (!appended) return syncbox::Unexpected<db::DbError>{appended.error()};
        return {};
    });

    if (!committed) {
        if (mapped) return Unexpected<SyncFailure>{failure};
        spdlog::error("rename failed: {}", committed.error().message);
        return Unexpected<SyncFailure>{from_db(committed.error())};
    }
    return result;
}

Expected<SyncService::CommitResult, SyncFailure> SyncService::remove(std::string_view user_id,
                                                                      std::string_view file_id) {
    CommitResult result;
    SyncFailure failure = SyncFailure::Internal;
    bool mapped = false;

    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        result = CommitResult{};
        mapped = false;

        auto owned = impl_->owned_file(tx, user_id, file_id);
        if (!owned) {
            failure = owned.error();
            mapped = true;
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::NotFound, "no such file", {}}};
        }

        const auto& [file, root] = *owned;
        if (file.is_deleted) {
            // Deleting twice is not an error. Reporting one would make a
            // retried delete look like a failure the client has to handle.
            failure = SyncFailure::NoSuchFile;
            mapped = true;
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::NotFound, "already deleted", {}}};
        }

        auto deleted = db::files::soft_delete(tx, file.id);
        if (!deleted) return syncbox::Unexpected<db::DbError>{deleted.error()};

        auto reloaded = db::files::find_by_id(tx, file.id);
        if (!reloaded || !*reloaded) {
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::Query, "the deleted file vanished", {}}};
        }
        result.file = **reloaded;

        auto seq = db::sync_roots::allocate_event_seq(tx, root.id);
        if (!seq) return syncbox::Unexpected<db::DbError>{seq.error()};
        result.event_seq = *seq;

        models::ChangeEvent event;
        event.sync_root_id = root.id;
        event.event_seq = *seq;
        event.file_id = file.id;
        event.event_type = models::ChangeEventType::Delete;
        event.path = file.relative_path;

        auto appended = db::change_events::append(tx, event);
        if (!appended) return syncbox::Unexpected<db::DbError>{appended.error()};
        return {};
    });

    if (!committed) {
        if (mapped) return Unexpected<SyncFailure>{failure};
        spdlog::error("delete failed: {}", committed.error().message);
        return Unexpected<SyncFailure>{from_db(committed.error())};
    }
    return result;
}

// --- reads ------------------------------------------------------------------

Expected<std::vector<models::FileRecord>, SyncFailure> SyncService::list_files(
    std::string_view user_id, std::string_view sync_root_id) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<SyncFailure>{SyncFailure::Internal};
    pqxx::work tx{**lease};

    auto root = impl_->owned_root(tx, user_id, sync_root_id);
    if (!root) return Unexpected<SyncFailure>{root.error()};

    auto files = db::files::list_active(tx, sync_root_id);
    if (!files) return Unexpected<SyncFailure>{from_db(files.error())};
    tx.commit();

    return *files;
}

Expected<models::FileRecord, SyncFailure> SyncService::find_file(std::string_view user_id,
                                                                  std::string_view file_id) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<SyncFailure>{SyncFailure::Internal};
    pqxx::work tx{**lease};

    auto owned = impl_->owned_file(tx, user_id, file_id);
    if (!owned) return Unexpected<SyncFailure>{owned.error()};
    tx.commit();

    return owned->first;
}

Expected<std::vector<models::FileVersion>, SyncFailure> SyncService::list_versions(
    std::string_view user_id, std::string_view file_id) {
    auto lease = impl_->pool->acquire();
    if (!lease) return Unexpected<SyncFailure>{SyncFailure::Internal};
    pqxx::work tx{**lease};

    auto owned = impl_->owned_file(tx, user_id, file_id);
    if (!owned) return Unexpected<SyncFailure>{owned.error()};

    auto versions = db::file_versions::list_for_file(tx, file_id);
    if (!versions) return Unexpected<SyncFailure>{from_db(versions.error())};
    tx.commit();

    return *versions;
}

Expected<SyncService::RestoreResult, SyncFailure> SyncService::restore(
    std::string_view user_id, std::string_view device_id, std::string_view file_id,
    std::string_view version_id) {
    RestoreResult result;
    SyncFailure failure = SyncFailure::Internal;
    bool mapped = false;

    auto fail_with = [&](SyncFailure which, const char* why) {
        failure = which;
        mapped = true;
        return syncbox::Unexpected<db::DbError>{db::DbError{db::DbErrorKind::NotFound, why, {}}};
    };

    auto committed = db::with_transaction(*impl_->pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        result = RestoreResult{};
        mapped = false;

        auto owned = impl_->owned_file(tx, user_id, file_id);
        if (!owned) return fail_with(owned.error(), "no such file");

        const auto& [file, root] = *owned;
        if (file.is_deleted) {
            // Undeleting is a different operation: it has to prove the path
            // is still free, which restore does not do. Refusing is better
            // than resurrecting a file onto a path something else now owns.
            return fail_with(SyncFailure::NoSuchFile, "the file is deleted");
        }
        if (file.entry_type != models::EntryType::File) {
            return fail_with(SyncFailure::NoSuchVersion, "a directory has no versions");
        }

        auto source = db::file_versions::find_by_id(tx, version_id);
        if (!source) return syncbox::Unexpected<db::DbError>{source.error()};

        // The version must belong to THIS file. Without that check a caller
        // could name any version id it owns and graft another file's
        // content onto this path.
        if (!*source || (*source)->file_id != file.id) {
            return fail_with(SyncFailure::NoSuchVersion, "no such version of this file");
        }
        if (file.current_version_id && *file.current_version_id == (*source)->id) {
            return fail_with(SyncFailure::AlreadyCurrent, "that version is already current");
        }

        // The new version's base is the current one, not the one being
        // restored: this is an ordinary append on top of history, and
        // claiming the old version as the base would fail the stale check
        // exactly as a conflicting upload should.
        auto made = db::file_versions::create(tx, file.id, std::string{user_id},
                                              (*source)->content_hash, (*source)->size_bytes,
                                              std::string{device_id}, file.current_version_id);
        if (!made) {
            if (made.error().kind == db::DbErrorKind::Conflict) {
                // Someone committed between the read and the write.
                return fail_with(SyncFailure::StalePath, "the file changed during the restore");
            }
            return syncbox::Unexpected<db::DbError>{made.error()};
        }
        result.version = *made;

        // One reference per version row, as everywhere else. The blob is
        // already stored -- that is the whole point -- so this is the only
        // cost of a restore (ADR-009).
        auto bumped = db::blobs::increment_refcount(tx, user_id, (*source)->content_hash);
        if (!bumped) return syncbox::Unexpected<db::DbError>{bumped.error()};

        auto reloaded = db::files::find_by_id(tx, file.id);
        if (!reloaded || !*reloaded) {
            return syncbox::Unexpected<db::DbError>{
                db::DbError{db::DbErrorKind::Query, "the restored file vanished", {}}};
        }
        result.file = **reloaded;

        // Last, so the row lock it takes is released by this commit and
        // devices read the restore in the order it happened (ADR-006).
        auto seq = db::sync_roots::allocate_event_seq(tx, root.id);
        if (!seq) return syncbox::Unexpected<db::DbError>{seq.error()};
        result.event_seq = *seq;

        models::ChangeEvent event;
        event.sync_root_id = root.id;
        event.event_seq = *seq;
        event.file_id = file.id;
        event.version_id = result.version.id;

        // An update, not a kind of its own. To every other device this is
        // new content at a known path, which is exactly what an update is;
        // a `restore` event type would mean teaching every client a fourth
        // way to do what it already does.
        event.event_type = models::ChangeEventType::Update;
        event.path = file.relative_path;

        auto appended = db::change_events::append(tx, event);
        if (!appended) return syncbox::Unexpected<db::DbError>{appended.error()};
        return {};
    });

    if (!committed) {
        if (mapped) return Unexpected<SyncFailure>{failure};
        spdlog::error("restore failed: {}", committed.error().message);
        return Unexpected<SyncFailure>{from_db(committed.error())};
    }
    return result;
}

}  // namespace syncbox::sync
