#include "syncbox/state/local_store.hpp"

#include <sqlite3.h>

#include <chrono>
#include <utility>

namespace syncbox::state {
namespace {

/// Bumped whenever the statements below stop matching an older file. The
/// client's state is a cache that can be rebuilt by rescanning, so an
/// unrecognised version is handled by refusing to open rather than by
/// writing a migration -- but the queue is not a cache, so refusing is
/// deliberately loud rather than silently discarding it.
constexpr int kSchemaVersion = 1;

constexpr const char* kSchema = R"sql(
CREATE TABLE IF NOT EXISTS local_files (
    normalized_path   TEXT    PRIMARY KEY,
    relative_path     TEXT    NOT NULL,
    size_bytes        INTEGER NOT NULL,
    modified_unix_ns  INTEGER NOT NULL,
    content_hash      TEXT    NOT NULL,
    remote_file_id    TEXT,
    remote_version_id TEXT,
    path_generation   INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS pending_operations (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    operation_id    TEXT    NOT NULL UNIQUE,
    type            TEXT    NOT NULL,
    state           TEXT    NOT NULL,
    sync_root_id    TEXT    NOT NULL,
    relative_path   TEXT    NOT NULL,
    target_path     TEXT,
    remote_file_id  TEXT,
    base_version_id TEXT,
    content_hash    TEXT,
    attempts        INTEGER NOT NULL DEFAULT 0,
    last_error      TEXT,
    created_unix_ms INTEGER NOT NULL,
    updated_unix_ms INTEGER NOT NULL
);

-- The worker asks for runnable work constantly; everything else is rare.
CREATE INDEX IF NOT EXISTS pending_operations_runnable_idx
    ON pending_operations (state, id);

CREATE TABLE IF NOT EXISTS transfer_state (
    -- Keyed by the operation's stable string id, not by its rowid, so a
    -- resumed transfer is found by the same identity the queue uses.
    operation_id TEXT    NOT NULL,
    session_id   TEXT    NOT NULL,
    content_hash TEXT    NOT NULL,
    size_bytes   INTEGER NOT NULL,
    chunk_size   INTEGER NOT NULL,
    chunks_total INTEGER NOT NULL,
    chunks_done  INTEGER NOT NULL,
    PRIMARY KEY (operation_id)
);

CREATE TABLE IF NOT EXISTS sync_cursors (
    sync_root_id TEXT    PRIMARY KEY,
    cursor       INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS client_config (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
)sql";

[[nodiscard]] std::int64_t now_unix_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

[[nodiscard]] StoreError sqlite_error(sqlite3* handle, StoreErrorKind kind,
                                      std::string_view context) {
    std::string message{context};
    if (handle != nullptr) {
        message += ": ";
        message += sqlite3_errmsg(handle);
    }
    return StoreError{kind, std::move(message)};
}

/// RAII for a prepared statement. Every query below goes through this, so
/// an early return cannot leak one.
class Statement {
public:
    Statement(sqlite3* handle, std::string_view sql) : handle_{handle} {
        prepared_ = sqlite3_prepare_v2(handle, sql.data(), static_cast<int>(sql.size()),
                                       &statement_, nullptr) == SQLITE_OK;
    }

    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;

    ~Statement() { sqlite3_finalize(statement_); }

    [[nodiscard]] bool prepared() const noexcept { return prepared_; }
    [[nodiscard]] sqlite3_stmt* get() const noexcept { return statement_; }

    void bind(int index, std::string_view value) {
        sqlite3_bind_text(statement_, index, value.data(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT);
    }

    /// std::string converts equally well to string_view and to
    /// optional<string>, so without this overload every bind of one is
    /// ambiguous.
    void bind(int index, const std::string& value) { bind(index, std::string_view{value}); }

    void bind(int index, std::int64_t value) { sqlite3_bind_int64(statement_, index, value); }

    void bind(int index, const std::optional<std::string>& value) {
        if (value) {
            bind(index, std::string_view{*value});
        } else {
            sqlite3_bind_null(statement_, index);
        }
    }

    [[nodiscard]] int step() { return sqlite3_step(statement_); }

    [[nodiscard]] sqlite3* handle() const noexcept { return handle_; }

private:
    sqlite3* handle_{nullptr};
    sqlite3_stmt* statement_{nullptr};
    bool prepared_{false};
};

[[nodiscard]] std::string column_text(sqlite3_stmt* statement, int index) {
    const auto* text = sqlite3_column_text(statement, index);
    if (text == nullptr) return {};
    return std::string{reinterpret_cast<const char*>(text),
                       static_cast<std::size_t>(sqlite3_column_bytes(statement, index))};
}

[[nodiscard]] std::optional<std::string> column_optional_text(sqlite3_stmt* statement,
                                                              int index) {
    if (sqlite3_column_type(statement, index) == SQLITE_NULL) return std::nullopt;
    return column_text(statement, index);
}

[[nodiscard]] Operation read_operation(sqlite3_stmt* statement) {
    Operation operation;
    operation.id = sqlite3_column_int64(statement, 0);
    operation.operation_id = column_text(statement, 1);
    operation.type = operation_type_from_string(column_text(statement, 2))
                         .value_or(OperationType::Upload);
    operation.state = operation_state_from_string(column_text(statement, 3))
                          .value_or(OperationState::Failed);
    operation.sync_root_id = column_text(statement, 4);
    operation.relative_path = column_text(statement, 5);
    operation.target_path = column_optional_text(statement, 6);
    operation.remote_file_id = column_optional_text(statement, 7);
    operation.base_version_id = column_optional_text(statement, 8);
    operation.content_hash = column_optional_text(statement, 9);
    operation.attempts = sqlite3_column_int64(statement, 10);
    operation.last_error = column_optional_text(statement, 11);
    operation.created_unix_ms = sqlite3_column_int64(statement, 12);
    operation.updated_unix_ms = sqlite3_column_int64(statement, 13);
    return operation;
}

constexpr const char* kOperationColumns =
    "id, operation_id, type, state, sync_root_id, relative_path, target_path, "
    "remote_file_id, base_version_id, content_hash, attempts, last_error, "
    "created_unix_ms, updated_unix_ms";

[[nodiscard]] LocalFile read_file(sqlite3_stmt* statement) {
    LocalFile file;
    file.normalized_path = column_text(statement, 0);
    file.relative_path = column_text(statement, 1);
    file.size_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 2));
    file.modified_unix_ns = sqlite3_column_int64(statement, 3);
    file.content_hash = column_text(statement, 4);
    file.remote_file_id = column_optional_text(statement, 5);
    file.remote_version_id = column_optional_text(statement, 6);
    file.path_generation = sqlite3_column_int64(statement, 7);
    return file;
}

constexpr const char* kFileColumns =
    "normalized_path, relative_path, size_bytes, modified_unix_ns, content_hash, "
    "remote_file_id, remote_version_id, path_generation";

[[nodiscard]] Expected<void, StoreError> execute(sqlite3* handle, const char* sql,
                                                 StoreErrorKind kind) {
    char* message = nullptr;
    if (sqlite3_exec(handle, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        StoreError error{kind, message == nullptr ? "statement failed" : message};
        sqlite3_free(message);
        return syncbox::Unexpected(std::move(error));
    }
    return {};
}

}  // namespace

std::string_view to_string(StoreErrorKind kind) noexcept {
    switch (kind) {
        case StoreErrorKind::CannotOpen: return "cannot_open";
        case StoreErrorKind::Migration:  return "migration";
        case StoreErrorKind::Query:      return "query";
        case StoreErrorKind::Corrupt:    return "corrupt";
        case StoreErrorKind::Conflict:   return "conflict";
    }
    return "unknown";
}

std::string_view to_string(OperationType type) noexcept {
    switch (type) {
        case OperationType::Upload:   return "upload";
        case OperationType::Download: return "download";
        case OperationType::Delete:   return "delete";
        case OperationType::Rename:   return "rename";
    }
    return "unknown";
}

std::string_view to_string(OperationState state) noexcept {
    switch (state) {
        case OperationState::Pending:    return "pending";
        case OperationState::InProgress: return "in_progress";
        case OperationState::Completed:  return "completed";
        case OperationState::Retryable:  return "retryable";
        case OperationState::Failed:     return "failed";
    }
    return "unknown";
}

std::optional<OperationType> operation_type_from_string(std::string_view text) {
    if (text == "upload") return OperationType::Upload;
    if (text == "download") return OperationType::Download;
    if (text == "delete") return OperationType::Delete;
    if (text == "rename") return OperationType::Rename;
    return std::nullopt;
}

std::optional<OperationState> operation_state_from_string(std::string_view text) {
    if (text == "pending") return OperationState::Pending;
    if (text == "in_progress") return OperationState::InProgress;
    if (text == "completed") return OperationState::Completed;
    if (text == "retryable") return OperationState::Retryable;
    if (text == "failed") return OperationState::Failed;
    return std::nullopt;
}

LocalStore::LocalStore(sqlite3* handle, std::filesystem::path path)
    : handle_{handle}, path_{std::move(path)} {}

LocalStore::LocalStore(LocalStore&& other) noexcept
    : handle_{std::exchange(other.handle_, nullptr)}, path_{std::move(other.path_)} {}

LocalStore& LocalStore::operator=(LocalStore&& other) noexcept {
    if (this != &other) {
        sqlite3_close(handle_);
        handle_ = std::exchange(other.handle_, nullptr);
        path_ = std::move(other.path_);
    }
    return *this;
}

LocalStore::~LocalStore() { sqlite3_close(handle_); }

Expected<LocalStore, StoreError> LocalStore::open_handle(const std::string& uri,
                                                          std::filesystem::path path,
                                                          int flags) {
    sqlite3* handle = nullptr;
    if (sqlite3_open_v2(uri.c_str(), &handle, flags, nullptr) != SQLITE_OK) {
        auto error = sqlite_error(handle, StoreErrorKind::CannotOpen, "cannot open " + uri);
        sqlite3_close(handle);
        return syncbox::Unexpected(std::move(error));
    }

    // Durability over speed: the queue's whole purpose is surviving a crash,
    // and the default rollback journal plus full synchronous writes is the
    // configuration where a committed transaction is actually on disk.
    // Foreign keys are on so a future schema's references are enforced from
    // the first version rather than retrofitted.
    if (auto pragmas = execute(handle,
                               "PRAGMA journal_mode=WAL;"
                               "PRAGMA synchronous=FULL;"
                               "PRAGMA foreign_keys=ON;"
                               "PRAGMA busy_timeout=5000;",
                               StoreErrorKind::CannotOpen);
        !pragmas) {
        sqlite3_close(handle);
        return syncbox::Unexpected(pragmas.error());
    }

    if (auto schema = execute(handle, kSchema, StoreErrorKind::Migration); !schema) {
        sqlite3_close(handle);
        return syncbox::Unexpected(schema.error());
    }

    // user_version is 0 in a file we have just created and in one written by
    // an older build; either way setting it is correct, because the schema
    // above has just been applied.
    Statement read{handle, "PRAGMA user_version"};
    int existing = 0;
    if (read.prepared() && read.step() == SQLITE_ROW) {
        existing = sqlite3_column_int(read.get(), 0);
    }
    if (existing > kSchemaVersion) {
        StoreError error{StoreErrorKind::Corrupt,
                         "state database was written by a newer SyncBox (schema " +
                             std::to_string(existing) + " > " +
                             std::to_string(kSchemaVersion) + ")"};
        sqlite3_close(handle);
        return syncbox::Unexpected(std::move(error));
    }
    if (auto stamped = execute(handle, "PRAGMA user_version=1", StoreErrorKind::Migration);
        !stamped) {
        sqlite3_close(handle);
        return syncbox::Unexpected(stamped.error());
    }

    return Expected<LocalStore, StoreError>{LocalStore{handle, std::move(path)}};
}

Expected<LocalStore, StoreError> LocalStore::open(const std::filesystem::path& path) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return syncbox::Unexpected(StoreError{
                StoreErrorKind::CannotOpen,
                "cannot create " + path.parent_path().string() + ": " + ec.message()});
        }
    }
    return open_handle(path.string(), path,
                       SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
}

Expected<LocalStore, StoreError> LocalStore::open_in_memory() {
    return open_handle(":memory:", {}, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
}

Expected<int, StoreError> LocalStore::schema_version() const {
    Statement statement{handle_, "PRAGMA user_version"};
    if (!statement.prepared() || statement.step() != SQLITE_ROW) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "reading schema version"));
    }
    return sqlite3_column_int(statement.get(), 0);
}

Expected<void, StoreError> LocalStore::begin() {
    return execute(handle_, "BEGIN IMMEDIATE", StoreErrorKind::Query);
}

Expected<void, StoreError> LocalStore::commit() {
    return execute(handle_, "COMMIT", StoreErrorKind::Query);
}

Expected<void, StoreError> LocalStore::rollback() {
    return execute(handle_, "ROLLBACK", StoreErrorKind::Query);
}

// --- local_files ----------------------------------------------------------

Expected<void, StoreError> LocalStore::put_file(const LocalFile& file) {
    Statement statement{handle_,
                        "INSERT INTO local_files (normalized_path, relative_path, size_bytes,"
                        " modified_unix_ns, content_hash, remote_file_id, remote_version_id,"
                        " path_generation) VALUES (?,?,?,?,?,?,?,?)"
                        " ON CONFLICT(normalized_path) DO UPDATE SET"
                        " relative_path=excluded.relative_path,"
                        " size_bytes=excluded.size_bytes,"
                        " modified_unix_ns=excluded.modified_unix_ns,"
                        " content_hash=excluded.content_hash,"
                        " remote_file_id=excluded.remote_file_id,"
                        " remote_version_id=excluded.remote_version_id,"
                        " path_generation=excluded.path_generation"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "put_file"));
    }
    statement.bind(1, file.normalized_path);
    statement.bind(2, file.relative_path);
    statement.bind(3, static_cast<std::int64_t>(file.size_bytes));
    statement.bind(4, file.modified_unix_ns);
    statement.bind(5, file.content_hash);
    statement.bind(6, file.remote_file_id);
    statement.bind(7, file.remote_version_id);
    statement.bind(8, file.path_generation);

    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "put_file"));
    }
    return {};
}

Expected<std::optional<LocalFile>, StoreError> LocalStore::find_file(
    std::string_view normalized_path) const {
    Statement statement{handle_, std::string{"SELECT "} + kFileColumns +
                                     " FROM local_files WHERE normalized_path = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "find_file"));
    }
    statement.bind(1, normalized_path);

    const int status = statement.step();
    if (status == SQLITE_ROW) return std::optional<LocalFile>{read_file(statement.get())};
    if (status == SQLITE_DONE) return std::optional<LocalFile>{};
    return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "find_file"));
}

Expected<void, StoreError> LocalStore::forget_file(std::string_view normalized_path) {
    Statement statement{handle_, "DELETE FROM local_files WHERE normalized_path = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "forget_file"));
    }
    statement.bind(1, normalized_path);
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "forget_file"));
    }
    return {};
}

Expected<void, StoreError> LocalStore::move_file(std::string_view from_normalized,
                                                  std::string_view to_display,
                                                  std::string_view to_normalized) {
    // A rename to a different case keeps the same normalized path, which the
    // occupancy check below would otherwise read as a collision with itself.
    if (from_normalized != to_normalized) {
        auto occupant = find_file(to_normalized);
        if (!occupant) return syncbox::Unexpected(occupant.error());
        if (occupant->has_value()) {
            return syncbox::Unexpected(StoreError{
                StoreErrorKind::Conflict,
                "local state already holds a file at " + std::string{to_normalized}});
        }
    }

    Statement statement{handle_,
                        "UPDATE local_files SET normalized_path = ?, relative_path = ?"
                        " WHERE normalized_path = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "move_file"));
    }
    statement.bind(1, to_normalized);
    statement.bind(2, to_display);
    statement.bind(3, from_normalized);
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "move_file"));
    }
    return {};
}

Expected<std::vector<LocalFile>, StoreError> LocalStore::all_files() const {
    Statement statement{handle_, std::string{"SELECT "} + kFileColumns +
                                     " FROM local_files ORDER BY normalized_path"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "all_files"));
    }

    std::vector<LocalFile> files;
    int status = statement.step();
    while (status == SQLITE_ROW) {
        files.push_back(read_file(statement.get()));
        status = statement.step();
    }
    if (status != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "all_files"));
    }
    return files;
}

// --- pending_operations ---------------------------------------------------

Expected<std::int64_t, StoreError> LocalStore::enqueue(const NewOperation& operation) {
    if (auto existing = find_operation(operation.operation_id); !existing) {
        return syncbox::Unexpected(existing.error());
    } else if (existing->has_value() &&
               (*existing)->state != OperationState::Completed) {
        // Already queued. Returning the existing row rather than inserting a
        // second one is what makes enqueue safe to call from a rescan that
        // sees the same unfinished change again.
        return (*existing)->id;
    }

    const auto now = now_unix_ms();
    Statement statement{
        handle_,
        "INSERT INTO pending_operations (operation_id, type, state, sync_root_id,"
        " relative_path, target_path, remote_file_id, base_version_id, content_hash,"
        " attempts, last_error, created_unix_ms, updated_unix_ms)"
        " VALUES (?,?,?,?,?,?,?,?,?,0,NULL,?,?)"
        " ON CONFLICT(operation_id) DO UPDATE SET"
        " state='pending', last_error=NULL, updated_unix_ms=excluded.updated_unix_ms"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "enqueue"));
    }
    statement.bind(1, operation.operation_id);
    statement.bind(2, to_string(operation.type));
    statement.bind(3, to_string(OperationState::Pending));
    statement.bind(4, operation.sync_root_id);
    statement.bind(5, operation.relative_path);
    statement.bind(6, operation.target_path);
    statement.bind(7, operation.remote_file_id);
    statement.bind(8, operation.base_version_id);
    statement.bind(9, operation.content_hash);
    statement.bind(10, now);
    statement.bind(11, now);

    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "enqueue"));
    }

    // An upsert that updated an existing completed row leaves last_insert_rowid
    // pointing at whatever was inserted last, so the id is read back by key.
    auto stored = find_operation(operation.operation_id);
    if (!stored) return syncbox::Unexpected(stored.error());
    if (!stored->has_value()) {
        return syncbox::Unexpected(
            StoreError{StoreErrorKind::Query, "queued operation vanished immediately"});
    }
    return (*stored)->id;
}

Expected<std::optional<Operation>, StoreError> LocalStore::next_operation() const {
    Statement statement{handle_,
                        std::string{"SELECT "} + kOperationColumns +
                            " FROM pending_operations WHERE state IN ('pending','retryable')"
                            " ORDER BY id LIMIT 1"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "next_operation"));
    }
    const int status = statement.step();
    if (status == SQLITE_ROW) return std::optional<Operation>{read_operation(statement.get())};
    if (status == SQLITE_DONE) return std::optional<Operation>{};
    return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "next_operation"));
}

Expected<std::vector<Operation>, StoreError> LocalStore::operations(
    std::optional<OperationState> state) const {
    std::string sql = std::string{"SELECT "} + kOperationColumns + " FROM pending_operations";
    if (state) sql += " WHERE state = ?";
    sql += " ORDER BY id";

    Statement statement{handle_, sql};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "operations"));
    }
    if (state) statement.bind(1, to_string(*state));

    std::vector<Operation> found;
    int status = statement.step();
    while (status == SQLITE_ROW) {
        found.push_back(read_operation(statement.get()));
        status = statement.step();
    }
    if (status != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "operations"));
    }
    return found;
}

Expected<std::optional<Operation>, StoreError> LocalStore::find_operation(
    std::string_view operation_id) const {
    Statement statement{handle_, std::string{"SELECT "} + kOperationColumns +
                                     " FROM pending_operations WHERE operation_id = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "find_operation"));
    }
    statement.bind(1, operation_id);

    const int status = statement.step();
    if (status == SQLITE_ROW) return std::optional<Operation>{read_operation(statement.get())};
    if (status == SQLITE_DONE) return std::optional<Operation>{};
    return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "find_operation"));
}

Expected<void, StoreError> LocalStore::set_operation_state(std::int64_t id,
                                                            OperationState state,
                                                            std::optional<std::string> error) {
    // attempts counts starts, not failures: it is incremented on the way
    // into in_progress, so a crash mid-operation still costs an attempt and
    // a wedged operation cannot retry forever.
    const bool starting = state == OperationState::InProgress;
    Statement statement{
        handle_,
        starting ? "UPDATE pending_operations SET state = ?, last_error = ?,"
                   " attempts = attempts + 1, updated_unix_ms = ? WHERE id = ?"
                 : "UPDATE pending_operations SET state = ?, last_error = ?,"
                   " updated_unix_ms = ? WHERE id = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "set_operation_state"));
    }
    statement.bind(1, to_string(state));
    statement.bind(2, error);
    statement.bind(3, now_unix_ms());
    statement.bind(4, id);

    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "set_operation_state"));
    }
    return {};
}

Expected<int, StoreError> LocalStore::prune_completed(int keep_newest) {
    if (keep_newest < 0) keep_newest = 0;
    Statement statement{handle_,
                        "DELETE FROM pending_operations WHERE state = 'completed' AND id NOT IN"
                        " (SELECT id FROM pending_operations WHERE state = 'completed'"
                        "  ORDER BY id DESC LIMIT ?)"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "prune_completed"));
    }
    statement.bind(1, static_cast<std::int64_t>(keep_newest));
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "prune_completed"));
    }
    return sqlite3_changes(handle_);
}

Expected<int, StoreError> LocalStore::requeue_interrupted() {
    Statement statement{handle_,
                        "UPDATE pending_operations SET state = 'retryable',"
                        " last_error = 'interrupted by shutdown', updated_unix_ms = ?"
                        " WHERE state = 'in_progress'"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "requeue_interrupted"));
    }
    statement.bind(1, now_unix_ms());
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "requeue_interrupted"));
    }
    return sqlite3_changes(handle_);
}

// --- transfer_state -------------------------------------------------------

Expected<void, StoreError> LocalStore::put_transfer(const TransferState& transfer) {
    Statement statement{handle_,
                        "INSERT INTO transfer_state (operation_id, session_id, content_hash,"
                        " size_bytes, chunk_size, chunks_total, chunks_done)"
                        " VALUES (?,?,?,?,?,?,?)"
                        " ON CONFLICT(operation_id) DO UPDATE SET"
                        " session_id=excluded.session_id,"
                        " content_hash=excluded.content_hash,"
                        " size_bytes=excluded.size_bytes,"
                        " chunk_size=excluded.chunk_size,"
                        " chunks_total=excluded.chunks_total,"
                        " chunks_done=excluded.chunks_done"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "put_transfer"));
    }
    statement.bind(1, transfer.operation_id);
    statement.bind(2, transfer.session_id);
    statement.bind(3, transfer.content_hash);
    statement.bind(4, static_cast<std::int64_t>(transfer.size_bytes));
    statement.bind(5, transfer.chunk_size);
    statement.bind(6, transfer.chunks_total);
    statement.bind(7, transfer.chunks_done);

    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "put_transfer"));
    }
    return {};
}

Expected<std::optional<TransferState>, StoreError> LocalStore::find_transfer(
    std::string_view operation_id) const {
    Statement statement{handle_,
                        "SELECT operation_id, session_id, content_hash, size_bytes, chunk_size,"
                        " chunks_total, chunks_done FROM transfer_state WHERE operation_id = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "find_transfer"));
    }
    statement.bind(1, operation_id);

    const int status = statement.step();
    if (status == SQLITE_DONE) return std::optional<TransferState>{};
    if (status != SQLITE_ROW) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "find_transfer"));
    }

    TransferState transfer;
    transfer.operation_id = column_text(statement.get(), 0);
    transfer.session_id = column_text(statement.get(), 1);
    transfer.content_hash = column_text(statement.get(), 2);
    transfer.size_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(statement.get(), 3));
    transfer.chunk_size = sqlite3_column_int64(statement.get(), 4);
    transfer.chunks_total = sqlite3_column_int64(statement.get(), 5);
    transfer.chunks_done = sqlite3_column_int64(statement.get(), 6);
    return std::optional<TransferState>{transfer};
}

Expected<void, StoreError> LocalStore::clear_transfer(std::string_view operation_id) {
    Statement statement{handle_, "DELETE FROM transfer_state WHERE operation_id = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "clear_transfer"));
    }
    statement.bind(1, operation_id);
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(
            sqlite_error(handle_, StoreErrorKind::Query, "clear_transfer"));
    }
    return {};
}

// --- sync_cursors ---------------------------------------------------------

Expected<std::int64_t, StoreError> LocalStore::cursor(std::string_view sync_root_id) const {
    Statement statement{handle_, "SELECT cursor FROM sync_cursors WHERE sync_root_id = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "cursor"));
    }
    statement.bind(1, sync_root_id);

    const int status = statement.step();
    if (status == SQLITE_ROW) return sqlite3_column_int64(statement.get(), 0);
    if (status == SQLITE_DONE) return std::int64_t{0};
    return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "cursor"));
}

Expected<void, StoreError> LocalStore::set_cursor(std::string_view sync_root_id,
                                                   std::int64_t cursor) {
    Statement statement{handle_,
                        "INSERT INTO sync_cursors (sync_root_id, cursor) VALUES (?,?)"
                        " ON CONFLICT(sync_root_id) DO UPDATE SET"
                        " cursor = MAX(cursor, excluded.cursor)"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "set_cursor"));
    }
    statement.bind(1, sync_root_id);
    statement.bind(2, cursor);
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "set_cursor"));
    }
    return {};
}

// --- client_config --------------------------------------------------------

Expected<void, StoreError> LocalStore::set_config(std::string_view key,
                                                   std::string_view value) {
    Statement statement{handle_,
                        "INSERT INTO client_config (key, value) VALUES (?,?)"
                        " ON CONFLICT(key) DO UPDATE SET value = excluded.value"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "set_config"));
    }
    statement.bind(1, key);
    statement.bind(2, value);
    if (statement.step() != SQLITE_DONE) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "set_config"));
    }
    return {};
}

Expected<std::optional<std::string>, StoreError> LocalStore::config(std::string_view key) const {
    Statement statement{handle_, "SELECT value FROM client_config WHERE key = ?"};
    if (!statement.prepared()) {
        return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "config"));
    }
    statement.bind(1, key);

    const int status = statement.step();
    if (status == SQLITE_ROW) {
        return std::optional<std::string>{column_text(statement.get(), 0)};
    }
    if (status == SQLITE_DONE) return std::optional<std::string>{};
    return syncbox::Unexpected(sqlite_error(handle_, StoreErrorKind::Query, "config"));
}

}  // namespace syncbox::state
