#include "syncbox/sync/engine.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <map>
#include <system_error>
#include <thread>
#include <utility>

#include "syncbox/filesystem/scanner.hpp"
#include "syncbox/models/conflict_name.hpp"
#include "syncbox/models/relative_path.hpp"
#include "syncbox/sync/reconciler.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::sync {
namespace {

/// How many completed operations to keep for inspection. Enough to explain
/// what the client did recently without letting the table grow forever.
constexpr int kCompletedHistory = 200;

[[nodiscard]] EngineError store_error(const state::StoreError& error, std::string_view what) {
    return EngineError{EngineFailure::StateStore,
                       std::string{what} + ": " + error.message};
}

/// Transport-level failures are worth another pass; everything else means
/// the request itself was wrong and repeating it changes nothing.
[[nodiscard]] bool is_retryable(net::TransportErrorKind kind) {
    return kind != net::TransportErrorKind::Configuration;
}

[[nodiscard]] EngineError transport_error(const net::TransportError& error,
                                          std::string_view what) {
    return EngineError{is_retryable(error.kind) ? EngineFailure::Transport
                                                : EngineFailure::Configuration,
                       std::string{what} + ": " + error.message};
}

/// A stable identity for one logical operation (spec 17.3). Derived from
/// what the operation *is*, never from a clock or a counter, so the same
/// pending change rediscovered by a later scan maps to the same row rather
/// than queueing a second copy of itself.
[[nodiscard]] std::string operation_id(std::string_view type, std::string_view root,
                                       std::string_view path, std::string_view detail) {
    return utilities::sha256_string(std::string{type} + "\n" + std::string{root} + "\n" +
                                    std::string{path} + "\n" + std::string{detail});
}

/// Removes @p path and any directories it leaves empty, stopping at @p root.
/// Without the second part a deeply nested delete leaves a skeleton of empty
/// directories that the next scan has nothing to say about and the user has
/// to clean up by hand.
void remove_and_prune(const std::filesystem::path& root, const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);

    auto directory = path.parent_path();
    while (directory != root && directory.has_parent_path()) {
        std::error_code empty_ec;
        if (!std::filesystem::is_empty(directory, empty_ec) || empty_ec) break;
        std::filesystem::remove(directory, ec);
        if (ec) break;
        directory = directory.parent_path();
    }
}

}  // namespace

std::string_view to_string(EngineFailure failure) noexcept {
    switch (failure) {
        case EngineFailure::Configuration: return "configuration";
        case EngineFailure::Unauthorized:  return "unauthorized";
        case EngineFailure::Transport:     return "transport";
        case EngineFailure::Protocol:      return "protocol";
        case EngineFailure::LocalIo:       return "local_io";
        case EngineFailure::StateStore:    return "state_store";
    }
    return "unknown";
}

Engine::Engine(EngineConfig config, state::LocalStore& store, net::HttpClient& client)
    : config_{std::move(config)},
      store_{store},
      client_{client},
      uploader_{client, config_.access_token},
      downloader_{client, config_.access_token} {}

syncbox::HeaderMap Engine::authorized() const {
    syncbox::HeaderMap headers;
    headers["Authorization"] = "Bearer " + config_.access_token;
    return headers;
}

std::filesystem::path Engine::absolute_path(std::string_view relative) const {
    // RelativePath has already rejected absolute paths, drive letters and
    // "..", so appending cannot escape the root.
    return config_.root / std::filesystem::path{std::string{relative}};
}

Expected<void, EngineError> Engine::prepare() {
    std::error_code ec;
    std::filesystem::create_directories(config_.root, ec);
    if (ec) {
        return syncbox::Unexpected(EngineError{
            EngineFailure::Configuration,
            "cannot create sync root " + config_.root.string() + ": " + ec.message()});
    }
    if (!std::filesystem::is_directory(config_.root)) {
        return syncbox::Unexpected(EngineError{
            EngineFailure::Configuration, config_.root.string() + " is not a directory"});
    }

    // Work the last run was in the middle of is resumable, not lost
    // (spec 17.5). Doing this before the first pass means a crash during an
    // upload costs one retry, not one silently dropped change.
    auto requeued = store_.requeue_interrupted();
    if (!requeued) return syncbox::Unexpected(store_error(requeued.error(), "recovering work"));
    if (*requeued > 0) {
        spdlog::info("requeued {} interrupted operation(s)", *requeued);
    }

    if (auto saved = store_.set_config("sync_root_id", config_.sync_root_id); !saved) {
        return syncbox::Unexpected(store_error(saved.error(), "recording the sync root"));
    }
    if (auto saved = store_.set_config("local_root", config_.root.string()); !saved) {
        return syncbox::Unexpected(store_error(saved.error(), "recording the local root"));
    }
    return {};
}

// --- pull -----------------------------------------------------------------

Expected<PassStats, EngineError> Engine::pull(PassStats& stats) {
    auto cursor = store_.cursor(config_.sync_root_id);
    if (!cursor) return syncbox::Unexpected(store_error(cursor.error(), "reading the cursor"));
    stats.cursor_before = *cursor;
    stats.cursor_after = *cursor;

    bool more = true;
    while (more && !stopping()) {
        const std::string target = "/api/v1/sync/changes?sync_root_id=" + config_.sync_root_id +
                                   "&cursor=" + std::to_string(stats.cursor_after) +
                                   "&limit=" + std::to_string(config_.page_size);

        auto response = client_.get(target, authorized());
        if (!response) {
            return syncbox::Unexpected(transport_error(response.error(), "reading changes"));
        }
        if (response->status == 401 || response->status == 403) {
            return syncbox::Unexpected(
                EngineError{EngineFailure::Unauthorized, "the access token was rejected"});
        }
        if (response->status != 200) {
            return syncbox::Unexpected(EngineError{
                EngineFailure::Protocol,
                "reading changes returned " + std::to_string(response->status) + ": " +
                    response->body});
        }

        const auto page = response->json();
        if (!page || !page->contains("events")) {
            return syncbox::Unexpected(
                EngineError{EngineFailure::Protocol, "the change feed returned no events array"});
        }

        for (const auto& item : (*page)["events"]) {
            RemoteEvent event;
            event.seq = item.value("event_seq", std::int64_t{0});
            event.type = item.value("event_type", std::string{});
            event.file_id = item.value("file_id", std::string{});
            event.path = item.value("path", std::string{});
            event.old_path = item.value("old_path", std::string{});
            event.version_id = item.value("version_id", std::string{});
            ++stats.events_received;

            if (auto applied = apply(event, stats); !applied) {
                // Stop at the first event that could not be applied and do
                // not acknowledge past it. Skipping ahead would lose the
                // change permanently, since the feed is read once.
                return syncbox::Unexpected(applied.error());
            }

            stats.cursor_after = event.seq;
            if (auto saved = store_.set_cursor(config_.sync_root_id, event.seq); !saved) {
                return syncbox::Unexpected(store_error(saved.error(), "saving the cursor"));
            }
        }

        more = page->value("has_more", false);
    }

    if (stats.cursor_after > stats.cursor_before) {
        // Acknowledge only what was applied, and only after it was applied.
        auto acked = client_.post_json(
            "/api/v1/sync/ack",
            nlohmann::json{{"sync_root_id", config_.sync_root_id},
                           {"cursor", stats.cursor_after}},
            operation_id("ack", config_.sync_root_id, std::to_string(stats.cursor_after), ""),
            authorized());
        if (!acked) {
            // The local cursor has already moved, so a failed acknowledgement
            // costs the server's view of this device, not correctness here.
            spdlog::warn("could not acknowledge up to {}: {}", stats.cursor_after,
                         acked.error().message);
        }
    }

    return stats;
}

Expected<void, EngineError> Engine::apply(const RemoteEvent& event, PassStats& stats) {
    const auto path = models::RelativePath::make(event.path);
    if (!path) {
        return syncbox::Unexpected(EngineError{
            EngineFailure::Protocol,
            "the server sent an unusable path '" + event.path + "': " +
                std::string{models::describe(path.error())}});
    }

    auto known = store_.find_file(path->normalized());
    if (!known) return syncbox::Unexpected(store_error(known.error(), "reading local state"));

    if (event.type == "delete") {
        const auto target = absolute_path(path->display());
        if (known->has_value()) {
            // Only remove what we know matches the version being deleted. A
            // file edited locally since then is a change the next scan will
            // push, and deleting it here would throw that edit away.
            auto current = utilities::sha256_file(target);
            if (current && *current != (*known)->content_hash) {
                spdlog::info("keeping locally modified {}, which the server deleted",
                             path->display());
                ++stats.remote_skipped;
                return {};
            }
            remove_and_prune(config_.root, target);
            if (auto forgotten = store_.forget_file(path->normalized()); !forgotten) {
                return syncbox::Unexpected(store_error(forgotten.error(), "forgetting a file"));
            }
            ++stats.locally_removed;
        } else {
            ++stats.remote_skipped;
        }
        return {};
    }

    if (event.type == "rename") {
        const auto from = models::RelativePath::make(event.old_path);
        if (!from) {
            return syncbox::Unexpected(EngineError{
                EngineFailure::Protocol, "a rename event arrived without a usable old path"});
        }

        auto source = store_.find_file(from->normalized());
        if (!source) {
            return syncbox::Unexpected(store_error(source.error(), "reading local state"));
        }
        if (!source->has_value()) {
            // The old path is unknown here, so there is nothing to move;
            // the next scan will fetch the file at its new path.
            ++stats.remote_skipped;
            return {};
        }

        const auto old_absolute = absolute_path(from->display());
        const auto new_absolute = absolute_path(path->display());

        std::error_code ec;
        std::filesystem::create_directories(new_absolute.parent_path(), ec);
        std::filesystem::rename(old_absolute, new_absolute, ec);
        if (ec) {
            return syncbox::Unexpected(EngineError{
                EngineFailure::LocalIo, "cannot rename " + old_absolute.string() + " to " +
                                            new_absolute.string() + ": " + ec.message()});
        }
        remove_and_prune(config_.root, old_absolute);

        if (auto moved = store_.move_file(from->normalized(), path->display(),
                                           path->normalized());
            !moved) {
            return syncbox::Unexpected(store_error(moved.error(), "recording a rename"));
        }
        ++stats.locally_renamed;
        return {};
    }

    // create or update.
    if (event.version_id.empty()) {
        return syncbox::Unexpected(EngineError{
            EngineFailure::Protocol, "a content event arrived without a version id"});
    }
    if (known->has_value() && (*known)->remote_version_id == event.version_id) {
        // Our own upload coming back, or a version already applied.
        ++stats.remote_skipped;
        return {};
    }

    const auto target = absolute_path(path->display());

    // An incoming version must never write over a local edit that has not
    // been pushed yet: that edit exists in exactly one place. Move it aside
    // under a conflict name first. The copy is then an ordinary new file,
    // which the scan later in this pass uploads at its own path, so both
    // sides end up on every device and no further conflict can arise from
    // it (spec 13.4).
    if (known->has_value()) {
        auto local = utilities::sha256_file(target);
        if (local && *local != (*known)->content_hash) {
            auto aside = models::make_conflict_path(*path, config_.device_label, *local,
                                                    config_.sync_root_id);
            if (!aside) {
                return syncbox::Unexpected(EngineError{
                    EngineFailure::LocalIo,
                    "cannot name a conflict copy of " + path->display() + ": " +
                        std::string{models::describe(aside.error())}});
            }

            const auto stashed = absolute_path(aside->display());
            std::error_code move_ec;
            std::filesystem::create_directories(stashed.parent_path(), move_ec);
            std::filesystem::rename(target, stashed, move_ec);
            if (move_ec) {
                return syncbox::Unexpected(EngineError{
                    EngineFailure::LocalIo, "cannot preserve the local edit to " +
                                                path->display() + ": " + move_ec.message()});
            }
            spdlog::warn("{} was edited locally and remotely; the local edit is now {}",
                         path->display(), aside->display());
            ++stats.conflicts;
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
        return syncbox::Unexpected(EngineError{
            EngineFailure::LocalIo,
            "cannot create " + target.parent_path().string() + ": " + ec.message()});
    }

    transfer::DownloadRequest download;
    download.version_id = event.version_id;
    download.destination = target;

    auto fetched = downloader_.download(download);
    if (!fetched) {
        const auto& error = fetched.error();
        if (error.kind == transfer::DownloadFailure::Unauthorized) {
            return syncbox::Unexpected(
                EngineError{EngineFailure::Unauthorized, "the access token was rejected"});
        }
        if (error.kind == transfer::DownloadFailure::NotFound) {
            // The version is gone, which a later event will explain. Do not
            // wedge the feed on it.
            spdlog::warn("version {} for {} is gone; skipping", event.version_id,
                         path->display());
            ++stats.remote_skipped;
            return {};
        }
        return syncbox::Unexpected(EngineError{
            error.kind == transfer::DownloadFailure::Transport ? EngineFailure::Transport
                                                               : EngineFailure::LocalIo,
            "downloading " + path->display() + ": " + error.message});
    }

    state::LocalFile record;
    record.relative_path = path->display();
    record.normalized_path = path->normalized();
    record.size_bytes = fetched->size_bytes;
    record.content_hash = fetched->content_hash;
    record.remote_file_id = event.file_id;
    record.remote_version_id = event.version_id;
    if (known->has_value()) record.path_generation = (*known)->path_generation;

    std::error_code time_ec;
    const auto written = std::filesystem::last_write_time(target, time_ec);
    if (!time_ec) {
        record.modified_unix_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                written.time_since_epoch())
                .count();
    }

    if (auto saved = store_.put_file(record); !saved) {
        return syncbox::Unexpected(store_error(saved.error(), "recording a download"));
    }
    ++stats.downloaded;
    return {};
}

// --- scan and queue -------------------------------------------------------

Expected<void, EngineError> Engine::scan_and_queue(PassStats& stats) {
    auto known = store_.all_files();
    if (!known) return syncbox::Unexpected(store_error(known.error(), "reading local state"));

    // The previous observation is reconstructed from what the store
    // believes, so a restart reconciles against the same baseline the
    // running client had.
    std::vector<filesystem::ScanEntry> previous;
    previous.reserve(known->size());
    std::map<std::string, const state::LocalFile*> by_normalized;
    for (const auto& file : *known) {
        auto path = models::RelativePath::make(file.relative_path);
        if (!path) continue;  // Written by a build that allowed it; ignore.
        // RelativePath has no default, so the entry is built in one go.
        previous.push_back(filesystem::ScanEntry{
            .path = *path,
            .type = filesystem::EntryType::File,
            .size_bytes = file.size_bytes,
            .modified_unix_ns = file.modified_unix_ns,
            .content_hash = file.content_hash,
            .identity = std::nullopt});
        by_normalized.emplace(file.normalized_path, &file);
    }

    filesystem::ScanOptions options;
    options.compute_hashes = true;
    options.read_identities = false;  // Identity is not persisted, so it
                                      // cannot be compared across restarts.
    const auto current = filesystem::scan_directory(config_.root, options);
    for (const auto& issue : current.issues) {
        spdlog::warn("skipping {}: {}", issue.path, issue.reason);
    }

    // Directories carry no content and the server models files only, so
    // they are not synchronized in their own right; an empty directory is
    // the one thing this loses, and it is recorded as a known gap.
    std::vector<filesystem::ScanEntry> files;
    files.reserve(current.entries.size());
    for (const auto& entry : current.entries) {
        if (entry.type == filesystem::EntryType::File) files.push_back(entry);
    }

    ReconcileOptions reconcile_options;
    reconcile_options.detect_renames = false;
    auto changes = reconcile(previous, files, reconcile_options);
    stats.local_changes = changes.stats.total_changes();

    // Pair a disappearance with an appearance of identical content into one
    // rename. Without this a moved file is re-uploaded in full and its
    // version history restarts, which for a large file is the difference
    // between a metadata commit and a transfer.
    std::map<std::string, std::size_t> deleted_by_hash;
    for (std::size_t i = 0; i < changes.changes.size(); ++i) {
        const auto& change = changes.changes[i];
        if (change.type != ChangeType::Deleted || !change.entry.content_hash) continue;
        deleted_by_hash.emplace(*change.entry.content_hash, i);
    }
    std::vector<bool> consumed(changes.changes.size(), false);

    for (std::size_t i = 0; i < changes.changes.size(); ++i) {
        if (consumed[i]) continue;
        auto& change = changes.changes[i];
        if (change.type != ChangeType::Created || !change.entry.content_hash) continue;

        const auto pair = deleted_by_hash.find(*change.entry.content_hash);
        if (pair == deleted_by_hash.end() || consumed[pair->second]) continue;

        change.type = ChangeType::Renamed;
        change.old_path = changes.changes[pair->second].entry.path;
        change.reason = "content matches a file that disappeared";
        consumed[pair->second] = true;
        deleted_by_hash.erase(pair);
    }

    for (std::size_t i = 0; i < changes.changes.size(); ++i) {
        if (consumed[i]) continue;
        const auto& change = changes.changes[i];
        const auto& entry = change.entry;

        state::NewOperation operation;
        operation.sync_root_id = config_.sync_root_id;
        operation.relative_path = entry.path.display();
        operation.content_hash = entry.content_hash;

        const auto previously = by_normalized.find(entry.path.normalized());
        const state::LocalFile* record =
            previously == by_normalized.end() ? nullptr : previously->second;

        switch (change.type) {
            case ChangeType::Created:
                operation.type = state::OperationType::Upload;
                operation.operation_id =
                    operation_id("upload", config_.sync_root_id, operation.relative_path,
                                 entry.content_hash.value_or(""));
                break;

            case ChangeType::Modified:
                operation.type = state::OperationType::Upload;
                if (record != nullptr) {
                    operation.remote_file_id = record->remote_file_id;
                    operation.base_version_id = record->remote_version_id;
                }
                operation.operation_id =
                    operation_id("upload", config_.sync_root_id, operation.relative_path,
                                 entry.content_hash.value_or(""));
                break;

            case ChangeType::Deleted: {
                if (record == nullptr || !record->remote_file_id) {
                    // Never reached the server, so there is nothing to
                    // delete there; just stop tracking it.
                    if (auto forgotten = store_.forget_file(entry.path.normalized());
                        !forgotten) {
                        return syncbox::Unexpected(
                            store_error(forgotten.error(), "forgetting a file"));
                    }
                    continue;
                }
                operation.type = state::OperationType::Delete;
                operation.remote_file_id = record->remote_file_id;
                operation.operation_id = operation_id("delete", config_.sync_root_id,
                                                      operation.relative_path,
                                                      *record->remote_file_id);
                break;
            }

            case ChangeType::Renamed: {
                const auto from = change.old_path->normalized();
                const auto source = by_normalized.find(from);
                if (source == by_normalized.end() || !source->second->remote_file_id) {
                    // The old path was never pushed, so this is a plain
                    // upload at the new path.
                    operation.type = state::OperationType::Upload;
                    operation.operation_id =
                        operation_id("upload", config_.sync_root_id, operation.relative_path,
                                     entry.content_hash.value_or(""));
                    break;
                }
                operation.type = state::OperationType::Rename;
                operation.relative_path = change.old_path->display();
                operation.target_path = entry.path.display();
                operation.remote_file_id = source->second->remote_file_id;
                operation.base_version_id = std::to_string(source->second->path_generation);
                operation.operation_id =
                    operation_id("rename", config_.sync_root_id, operation.relative_path,
                                 *operation.target_path);
                break;
            }

            case ChangeType::TypeChanged:
                // A file where a directory was, or the reverse. Treat the
                // file side as an upload and leave the rest to the next
                // pass, rather than guessing at a destructive repair.
                if (entry.type != filesystem::EntryType::File) continue;
                operation.type = state::OperationType::Upload;
                operation.operation_id =
                    operation_id("upload", config_.sync_root_id, operation.relative_path,
                                 entry.content_hash.value_or(""));
                break;
        }

        auto queued = store_.enqueue(operation);
        if (!queued) {
            return syncbox::Unexpected(store_error(queued.error(), "queueing work"));
        }
        ++stats.queued;
    }

    return {};
}

// --- push -----------------------------------------------------------------

Expected<void, EngineError> Engine::drain(PassStats& stats) {
    while (!stopping()) {
        auto next = store_.next_operation();
        if (!next) return syncbox::Unexpected(store_error(next.error(), "reading the queue"));
        if (!next->has_value()) break;

        const auto operation = **next;
        if (operation.attempts >= config_.max_attempts) {
            // Parked, not retried forever: one unfixable file must not stop
            // every other change behind it (spec 17.2).
            if (auto parked = store_.set_operation_state(
                    operation.id, state::OperationState::Failed,
                    "gave up after " + std::to_string(operation.attempts) + " attempts");
                !parked) {
                return syncbox::Unexpected(store_error(parked.error(), "parking an operation"));
            }
            ++stats.failed;
            spdlog::error("giving up on {} {} after {} attempts",
                          state::to_string(operation.type), operation.relative_path,
                          operation.attempts);
            continue;
        }

        if (auto started = store_.set_operation_state(operation.id,
                                                       state::OperationState::InProgress);
            !started) {
            return syncbox::Unexpected(store_error(started.error(), "starting an operation"));
        }

        auto done = run_operation(operation, stats);
        if (done) {
            if (auto finished = store_.set_operation_state(operation.id,
                                                            state::OperationState::Completed);
                !finished) {
                return syncbox::Unexpected(
                    store_error(finished.error(), "completing an operation"));
            }
            continue;
        }

        const auto& error = done.error();
        const bool permanent = error.kind != EngineFailure::Transport;
        if (auto marked = store_.set_operation_state(
                operation.id,
                permanent ? state::OperationState::Failed : state::OperationState::Retryable,
                error.message);
            !marked) {
            return syncbox::Unexpected(store_error(marked.error(), "recording a failure"));
        }
        ++stats.failed;
        spdlog::warn("{} {} failed ({}): {}", state::to_string(operation.type),
                     operation.relative_path, to_string(error.kind), error.message);

        // An expired token or an unreachable server affects every remaining
        // operation, so stop the drain rather than burning an attempt on
        // each one.
        if (error.kind == EngineFailure::Unauthorized ||
            error.kind == EngineFailure::Transport) {
            return syncbox::Unexpected(error);
        }
    }

    if (auto pruned = store_.prune_completed(kCompletedHistory); !pruned) {
        return syncbox::Unexpected(store_error(pruned.error(), "pruning the queue"));
    }
    return {};
}

Expected<void, EngineError> Engine::run_operation(const state::Operation& operation,
                                                   PassStats& stats) {
    switch (operation.type) {
        case state::OperationType::Upload: {
            const auto path = models::RelativePath::make(operation.relative_path);
            if (!path) {
                return syncbox::Unexpected(EngineError{EngineFailure::Configuration,
                                                        "queued an unusable path '" +
                                                            operation.relative_path + "'"});
            }

            transfer::UploadRequest request;
            request.sync_root_id = operation.sync_root_id;
            request.relative_path = path->display();
            request.local_path = absolute_path(path->display());
            request.base_version_id = operation.base_version_id;
            request.idempotency_key = operation.operation_id;
            request.preserve_both = config_.preserve_conflicts;

            auto sent = uploader_.upload(request);
            if (!sent) {
                const auto& error = sent.error();
                EngineFailure kind = EngineFailure::Protocol;
                switch (error.kind) {
                    case transfer::UploadFailure::Unauthorized:
                        kind = EngineFailure::Unauthorized;
                        break;
                    case transfer::UploadFailure::Transport:
                        kind = EngineFailure::Transport;
                        break;
                    case transfer::UploadFailure::FileUnreadable:
                    case transfer::UploadFailure::FileChanged:
                        // The file moved or changed under us. Not an error
                        // worth parking: the next scan sees the new state.
                        kind = EngineFailure::LocalIo;
                        break;
                    default:
                        kind = EngineFailure::Protocol;
                        break;
                }
                return syncbox::Unexpected(
                    EngineError{kind, "uploading " + path->display() + ": " + error.message});
            }

            // With preserve_both the content may have landed elsewhere. The
            // local file at the original path is then *not* what the server
            // holds there, so it must not be recorded as if it were, or the
            // next pass would believe the two agree.
            if (sent->conflict_path) {
                // The server kept someone else's version at this path and
                // put ours beside it. Move the local file to match, so the
                // original path is free for the version that actually won
                // -- which is still waiting on the change feed. Leaving our
                // content at the original path would make the next scan
                // upload it again, forever.
                ++stats.conflicts;
                spdlog::warn("{} conflicted and was preserved as {}", path->display(),
                             *sent->conflict_path);

                const auto moved_to = models::RelativePath::make(*sent->conflict_path);
                if (!moved_to) {
                    return syncbox::Unexpected(EngineError{
                        EngineFailure::Protocol,
                        "the server named a conflict copy we cannot use: " +
                            *sent->conflict_path});
                }

                const auto destination = absolute_path(moved_to->display());
                std::error_code move_ec;
                std::filesystem::create_directories(destination.parent_path(), move_ec);
                std::filesystem::rename(request.local_path, destination, move_ec);
                if (move_ec) {
                    return syncbox::Unexpected(EngineError{
                        EngineFailure::LocalIo, "cannot move the conflicted file to " +
                                                    destination.string() + ": " +
                                                    move_ec.message()});
                }

                if (auto forgotten = store_.forget_file(path->normalized()); !forgotten) {
                    return syncbox::Unexpected(
                        store_error(forgotten.error(), "clearing a conflicted file"));
                }

                state::LocalFile copy;
                copy.relative_path = moved_to->display();
                copy.normalized_path = moved_to->normalized();
                copy.content_hash = sent->content_hash;
                copy.size_bytes = sent->size_bytes;
                copy.remote_file_id = sent->file_id;
                copy.remote_version_id = sent->version_id;
                if (auto saved = store_.put_file(copy); !saved) {
                    return syncbox::Unexpected(
                        store_error(saved.error(), "recording a conflict copy"));
                }
                ++stats.uploaded;
                return {};
            }

            state::LocalFile record;
            record.relative_path = path->display();
            record.normalized_path = path->normalized();
            record.content_hash = sent->content_hash;
            record.size_bytes = sent->size_bytes;
            record.remote_file_id = sent->file_id;
            record.remote_version_id = sent->version_id;

            std::error_code ec;
            const auto written = std::filesystem::last_write_time(request.local_path, ec);
            if (!ec) {
                record.modified_unix_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        written.time_since_epoch())
                        .count();
            }
            if (auto existing = store_.find_file(path->normalized());
                existing && existing->has_value()) {
                record.path_generation = (*existing)->path_generation;
            }

            if (auto saved = store_.put_file(record); !saved) {
                return syncbox::Unexpected(store_error(saved.error(), "recording an upload"));
            }
            ++stats.uploaded;
            return {};
        }

        case state::OperationType::Delete: {
            if (!operation.remote_file_id) {
                return syncbox::Unexpected(
                    EngineError{EngineFailure::Configuration, "a delete without a file id"});
            }

            auto response = client_.del("/api/v1/files/" + *operation.remote_file_id,
                                        authorized());
            if (!response) {
                return syncbox::Unexpected(transport_error(response.error(), "deleting"));
            }
            if (response->status == 401 || response->status == 403) {
                return syncbox::Unexpected(
                    EngineError{EngineFailure::Unauthorized, "the access token was rejected"});
            }
            // 404 means someone else already deleted it, which is the state
            // we wanted; treating that as a failure would retry forever.
            if (response->status != 200 && response->status != 404) {
                return syncbox::Unexpected(EngineError{
                    EngineFailure::Protocol, "deleting " + operation.relative_path +
                                                 " returned " +
                                                 std::to_string(response->status)});
            }

            const auto path = models::RelativePath::make(operation.relative_path);
            if (path) {
                if (auto forgotten = store_.forget_file(path->normalized()); !forgotten) {
                    return syncbox::Unexpected(
                        store_error(forgotten.error(), "forgetting a file"));
                }
            }
            ++stats.remote_deleted;
            return {};
        }

        case state::OperationType::Rename: {
            if (!operation.remote_file_id || !operation.target_path) {
                return syncbox::Unexpected(EngineError{
                    EngineFailure::Configuration, "a rename without a file id or destination"});
            }

            std::int64_t generation = 0;
            if (operation.base_version_id) {
                // Stored as text because the column is shared with upload
                // bases; a malformed value means a corrupt row, not a
                // generation of zero.
                try {
                    generation = std::stoll(*operation.base_version_id);
                } catch (const std::exception&) {
                    return syncbox::Unexpected(EngineError{
                        EngineFailure::Configuration,
                        "a rename carried an unusable generation '" +
                            *operation.base_version_id + "'"});
                }
            }

            auto response = client_.post_json(
                "/api/v1/sync/commit",
                nlohmann::json{{"operation", "rename"},
                               {"file_id", *operation.remote_file_id},
                               {"new_path", *operation.target_path},
                               {"expected_generation", generation}},
                operation.operation_id, authorized());
            if (!response) {
                return syncbox::Unexpected(transport_error(response.error(), "renaming"));
            }
            if (response->status == 401 || response->status == 403) {
                return syncbox::Unexpected(
                    EngineError{EngineFailure::Unauthorized, "the access token was rejected"});
            }
            if (response->status != 200) {
                return syncbox::Unexpected(EngineError{
                    EngineFailure::Protocol,
                    "renaming " + operation.relative_path + " returned " +
                        std::to_string(response->status) + ": " + response->body});
            }

            const auto from = models::RelativePath::make(operation.relative_path);
            const auto to = models::RelativePath::make(*operation.target_path);
            if (from && to) {
                if (auto moved = store_.move_file(from->normalized(), to->display(),
                                                   to->normalized());
                    !moved) {
                    return syncbox::Unexpected(store_error(moved.error(), "recording a rename"));
                }

                // The server bumped the generation; record it, or the next
                // rename of this file would be refused as stale.
                const auto body = response->json();
                if (body && body->contains("file")) {
                    auto stored = store_.find_file(to->normalized());
                    if (stored && stored->has_value()) {
                        auto record = **stored;
                        record.path_generation =
                            (*body)["file"].value("path_generation", record.path_generation);
                        if (auto saved = store_.put_file(record); !saved) {
                            return syncbox::Unexpected(
                                store_error(saved.error(), "recording a generation"));
                        }
                    }
                }
            }
            ++stats.remote_renamed;
            return {};
        }

        case state::OperationType::Download:
            // Downloads are driven by the change feed, which knows the
            // version; nothing queues one. Reaching here means a row from a
            // future version of the client.
            return syncbox::Unexpected(EngineError{
                EngineFailure::Configuration, "queued downloads are not supported"});
    }

    return syncbox::Unexpected(
        EngineError{EngineFailure::Configuration, "unknown operation type"});
}

// --- passes ---------------------------------------------------------------

Expected<PassStats, EngineError> Engine::run_once() {
    PassStats stats;

    if (auto pulled = pull(stats); !pulled) return syncbox::Unexpected(pulled.error());
    if (stopping()) return stats;

    if (auto scanned = scan_and_queue(stats); !scanned) {
        return syncbox::Unexpected(scanned.error());
    }
    if (stopping()) return stats;

    if (auto pushed = drain(stats); !pushed) return syncbox::Unexpected(pushed.error());

    if (on_pass_) on_pass_(stats);
    return stats;
}

Expected<void, EngineError> Engine::run() {
    while (!stopping()) {
        auto pass = run_once();
        if (!pass) {
            if (pass.error().kind == EngineFailure::Unauthorized) {
                return syncbox::Unexpected(pass.error());
            }
            spdlog::warn("pass failed ({}): {}", to_string(pass.error().kind),
                         pass.error().message);
        }

        // Sleep in slices so stop() is noticed promptly rather than after a
        // whole poll interval.
        const auto slice = std::chrono::milliseconds{100};
        auto remaining = config_.poll_interval;
        while (remaining.count() > 0 && !stopping()) {
            const auto step = std::min(slice, remaining);
            std::this_thread::sleep_for(step);
            remaining -= step;
        }
    }
    return {};
}

}  // namespace syncbox::sync
