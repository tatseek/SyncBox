/// @file
/// Users, devices and refresh tokens.

#include <chrono>

#include <pqxx/pqxx>

#include "syncbox/db/repositories.hpp"
#include "syncbox/models/uuid.hpp"

namespace syncbox::db {
namespace {

DbError from_sql(const pqxx::sql_error& e) {
    const std::string state{e.sqlstate()};
    return DbError{classify_sqlstate(state), e.what(), state};
}

template <typename Field>
models::UnixSeconds to_unix(const Field& field) {
    return field.is_null() ? 0 : field.template as<models::UnixSeconds>();
}

template <typename Field>
std::optional<models::UnixSeconds> to_optional_unix(const Field& field) {
    if (field.is_null()) return std::nullopt;
    return field.template as<models::UnixSeconds>();
}

template <typename Field>
std::optional<std::string> to_optional_string(const Field& field) {
    if (field.is_null()) return std::nullopt;
    return field.template as<std::string>();
}

template <typename Row>
models::User read_user(const Row& row) {
    models::User user;
    user.id = row[0].template as<std::string>();
    user.email = row[1].template as<std::string>();
    user.email_folded = row[2].template as<std::string>();
    user.password_hash = row[3].template as<std::string>();
    user.created_at = to_unix(row[4]);
    return user;
}

constexpr const char* kUserColumns =
    "id, email, email_folded, password_hash, extract(epoch from created_at)::bigint";

template <typename Row>
models::Device read_device(const Row& row) {
    models::Device device;
    device.id = row[0].template as<std::string>();
    device.user_id = row[1].template as<std::string>();
    device.device_name = row[2].template as<std::string>();
    device.platform = row[3].template as<std::string>();
    device.last_seen_at = to_optional_unix(row[4]);
    device.revoked_at = to_optional_unix(row[5]);
    device.created_at = to_unix(row[6]);
    return device;
}

constexpr const char* kDeviceColumns =
    "id, user_id, device_name, platform, "
    "extract(epoch from last_seen_at)::bigint, "
    "extract(epoch from revoked_at)::bigint, "
    "extract(epoch from created_at)::bigint";

template <typename Row>
models::RefreshToken read_token(const Row& row) {
    models::RefreshToken token;
    token.id = row[0].template as<std::string>();
    token.user_id = row[1].template as<std::string>();
    token.device_id = row[2].template as<std::string>();
    token.token_hash = row[3].template as<std::string>();
    token.issued_at = to_unix(row[4]);
    token.expires_at = to_unix(row[5]);
    token.revoked_at = to_optional_unix(row[6]);
    token.replaced_by = to_optional_string(row[7]);
    return token;
}

constexpr const char* kTokenColumns =
    "id, user_id, device_id, token_hash, "
    "extract(epoch from issued_at)::bigint, "
    "extract(epoch from expires_at)::bigint, "
    "extract(epoch from revoked_at)::bigint, replaced_by";

}  // namespace

std::string fold_email(std::string_view email) {
    std::string folded;
    folded.reserve(email.size());
    for (char c : email) {
        folded.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return folded;
}

// --- users -----------------------------------------------------------------

namespace users {

DbResult<models::User> create(pqxx::work& tx, std::string_view email,
                              std::string_view password_hash) {
    try {
        const std::string id = generate_uuid();
        const std::string folded = fold_email(email);

        const auto result = tx.exec(
            "INSERT INTO users (id, email, email_folded, password_hash) "
            "VALUES ($1, $2, $3, $4) RETURNING " +
                std::string{kUserColumns},
            pqxx::params{id, std::string{email}, folded, std::string{password_hash}});

        return read_user(result.one_row());
    } catch (const pqxx::sql_error& e) {
        auto error = from_sql(e);
        if (error.kind == DbErrorKind::Conflict) error.message = "that email is already registered";
        return Unexpected<DbError>{error};
    } catch (const std::exception& e) {
        return Unexpected<DbError>{DbError{DbErrorKind::Query, e.what(), {}}};
    }
}

DbResult<std::optional<models::User>> find_by_email(pqxx::work& tx, std::string_view email) {
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kUserColumns} + " FROM users WHERE email_folded = $1",
                    pqxx::params{fold_email(email)});
        if (result.empty()) return std::optional<models::User>{};
        return std::optional<models::User>{read_user(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::User>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::User>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kUserColumns} + " FROM users WHERE id = $1",
                    pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::User>{};
        return std::optional<models::User>{read_user(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace users

// --- devices ---------------------------------------------------------------

namespace devices {

DbResult<models::Device> create(pqxx::work& tx, std::string_view user_id,
                                std::string_view device_name, std::string_view platform) {
    try {
        const std::string id = generate_uuid();
        const auto result = tx.exec(
            "INSERT INTO devices (id, user_id, device_name, platform) "
            "VALUES ($1, $2, $3, $4) RETURNING " +
                std::string{kDeviceColumns},
            pqxx::params{id, std::string{user_id}, std::string{device_name},
                         std::string{platform}});
        return read_device(result.one_row());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::Device>> find_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return std::optional<models::Device>{};
    try {
        const auto result =
            tx.exec("SELECT " + std::string{kDeviceColumns} + " FROM devices WHERE id = $1",
                    pqxx::params{std::string{id}});
        if (result.empty()) return std::optional<models::Device>{};
        return std::optional<models::Device>{read_device(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::vector<models::Device>> list_for_user(pqxx::work& tx, std::string_view user_id,
                                                    bool include_revoked) {
    try {
        const std::string sql = "SELECT " + std::string{kDeviceColumns} +
                                " FROM devices WHERE user_id = $1" +
                                (include_revoked ? "" : " AND revoked_at IS NULL") +
                                " ORDER BY created_at";
        std::vector<models::Device> devices;
        for (const auto& row : tx.exec(sql, pqxx::params{std::string{user_id}})) {
            devices.push_back(read_device(row));
        }
        return devices;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<bool> revoke(pqxx::work& tx, std::string_view user_id, std::string_view device_id) {
    if (!is_uuid(device_id)) return false;
    try {
        // The user_id predicate is the authorization check: without it, any
        // authenticated caller could revoke any device by guessing an id.
        const auto result = tx.exec(
            "UPDATE devices SET revoked_at = now() "
            "WHERE id = $1 AND user_id = $2 AND revoked_at IS NULL",
            pqxx::params{std::string{device_id}, std::string{user_id}});
        return result.affected_rows() > 0;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<void> touch_last_seen(pqxx::work& tx, std::string_view device_id) {
    if (!is_uuid(device_id)) return {};
    try {
        tx.exec("UPDATE devices SET last_seen_at = now() WHERE id = $1",
                pqxx::params{std::string{device_id}});
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<bool> is_active(pqxx::work& tx, std::string_view device_id) {
    if (!is_uuid(device_id)) return false;
    try {
        const auto result =
            tx.exec("SELECT 1 FROM devices WHERE id = $1 AND revoked_at IS NULL",
                    pqxx::params{std::string{device_id}});
        return !result.empty();
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace devices

// --- refresh tokens --------------------------------------------------------

namespace refresh_tokens {

DbResult<models::RefreshToken> create(pqxx::work& tx, std::string_view user_id,
                                      std::string_view device_id, std::string_view token_hash,
                                      models::UnixSeconds expires_at) {
    try {
        const std::string id = generate_uuid();
        const auto result = tx.exec(
            "INSERT INTO refresh_tokens (id, user_id, device_id, token_hash, expires_at) "
            "VALUES ($1, $2, $3, $4, to_timestamp($5)) RETURNING " +
                std::string{kTokenColumns},
            pqxx::params{id, std::string{user_id}, std::string{device_id},
                         std::string{token_hash}, expires_at});
        return read_token(result.one_row());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<std::optional<models::RefreshToken>> find_by_hash(pqxx::work& tx,
                                                           std::string_view token_hash) {
    try {
        const auto result = tx.exec(
            "SELECT " + std::string{kTokenColumns} + " FROM refresh_tokens WHERE token_hash = $1",
            pqxx::params{std::string{token_hash}});
        if (result.empty()) return std::optional<models::RefreshToken>{};
        return std::optional<models::RefreshToken>{read_token(result[0])};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<void> mark_rotated(pqxx::work& tx, std::string_view old_id, std::string_view new_id) {
    try {
        tx.exec(
            "UPDATE refresh_tokens SET replaced_by = $2, revoked_at = now() "
            "WHERE id = $1 AND revoked_at IS NULL",
            pqxx::params{std::string{old_id}, std::string{new_id}});
        return {};
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<int> revoke_all_for_device(pqxx::work& tx, std::string_view device_id) {
    if (!is_uuid(device_id)) return 0;
    try {
        const auto result =
            tx.exec("UPDATE refresh_tokens SET revoked_at = now() "
                    "WHERE device_id = $1 AND revoked_at IS NULL",
                    pqxx::params{std::string{device_id}});
        return static_cast<int>(result.affected_rows());
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

DbResult<bool> revoke_by_id(pqxx::work& tx, std::string_view id) {
    if (!is_uuid(id)) return false;
    try {
        const auto result =
            tx.exec("UPDATE refresh_tokens SET revoked_at = now() "
                    "WHERE id = $1 AND revoked_at IS NULL",
                    pqxx::params{std::string{id}});
        return result.affected_rows() > 0;
    } catch (const pqxx::sql_error& e) {
        return Unexpected<DbError>{from_sql(e)};
    }
}

}  // namespace refresh_tokens

}  // namespace syncbox::db
