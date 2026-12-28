#include "syncbox/db/connection_pool.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <pqxx/pqxx>
#include <spdlog/spdlog.h>

namespace syncbox::db {
namespace {

/// Turns a libpqxx exception into a DbError, keeping the SQLSTATE when the
/// exception carries one.
DbError from_exception(const std::exception& e) {
    if (const auto* sql = dynamic_cast<const pqxx::sql_error*>(&e)) {
        const std::string state{sql->sqlstate()};
        return DbError{classify_sqlstate(state), sql->what(), state};
    }
    if (dynamic_cast<const pqxx::broken_connection*>(&e) != nullptr) {
        return DbError{DbErrorKind::Connect, e.what(), {}};
    }
    return DbError{DbErrorKind::Query, e.what(), {}};
}

}  // namespace

// ---------------------------------------------------------------------------

struct ConnectionPool::Impl {
    PoolConfig config;

    mutable std::mutex mutex;
    std::condition_variable available_cv;

    std::vector<std::unique_ptr<pqxx::connection>> owned;  ///< Every connection.
    std::deque<pqxx::connection*> idle;                    ///< Those free to lend.
    bool closed{false};
};

// --- Lease -----------------------------------------------------------------

Lease::Lease(std::shared_ptr<ConnectionPool> pool, pqxx::connection* connection)
    : pool_(std::move(pool)), connection_(connection) {}

Lease::~Lease() {
    if (pool_ && connection_) pool_->release(connection_, discard_);
}

Lease::Lease(Lease&& other) noexcept
    : pool_(std::move(other.pool_)),
      connection_(std::exchange(other.connection_, nullptr)),
      discard_(std::exchange(other.discard_, false)) {}

Lease& Lease::operator=(Lease&& other) noexcept {
    if (this != &other) {
        if (pool_ && connection_) pool_->release(connection_, discard_);
        pool_ = std::move(other.pool_);
        connection_ = std::exchange(other.connection_, nullptr);
        discard_ = std::exchange(other.discard_, false);
    }
    return *this;
}

// --- ConnectionPool --------------------------------------------------------

ConnectionPool::ConnectionPool(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

ConnectionPool::~ConnectionPool() { close(); }

DbResult<std::shared_ptr<ConnectionPool>> ConnectionPool::create(PoolConfig config) {
    if (config.connection_string.empty()) {
        return Unexpected<DbError>{
            DbError{DbErrorKind::Config, "connection string is empty", {}}};
    }
    if (config.size == 0) {
        return Unexpected<DbError>{
            DbError{DbErrorKind::Config, "pool size must be at least 1", {}}};
    }

    auto impl = std::make_unique<Impl>();
    impl->config = std::move(config);

    // Open every connection now. A typo in the connection string should stop
    // the server at startup, not surface as a confusing failure under load.
    for (std::size_t i = 0; i < impl->config.size; ++i) {
        try {
            auto connection = std::make_unique<pqxx::connection>(impl->config.connection_string);
            if (!connection->is_open()) {
                return Unexpected<DbError>{
                    DbError{DbErrorKind::Connect, "connection opened but is not usable", {}}};
            }
            impl->idle.push_back(connection.get());
            impl->owned.push_back(std::move(connection));
        } catch (const std::exception& e) {
            auto error = from_exception(e);
            if (error.kind == DbErrorKind::Query) error.kind = DbErrorKind::Connect;
            error.message = "cannot open connection " + std::to_string(i + 1) + " of " +
                            std::to_string(impl->config.size) + ": " + error.message;
            return Unexpected<DbError>{error};
        }
    }

    const std::size_t opened = impl->owned.size();
    auto pool = std::shared_ptr<ConnectionPool>(new ConnectionPool(std::move(impl)));
    spdlog::info("database pool ready with {} connection(s)", opened);
    return pool;
}

DbResult<Lease> ConnectionPool::acquire() {
    std::unique_lock<std::mutex> lock(impl_->mutex);

    if (impl_->closed) {
        return Unexpected<DbError>{DbError{DbErrorKind::Config, "pool is closed", {}}};
    }

    const bool got = impl_->available_cv.wait_for(
        lock, impl_->config.acquire_timeout,
        [this] { return impl_->closed || !impl_->idle.empty(); });

    if (impl_->closed) {
        return Unexpected<DbError>{DbError{DbErrorKind::Config, "pool is closed", {}}};
    }
    if (!got || impl_->idle.empty()) {
        return Unexpected<DbError>{
            DbError{DbErrorKind::Timeout,
                    "no database connection became free within " +
                        std::to_string(impl_->config.acquire_timeout.count()) + " ms",
                    {}}};
    }

    pqxx::connection* connection = impl_->idle.front();
    impl_->idle.pop_front();
    return Lease{shared_from_this(), connection};
}

void ConnectionPool::release(pqxx::connection* connection, bool discard) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);

    if (impl_->closed) return;

    // A connection whose state is unknown is replaced rather than handed to
    // the next caller, who would inherit an open transaction or a broken
    // socket.
    if (discard || !connection->is_open()) {
        try {
            auto replacement = std::make_unique<pqxx::connection>(impl_->config.connection_string);
            pqxx::connection* raw = replacement.get();

            const auto it = std::find_if(
                impl_->owned.begin(), impl_->owned.end(),
                [connection](const auto& held) { return held.get() == connection; });
            if (it != impl_->owned.end()) *it = std::move(replacement);

            impl_->idle.push_back(raw);
            spdlog::warn("replaced a database connection left in an unusable state");
        } catch (const std::exception& e) {
            // The slot is lost until the pool is recreated. Say so loudly:
            // silently shrinking the pool turns into a timeout much later,
            // far from the cause.
            spdlog::error("cannot replace a failed database connection: {}", e.what());
        }
    } else {
        impl_->idle.push_back(connection);
    }

    impl_->available_cv.notify_one();
}

std::size_t ConnectionPool::size() const noexcept { return impl_->config.size; }

std::size_t ConnectionPool::available() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->idle.size();
}

void ConnectionPool::close() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->closed) return;
    impl_->closed = true;
    impl_->idle.clear();
    impl_->owned.clear();
    impl_->available_cv.notify_all();
}

const PoolConfig& ConnectionPool::config() const noexcept { return impl_->config; }

// ---------------------------------------------------------------------------

DbResult<void> with_transaction(ConnectionPool& pool,
                                const std::function<DbResult<void>(pqxx::work&)>& work,
                                int max_attempts) {
    DbError last{DbErrorKind::Query, "transaction was never attempted", {}};

    for (int attempt = 1; attempt <= std::max(1, max_attempts); ++attempt) {
        if (attempt > 1) {
            // Short, growing pause. A serialization failure means another
            // transaction won; retrying instantly usually loses again.
            std::this_thread::sleep_for(std::chrono::milliseconds{10 * attempt * attempt});
        }

        auto lease = pool.acquire();
        if (!lease) {
            last = lease.error();
            if (!is_retryable(last.kind)) return Unexpected<DbError>{last};
            continue;
        }

        try {
            pqxx::work transaction{**lease};

            auto result = work(transaction);
            if (!result) {
                transaction.abort();
                last = result.error();
                if (!is_retryable(last.kind)) return Unexpected<DbError>{last};
                continue;
            }

            transaction.commit();
            return {};
        } catch (const std::exception& e) {
            last = from_exception(e);
            if (last.kind == DbErrorKind::Connect) lease->discard();
            if (!is_retryable(last.kind)) return Unexpected<DbError>{last};
            spdlog::debug("retrying transaction after {}: {}", to_string(last.kind),
                          last.message);
        }
    }

    return Unexpected<DbError>{last};
}

}  // namespace syncbox::db
