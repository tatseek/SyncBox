#include "syncbox/db/database_error.hpp"

namespace syncbox::db {

std::string_view to_string(DbErrorKind kind) {
    switch (kind) {
        case DbErrorKind::Config:        return "config";
        case DbErrorKind::Connect:       return "connect";
        case DbErrorKind::Timeout:       return "timeout";
        case DbErrorKind::Query:         return "query";
        case DbErrorKind::Conflict:      return "conflict";
        case DbErrorKind::Serialization: return "serialization";
        case DbErrorKind::NotFound:      return "not_found";
        case DbErrorKind::Integrity:     return "integrity";
    }
    return "query";
}

bool is_retryable(DbErrorKind kind) {
    // Only these can succeed on a second attempt without the caller changing
    // anything. A conflict will conflict again; an integrity violation is a
    // bug in the caller.
    return kind == DbErrorKind::Serialization || kind == DbErrorKind::Connect ||
           kind == DbErrorKind::Timeout;
}

DbErrorKind classify_sqlstate(std::string_view sqlstate) {
    if (sqlstate.size() < 2) return DbErrorKind::Query;

    // Class 40: transaction rollback. 40001 serialization_failure and 40P01
    // deadlock_detected are both worth retrying.
    if (sqlstate == "40001" || sqlstate == "40P01") return DbErrorKind::Serialization;

    // Class 08: connection exception.
    if (sqlstate.substr(0, 2) == "08") return DbErrorKind::Connect;

    if (sqlstate == "23505") return DbErrorKind::Conflict;   // unique_violation

    // Other class 23 integrity violations: foreign key, check, not null.
    if (sqlstate.substr(0, 2) == "23") return DbErrorKind::Integrity;

    // Class 57: operator intervention, including query_canceled (57014).
    if (sqlstate == "57014") return DbErrorKind::Timeout;

    return DbErrorKind::Query;
}

}  // namespace syncbox::db
