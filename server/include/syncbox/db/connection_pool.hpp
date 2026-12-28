#pragma once

/// @file
/// A bounded pool of PostgreSQL connections (spec 17.4).
///
/// Bounded is the point. One connection per request would open and close a
/// TCP connection and re-authenticate on every call, and an unbounded pool
/// would let a traffic spike exhaust the server's `max_connections` and lock
/// out the operator along with everyone else.
///
/// libpqxx reaches into this interface, and into the repositories', because
/// a repository has to run inside the caller's transaction rather than open
/// its own: ADR-006 requires the event counter to be allocated in the same
/// transaction as the write it numbers. Keeping pqxx out of the repository
/// signatures would mean wrapping a transaction in an opaque handle, which
/// buys nothing here. It stays out of `http/` and out of route handlers,
/// which reach the database through the service layer.

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include <pqxx/transaction>

#include "syncbox/db/database_error.hpp"

namespace syncbox::db {

struct PoolConfig {
    /// libpq connection string or URI, e.g. postgresql://user:pw@host:5432/db
    std::string connection_string;

    /// Connections held open. Should be at or below the server's
    /// max_connections divided by the number of application instances.
    std::size_t size{8};

    /// How long acquire() waits for a free connection before giving up.
    /// Failing fast here is better than queueing without bound: a caller that
    /// waits forever turns database saturation into an unresponsive server.
    std::chrono::milliseconds acquire_timeout{5000};
};

class ConnectionPool;

/// A borrowed connection, returned to the pool when it goes out of scope.
///
/// Move-only. A lease held across a blocking call starves every other caller,
/// so hold it for the length of one transaction and no longer.
class Lease {
public:
    Lease() = default;
    ~Lease();

    Lease(Lease&& other) noexcept;
    Lease& operator=(Lease&& other) noexcept;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    [[nodiscard]] pqxx::connection& operator*() const noexcept { return *connection_; }
    [[nodiscard]] pqxx::connection* operator->() const noexcept { return connection_; }
    [[nodiscard]] bool valid() const noexcept { return connection_ != nullptr; }

    /// Marks the connection as unusable, so it is replaced rather than
    /// returned to the pool. Used when an error leaves it in an unknown state.
    void discard() noexcept { discard_ = true; }

private:
    friend class ConnectionPool;
    Lease(std::shared_ptr<ConnectionPool> pool, pqxx::connection* connection);

    std::shared_ptr<ConnectionPool> pool_;
    pqxx::connection* connection_{nullptr};
    bool discard_{false};
};

class ConnectionPool : public std::enable_shared_from_this<ConnectionPool> {
public:
    /// Opens every connection up front, so a bad connection string or an
    /// unreachable database fails at startup rather than on the first
    /// request that happens to need the pool's last slot.
    static DbResult<std::shared_ptr<ConnectionPool>> create(PoolConfig config);

    ~ConnectionPool();

    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;

    [[nodiscard]] DbResult<Lease> acquire();

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] std::size_t available() const;

    /// Closes everything. In-flight leases remain valid until released, then
    /// are destroyed rather than returned.
    void close();

    [[nodiscard]] const PoolConfig& config() const noexcept;

private:
    friend class Lease;
    struct Impl;

    explicit ConnectionPool(std::unique_ptr<Impl> impl);
    void release(pqxx::connection* connection, bool discard) noexcept;

    std::unique_ptr<Impl> impl_;
};

/// Runs @p work inside a transaction, retrying a serialization failure with
/// backoff (spec 17.2 applied to the database).
///
/// The callback receives a `pqxx::work&`. It must not commit: this function
/// commits when the callback returns without error, and rolls back otherwise.
/// A callback that commits itself would be retried against a committed
/// transaction, which is how a retry turns into a double write.
DbResult<void> with_transaction(ConnectionPool& pool,
                                const std::function<DbResult<void>(pqxx::work&)>& work,
                                int max_attempts = 3);

}  // namespace syncbox::db
