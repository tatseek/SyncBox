#include "syncbox/transfer/upload_service.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/conflict_name.hpp"
#include "syncbox/models/relative_path.hpp"
#include "syncbox/models/uuid.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::transfer {
namespace {

std::int64_t system_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// Database failures a caller can act on, mapped; everything else is
/// Internal, because a caller cannot usefully distinguish a deadlock from a
/// syntax error and should not be shown either.
TransferFailure from_db(const db::DbError& error) {
    switch (error.kind) {
        case db::DbErrorKind::Conflict:  return TransferFailure::StaleBase;
        case db::DbErrorKind::NotFound:  return TransferFailure::NoSuchSession;
        case db::DbErrorKind::Integrity: return TransferFailure::InvalidPath;
        default:                         return TransferFailure::Internal;
    }
}

}  // namespace

std::string_view to_string(TransferFailure failure) {
    switch (failure) {
        case TransferFailure::InvalidPath:       return "invalid_path";
        case TransferFailure::InvalidHash:       return "invalid_hash";
        case TransferFailure::TooLarge:          return "too_large";
        case TransferFailure::NoSuchSyncRoot:    return "no_such_sync_root";
        case TransferFailure::NoSuchSession:     return "no_such_session";
        case TransferFailure::SessionNotOpen:    return "session_not_open";
        case TransferFailure::SessionExpired:    return "session_expired";
        case TransferFailure::BadChunkIndex:     return "bad_chunk_index";
        case TransferFailure::BadChunkSize:      return "bad_chunk_size";
        case TransferFailure::ChunkHashMismatch: return "chunk_hash_mismatch";
        case TransferFailure::IncompleteUpload:  return "incomplete_upload";
        case TransferFailure::ContentMismatch:   return "content_mismatch";
        case TransferFailure::StaleBase:         return "stale_base";
        case TransferFailure::PathConflict:      return "path_conflict";
        case TransferFailure::Storage:           return "storage";
        case TransferFailure::Internal:          return "internal";
    }
    return "internal";
}

// ---------------------------------------------------------------------------

struct UploadService::Impl {
    std::shared_ptr<db::ConnectionPool> pool;
    std::shared_ptr<storage::BlobStore> store;
    TransferConfig config;
    std::function<std::int64_t()> clock;

    [[nodiscard]] std::int64_t now() const { return clock ? clock() : system_now(); }

    /// Loads a session the caller is entitled to see.
    ///
    /// "Not yours" and "does not exist" give the same answer, so a caller
    /// cannot discover another user's session ids by watching which ones
    /// produce a different error.
    Expected<models::UploadSession, TransferFailure> load(pqxx::work& tx,
                                                          std::string_view user_id,
                                                          std::string_view session_id) const {
        auto found = db::upload_sessions::find_by_id(tx, session_id);
        if (!found) return Unexpected<TransferFailure>{from_db(found.error())};
        if (!*found || (*found)->user_id != user_id) {
            return Unexpected<TransferFailure>{TransferFailure::NoSuchSession};
        }
        return **found;
    }

    Expected<UploadProgress, TransferFailure> describe(pqxx::work& tx,
                                                       models::UploadSession session) const {
        UploadProgress progress;

        auto received = db::upload_chunks::received_indexes(tx, session.id);
        if (!received) return Unexpected<TransferFailure>{from_db(received.error())};

        auto summary = db::upload_chunks::summary(tx, session.id);
        if (!summary) return Unexpected<TransferFailure>{from_db(summary.error())};

        progress.received = *received;
        progress.received_bytes = summary->bytes;

        // Only a session that can still take chunks has any missing. Listing
        // indexes for a committed one -- which is what a deduplicated upload
        // looks like, with its content already stored and no chunk ever
        // received -- would tell a client to send bytes that are no longer
        // wanted, and the session would refuse every one of them.
        if (session.status == models::UploadStatus::Open ||
            session.status == models::UploadStatus::Assembling) {
            for (int index = 0; index < session.chunk_count; ++index) {
                if (!std::binary_search(progress.received.begin(), progress.received.end(),
                                        index)) {
                    progress.missing.push_back(index);
                }
            }
        }

        if (session.committed_version_id) {
            auto version = db::file_versions::find_by_id(tx, *session.committed_version_id);
            if (!version) return Unexpected<TransferFailure>{from_db(version.error())};
            progress.version = *version;
        }

        progress.session = std::move(session);
        return progress;
    }
};

// ---------------------------------------------------------------------------

UploadService::UploadService(std::shared_ptr<db::ConnectionPool> pool,
                             std::shared_ptr<storage::BlobStore> store, TransferConfig config,
                             std::function<std::int64_t()> clock)
    : impl_(std::make_unique<Impl>(
          Impl{std::move(pool), std::move(store), config, std::move(clock)})) {}

UploadService::~UploadService() = default;

const TransferConfig& UploadService::config() const noexcept { return impl_->config; }

int UploadService::chunk_count_for(std::uint64_t size) const {
    if (size == 0) return 0;
    const std::uint64_t chunk = impl_->config.chunk_size;
    return static_cast<int>((size + chunk - 1) / chunk);
}

std::uint32_t UploadService::expected_chunk_size(std::uint64_t total, int index) const {
    const std::uint64_t chunk = impl_->config.chunk_size;
    const std::uint64_t offset = static_cast<std::uint64_t>(index) * chunk;
    if (offset >= total) return 0;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(chunk, total - offset));
}

// --- create -----------------------------------------------------------------

Expected<UploadProgress, TransferFailure> UploadService::create(
    const CreateUploadRequest& request) {
    auto& impl = *impl_;

    if (!storage::is_sha256_hex(request.content_hash)) {
        return Unexpected<TransferFailure>{TransferFailure::InvalidHash};
    }

    auto path = models::RelativePath::make(request.relative_path);
    if (!path) return Unexpected<TransferFailure>{TransferFailure::InvalidPath};

    if (impl.config.max_file_bytes > 0 && request.size_bytes > impl.config.max_file_bytes) {
        return Unexpected<TransferFailure>{TransferFailure::TooLarge};
    }
    if (request.base_version_id && !is_uuid(*request.base_version_id)) {
        return Unexpected<TransferFailure>{TransferFailure::StaleBase};
    }

    models::UploadSession session;
    bool replayed = false;
    UploadProgress existing;

    {
        auto lease = impl.pool->acquire();
        if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
        pqxx::work tx{**lease};

        if (request.idempotency_key) {
            auto found = db::upload_sessions::find_by_idempotency_key(tx, request.user_id,
                                                                      *request.idempotency_key);
            if (!found) return Unexpected<TransferFailure>{from_db(found.error())};
            if (*found) {
                auto described = impl.describe(tx, **found);
                if (!described) return described;
                existing = std::move(*described);
                replayed = true;
            }
        }

        if (!replayed) {
            auto root = db::sync_roots::find_by_id(tx, request.sync_root_id);
            if (!root) return Unexpected<TransferFailure>{from_db(root.error())};
            // One answer for "no such root" and "someone else's root".
            if (!*root || (*root)->user_id != request.user_id) {
                return Unexpected<TransferFailure>{TransferFailure::NoSuchSyncRoot};
            }

            session.id = generate_uuid();
            session.user_id = request.user_id;
            session.device_id = request.device_id;
            session.sync_root_id = request.sync_root_id;
            session.relative_path = path->display();
            session.base_version_id = request.base_version_id;
            session.expected_size = static_cast<std::int64_t>(request.size_bytes);
            session.expected_hash = request.content_hash;
            session.chunk_size = static_cast<std::int32_t>(impl.config.chunk_size);
            session.chunk_count = chunk_count_for(request.size_bytes);
            session.status = models::UploadStatus::Open;
            session.on_conflict = request.on_conflict == ConflictPolicy::CreateCopy
                                      ? "create_copy"
                                      : "fail";
            session.idempotency_key = request.idempotency_key;
            session.expires_at = impl.now() + impl.config.session_ttl.count();

            auto created = db::upload_sessions::create(tx, session);
            if (!created) {
                // Two requests with the same key arrived together; the loser
                // reads what the winner wrote rather than failing.
                if (created.error().kind == db::DbErrorKind::Conflict && request.idempotency_key) {
                    // Roll back and look again on the SAME connection. Taking
                    // a second lease while holding one would deadlock a pool
                    // of size one against itself.
                    tx.abort();
                    pqxx::work retry_tx{**lease};
                    auto found = db::upload_sessions::find_by_idempotency_key(
                        retry_tx, request.user_id, *request.idempotency_key);
                    if (!found || !*found) {
                        return Unexpected<TransferFailure>{TransferFailure::Internal};
                    }
                    auto described = impl.describe(retry_tx, **found);
                    if (described) retry_tx.commit();
                    return described;
                }
                return Unexpected<TransferFailure>{from_db(created.error())};
            }
            session = *created;
        }

        tx.commit();
    }

    if (replayed) return existing;

    if (auto began = impl.store->begin_session(session.id); !began) {
        spdlog::error("cannot create scratch space for upload {}: {}", session.id,
                      began.error().message);
        return Unexpected<TransferFailure>{TransferFailure::Storage};
    }

    // Deduplication (ADR-009): when this user already holds the content,
    // commit at once rather than asking them to send bytes the server has.
    auto key = storage::BlobStore::storage_key(session.user_id, session.expected_hash);
    if (key && impl.store->blob_exists(*key)) {
        auto committed = complete(session.user_id, session.id);
        if (committed) {
            committed->deduplicated = true;
            return committed;
        }
        // Falling through is deliberate: if the shortcut could not commit --
        // a stale base, say -- the caller gets that failure rather than an
        // open session they would have to clean up.
        return committed;
    }

    auto lease = impl.pool->acquire();
    if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
    pqxx::work tx{**lease};
    auto described = impl.describe(tx, session);
    tx.commit();
    return described;
}

// --- chunks -----------------------------------------------------------------

Expected<UploadProgress, TransferFailure> UploadService::put_chunk(
    std::string_view user_id, std::string_view session_id, int index,
    std::span<const std::byte> bytes, std::optional<std::string> declared_hash) {
    auto& impl = *impl_;

    models::UploadSession session;
    {
        auto lease = impl.pool->acquire();
        if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
        pqxx::work tx{**lease};

        auto loaded = impl.load(tx, user_id, session_id);
        if (!loaded) return Unexpected<TransferFailure>{loaded.error()};
        tx.commit();
        session = std::move(*loaded);
    }

    if (session.status == models::UploadStatus::Committed) {
        return Unexpected<TransferFailure>{TransferFailure::SessionNotOpen};
    }
    if (!session.open()) return Unexpected<TransferFailure>{TransferFailure::SessionNotOpen};
    if (session.expires_at > 0 && impl.now() >= session.expires_at) {
        return Unexpected<TransferFailure>{TransferFailure::SessionExpired};
    }

    if (index < 0 || index >= session.chunk_count) {
        return Unexpected<TransferFailure>{TransferFailure::BadChunkIndex};
    }

    const std::uint32_t expected =
        expected_chunk_size(static_cast<std::uint64_t>(session.expected_size), index);
    if (bytes.size() != expected) {
        return Unexpected<TransferFailure>{TransferFailure::BadChunkSize};
    }

    // Hash before writing. A chunk that fails its own digest never reaches
    // the disk, so a corrupted transfer cannot leave a bad part behind for
    // assembly to find.
    const std::string actual = utilities::sha256_bytes(bytes);
    if (declared_hash && *declared_hash != actual) {
        return Unexpected<TransferFailure>{TransferFailure::ChunkHashMismatch};
    }

    auto written = impl.store->write_chunk(session.id, index, bytes);
    if (!written) {
        spdlog::error("cannot write chunk {} of upload {}: {}", index, session.id,
                      written.error().message);
        return Unexpected<TransferFailure>{TransferFailure::Storage};
    }

    auto lease = impl.pool->acquire();
    if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
    pqxx::work tx{**lease};

    auto recorded = db::upload_chunks::record(tx, session.id, index, actual,
                                              static_cast<int>(bytes.size()));
    if (!recorded) return Unexpected<TransferFailure>{from_db(recorded.error())};

    auto described = impl.describe(tx, session);
    if (!described) return described;
    tx.commit();
    return described;
}

Expected<UploadProgress, TransferFailure> UploadService::progress(std::string_view user_id,
                                                                   std::string_view session_id) {
    auto& impl = *impl_;

    auto lease = impl.pool->acquire();
    if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
    pqxx::work tx{**lease};

    auto loaded = impl.load(tx, user_id, session_id);
    if (!loaded) return Unexpected<TransferFailure>{loaded.error()};

    auto described = impl.describe(tx, *loaded);
    if (!described) return described;
    tx.commit();
    return described;
}

// --- complete ---------------------------------------------------------------

Expected<UploadProgress, TransferFailure> UploadService::complete(std::string_view user_id,
                                                                   std::string_view session_id) {
    auto& impl = *impl_;

    models::UploadSession session;
    UploadProgress before;

    {
        auto lease = impl.pool->acquire();
        if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
        pqxx::work tx{**lease};

        auto loaded = impl.load(tx, user_id, session_id);
        if (!loaded) return Unexpected<TransferFailure>{loaded.error()};
        session = *loaded;

        auto described = impl.describe(tx, session);
        if (!described) return described;
        before = std::move(*described);
        tx.commit();
    }

    // Already done. Return the version this session produced rather than
    // assembling a second time (spec 16.3).
    if (session.status == models::UploadStatus::Committed) return before;
    if (!session.open()) return Unexpected<TransferFailure>{TransferFailure::SessionNotOpen};

    auto key = storage::BlobStore::storage_key(session.user_id, session.expected_hash);
    if (!key) return Unexpected<TransferFailure>{TransferFailure::InvalidHash};

    const bool already_stored = impl.store->blob_exists(*key);

    // Completeness is checked before the status moves, so an early call
    // leaves the session open and the client can carry on sending.
    if (!already_stored && !before.missing.empty()) {
        return Unexpected<TransferFailure>{TransferFailure::IncompleteUpload};
    }

    // Claim the session. The conditional update is the mutual exclusion:
    // only one caller can move it out of `open`, so two concurrent completes
    // cannot both assemble and both create a version.
    {
        auto lease = impl.pool->acquire();
        if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
        pqxx::work tx{**lease};

        auto claimed = db::upload_sessions::transition(tx, session.id, models::UploadStatus::Open,
                                                       models::UploadStatus::Assembling);
        if (!claimed) return Unexpected<TransferFailure>{from_db(claimed.error())};
        if (!*claimed) {
            tx.commit();
            return Unexpected<TransferFailure>{TransferFailure::SessionNotOpen};
        }
        tx.commit();
    }

    /// Returns the session to a terminal state when the commit cannot
    /// proceed, and drops its chunks.
    ///
    /// Both halves matter. Without the status change the session is stranded
    /// in `assembling`, where nothing can move it again; without the discard
    /// its chunks sit on disk until the reaper's timeout, which for a
    /// multi-gigabyte upload is a lot of storage held for a day on behalf of
    /// a request that already failed. The session id is unique to this
    /// upload, so deleting its scratch directory cannot affect another.
    const auto fail_session = [&] {
        {
            auto lease = impl.pool->acquire();
            if (!lease) return;
            pqxx::work tx{**lease};
            auto moved = db::upload_sessions::transition(tx, session.id,
                                                         models::UploadStatus::Assembling,
                                                         models::UploadStatus::Failed);
            if (moved) tx.commit();
        }
        if (auto cleaned = impl.store->discard_session(session.id); !cleaned) {
            spdlog::warn("cannot remove scratch space for failed upload {}: {}", session.id,
                         cleaned.error().message);
        }
    };

    std::uint64_t stored_size = static_cast<std::uint64_t>(session.expected_size);

    if (!already_stored) {
        auto assembled = impl.store->assemble(session.id, session.chunk_count,
                                              session.expected_hash, stored_size, *key);
        if (!assembled) {
            fail_session();  // Moves the status and drops the chunks.

            const auto kind = assembled.error().kind;
            spdlog::warn("upload {} failed verification: {}", session.id,
                         assembled.error().message);
            if (kind == storage::StorageErrorKind::HashMismatch ||
                kind == storage::StorageErrorKind::SizeMismatch) {
                return Unexpected<TransferFailure>{TransferFailure::ContentMismatch};
            }
            if (kind == storage::StorageErrorKind::NotFound) {
                return Unexpected<TransferFailure>{TransferFailure::IncompleteUpload};
            }
            return Unexpected<TransferFailure>{TransferFailure::Storage};
        }
        stored_size = assembled->size_bytes;
    }

    models::FileVersion version;
    std::string file_id;
    bool created_file = false;
    std::optional<std::string> conflict_path;
    TransferFailure failure = TransferFailure::Internal;

    const bool preserve_both = session.on_conflict == "create_copy";

    auto committed = db::with_transaction(*impl.pool, [&](pqxx::work& tx) -> db::DbResult<void> {
        // Reset: with_transaction may run this more than once.
        version = models::FileVersion{};
        file_id.clear();
        created_file = false;
        conflict_path.reset();

        auto ensured = db::blobs::ensure(tx, session.user_id, session.expected_hash,
                                         static_cast<std::int64_t>(stored_size), *key);
        if (!ensured) return syncbox::Unexpected<db::DbError>{ensured.error()};

        auto existing = db::files::find_active_by_path(tx, session.sync_root_id,
                                                       session.relative_path);
        if (!existing) return syncbox::Unexpected<db::DbError>{existing.error()};

        if (*existing) {
            if ((*existing)->entry_type != models::EntryType::File) {
                failure = TransferFailure::PathConflict;
                return syncbox::Unexpected<db::DbError>{db::DbError{
                    db::DbErrorKind::Integrity, "a directory already occupies that path", {}}};
            }
            file_id = (*existing)->id;
        } else {
            // A base version was named for a path that holds no file: the
            // file was deleted or moved since the client read it.
            if (session.base_version_id) {
                failure = TransferFailure::StaleBase;
                return syncbox::Unexpected<db::DbError>{db::DbError{
                    db::DbErrorKind::Conflict,
                    "the file named by base_version_id is no longer at that path", {}}};
            }
            auto made = db::files::create(tx, session.sync_root_id, session.relative_path,
                                          models::EntryType::File);
            if (!made) return syncbox::Unexpected<db::DbError>{made.error()};
            file_id = made->id;
            created_file = true;
        }

        std::string target_path = session.relative_path;

        auto made_version = db::file_versions::create(
            tx, file_id, session.user_id, session.expected_hash,
            static_cast<std::int64_t>(stored_size), session.device_id, session.base_version_id);

        if (!made_version && made_version.error().kind == db::DbErrorKind::Conflict &&
            preserve_both) {
            // Preserve both (spec 13.5). Another device committed first;
            // rather than discard a transfer that already succeeded, the
            // content goes to a deterministic path beside the original and
            // the user is left with two files to reconcile.
            //
            // Nothing is rolled back here: the conflict was detected by this
            // service's own comparison, not by a failed SQL statement, so the
            // transaction is still usable.
            auto original = models::RelativePath::make(session.relative_path);
            if (!original) {
                failure = TransferFailure::InvalidPath;
                return syncbox::Unexpected<db::DbError>{db::DbError{
                    db::DbErrorKind::Integrity, "the session holds an invalid path", {}}};
            }

            std::string label;
            if (auto device = db::devices::find_by_id(tx, session.device_id); device && *device) {
                label = (*device)->device_name;
            }

            auto copy_path = models::make_conflict_path(*original, label, session.expected_hash,
                                                        session.device_id);
            if (!copy_path) {
                failure = TransferFailure::InvalidPath;
                return syncbox::Unexpected<db::DbError>{db::DbError{
                    db::DbErrorKind::Integrity, "cannot name a conflict copy", {}}};
            }

            auto existing_copy =
                db::files::find_active_by_path(tx, session.sync_root_id, copy_path->display());
            if (!existing_copy) return syncbox::Unexpected<db::DbError>{existing_copy.error()};

            std::optional<std::string> copy_base;
            if (*existing_copy) {
                file_id = (*existing_copy)->id;
                copy_base = (*existing_copy)->current_version_id;
                created_file = false;
            } else {
                auto made = db::files::create(tx, session.sync_root_id, copy_path->display(),
                                              models::EntryType::File);
                if (!made) return syncbox::Unexpected<db::DbError>{made.error()};
                file_id = made->id;
                created_file = true;
            }

            made_version = db::file_versions::create(
                tx, file_id, session.user_id, session.expected_hash,
                static_cast<std::int64_t>(stored_size), session.device_id, copy_base);

            target_path = copy_path->display();
            conflict_path = target_path;
        }

        if (!made_version) {
            if (made_version.error().kind == db::DbErrorKind::Conflict) {
                failure = TransferFailure::StaleBase;
            }
            return syncbox::Unexpected<db::DbError>{made_version.error()};
        }
        version = *made_version;

        // One reference per version row. Never decremented here: an older
        // version still points at its own blob, and history is kept
        // (ADR-007).
        auto bumped = db::blobs::increment_refcount(tx, session.user_id, session.expected_hash);
        if (!bumped) return syncbox::Unexpected<db::DbError>{bumped.error()};

        auto marked = db::upload_sessions::mark_committed(tx, session.id, file_id, version.id);
        if (!marked) return syncbox::Unexpected<db::DbError>{marked.error()};

        // Last, so the row lock it takes is released by this commit and the
        // order devices read events in matches the order they happened
        // (ADR-006).
        auto seq = db::sync_roots::allocate_event_seq(tx, session.sync_root_id);
        if (!seq) return syncbox::Unexpected<db::DbError>{seq.error()};

        models::ChangeEvent event;
        event.sync_root_id = session.sync_root_id;
        event.event_seq = *seq;
        event.file_id = file_id;
        event.version_id = version.id;
        event.event_type =
            created_file ? models::ChangeEventType::Create : models::ChangeEventType::Update;
        event.path = target_path;

        auto appended = db::change_events::append(tx, event);
        if (!appended) return syncbox::Unexpected<db::DbError>{appended.error()};

        return {};
    });

    if (!committed) {
        fail_session();
        spdlog::warn("committing upload {} failed: {}", session.id, committed.error().message);
        if (failure != TransferFailure::Internal) return Unexpected<TransferFailure>{failure};
        return Unexpected<TransferFailure>{from_db(committed.error())};
    }

    // The chunks have served their purpose. A failure to tidy up is logged,
    // not returned: the upload succeeded, and the reaper will collect the
    // directory later.
    if (auto cleaned = impl.store->discard_session(session.id); !cleaned) {
        spdlog::warn("cannot remove scratch space for upload {}: {}", session.id,
                     cleaned.error().message);
    }

    if (conflict_path) {
        spdlog::info("upload {} lost a race on {} and was preserved as {}", session.id,
                     session.relative_path, *conflict_path);
    }
    spdlog::info("upload {} committed as version {} of {} ({} bytes{})", session.id, version.id,
                 conflict_path.value_or(session.relative_path), stored_size,
                 already_stored ? ", deduplicated" : "");

    auto lease = impl.pool->acquire();
    if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
    pqxx::work tx{**lease};

    auto reloaded = impl.load(tx, user_id, session.id);
    if (!reloaded) return Unexpected<TransferFailure>{reloaded.error()};
    auto described = impl.describe(tx, *reloaded);
    if (!described) return described;
    tx.commit();

    described->deduplicated = already_stored;
    described->conflict_path = conflict_path;
    return described;
}

// --- cancel -----------------------------------------------------------------

Expected<void, TransferFailure> UploadService::cancel(std::string_view user_id,
                                                      std::string_view session_id) {
    auto& impl = *impl_;

    {
        auto lease = impl.pool->acquire();
        if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
        pqxx::work tx{**lease};

        auto loaded = impl.load(tx, user_id, session_id);
        if (!loaded) return Unexpected<TransferFailure>{loaded.error()};

        // Cancelling a committed upload would claim to undo a version that
        // other devices may already have applied.
        if (loaded->status == models::UploadStatus::Committed) {
            return Unexpected<TransferFailure>{TransferFailure::SessionNotOpen};
        }

        auto moved = db::upload_sessions::transition(tx, loaded->id, models::UploadStatus::Open,
                                                     models::UploadStatus::Failed);
        if (!moved) return Unexpected<TransferFailure>{from_db(moved.error())};
        if (!*moved) {
            tx.commit();
            return Unexpected<TransferFailure>{TransferFailure::SessionNotOpen};
        }
        tx.commit();
    }

    if (auto discarded = impl.store->discard_session(session_id); !discarded) {
        spdlog::warn("cannot remove scratch space for cancelled upload {}: {}", session_id,
                     discarded.error().message);
    }
    return {};
}

// --- downloads --------------------------------------------------------------

Expected<UploadService::Download, TransferFailure> UploadService::locate_download(
    std::string_view user_id, std::string_view version_id) {
    auto& impl = *impl_;

    auto lease = impl.pool->acquire();
    if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
    pqxx::work tx{**lease};

    auto version = db::file_versions::find_by_id(tx, version_id);
    if (!version) return Unexpected<TransferFailure>{from_db(version.error())};
    // Same answer for "no such version" and "not yours".
    if (!*version || (*version)->user_id != user_id) {
        return Unexpected<TransferFailure>{TransferFailure::NoSuchSession};
    }

    auto blob = db::blobs::find(tx, user_id, (*version)->content_hash);
    if (!blob) return Unexpected<TransferFailure>{from_db(blob.error())};
    tx.commit();

    if (!*blob) {
        spdlog::error("version {} references a blob with no row", (*version)->id);
        return Unexpected<TransferFailure>{TransferFailure::Internal};
    }

    auto path = impl.store->blob_path((*blob)->storage_key);
    if (!path) return Unexpected<TransferFailure>{TransferFailure::Internal};

    auto size = impl.store->blob_size((*blob)->storage_key);
    if (!size) {
        // The row says the content exists and the disk disagrees. That is a
        // server fault worth a loud log line, not a 404 the user would read
        // as "you deleted it".
        spdlog::error("blob {} is recorded but missing from storage", (*blob)->storage_key);
        return Unexpected<TransferFailure>{TransferFailure::Internal};
    }

    return Download{**version, *path, *size};
}

// --- reaping ----------------------------------------------------------------

Expected<int, TransferFailure> UploadService::reap_expired() {
    auto& impl = *impl_;

    int expired = 0;
    {
        auto lease = impl.pool->acquire();
        if (!lease) return Unexpected<TransferFailure>{TransferFailure::Internal};
        pqxx::work tx{**lease};

        auto due = db::upload_sessions::expire_due(tx);
        if (!due) return Unexpected<TransferFailure>{from_db(due.error())};
        expired = *due;
        tx.commit();
    }

    // Scratch directories are reaped by age rather than by joining against
    // the table, so a directory whose row was already deleted is still
    // collected instead of sitting on disk forever.
    auto stale = impl.store->stale_sessions(impl.config.session_ttl);
    if (!stale) {
        spdlog::warn("cannot scan for stale uploads: {}", stale.error().message);
        return expired;
    }

    for (const auto& id : *stale) {
        if (auto removed = impl.store->discard_session(id); !removed) {
            spdlog::warn("cannot remove stale upload {}: {}", id, removed.error().message);
        }
    }

    if (expired > 0 || !stale->empty()) {
        spdlog::info("reaped {} expired upload session(s) and {} scratch directory(ies)", expired,
                     stale->size());
    }
    return expired;
}

}  // namespace syncbox::transfer
