#pragma once

/// @file
/// Database failures, classified by what a caller can do about them.

#include <string>
#include <string_view>

#include "syncbox/utilities/expected.hpp"

namespace syncbox::db {

enum class DbErrorKind {
    Config,         ///< The connection string or pool settings are unusable.
    Connect,        ///< The database could not be reached.
    Timeout,        ///< No connection became free within the acquire timeout.
    Query,          ///< SQL failed for a reason the caller cannot fix.
    Conflict,       ///< A unique constraint was violated: the caller lost a race.
    Serialization,  ///< Concurrent transactions conflicted; retrying may work.
    NotFound,       ///< The row a caller named does not exist.
    Integrity,      ///< A check or foreign-key constraint rejected the write.
};

std::string_view to_string(DbErrorKind kind);

/// True when the same transaction, run again, might succeed.
bool is_retryable(DbErrorKind kind);

struct DbError {
    DbErrorKind kind{DbErrorKind::Query};
    std::string message;

    /// The SQLSTATE the server returned, when there was one. Kept because the
    /// class alone loses information a log reader needs.
    std::string sqlstate;
};

template <typename T>
using DbResult = Expected<T, DbError>;

/// Maps a PostgreSQL SQLSTATE to a kind. Exposed for testing: the mapping is
/// the part most likely to be wrong, and it should not need a database to
/// check.
DbErrorKind classify_sqlstate(std::string_view sqlstate);

}  // namespace syncbox::db
