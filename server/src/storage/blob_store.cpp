#include "syncbox/storage/blob_store.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <utility>

#include "syncbox/models/uuid.hpp"
#include "syncbox/utilities/sha256.hpp"

namespace syncbox::storage {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kCopyBlock = 256 * 1024;

StorageError io_error(std::string what, const std::error_code& ec) {
    return StorageError{StorageErrorKind::Io, std::move(what) + ": " + ec.message()};
}

StorageError invalid(std::string what) {
    return StorageError{StorageErrorKind::InvalidName, std::move(what)};
}

/// A unique scratch name. Random rather than a counter, so two processes
/// sharing a storage root cannot pick the same temporary file.
std::string temporary_suffix() { return ".tmp-" + generate_uuid(); }

}  // namespace

std::string_view to_string(StorageErrorKind kind) {
    switch (kind) {
        case StorageErrorKind::Configuration: return "configuration";
        case StorageErrorKind::InvalidName: return "invalid_name";
        case StorageErrorKind::NotFound: return "not_found";
        case StorageErrorKind::Io: return "io";
        case StorageErrorKind::HashMismatch: return "hash_mismatch";
        case StorageErrorKind::SizeMismatch: return "size_mismatch";
    }
    return "io";
}

bool is_sha256_hex(std::string_view text) noexcept {
    if (text.size() != utilities::Sha256::kHexLength) return false;
    for (const char c : text) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        // Uppercase is rejected rather than folded: one spelling of a hash
        // means one path, and two spellings would be two files holding the
        // same bytes with the refcount split between them.
        if (!digit && !lower) return false;
    }
    return true;
}

std::string chunk_filename(int index) {
    std::array<char, 24> buffer{};
    const int written = std::snprintf(buffer.data(), buffer.size(), "%06d.part", index);
    return std::string{buffer.data(), static_cast<std::size_t>(written < 0 ? 0 : written)};
}

// ---------------------------------------------------------------------------

StorageResult<BlobStore> BlobStore::open(fs::path root) {
    if (root.empty()) {
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::Configuration, "storage root is empty"}};
    }

    std::error_code ec;
    fs::create_directories(root / "blobs", ec);
    if (ec) {
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::Configuration,
                         "cannot create " + (root / "blobs").string() + ": " + ec.message()}};
    }
    fs::create_directories(root / "tmp" / "uploads", ec);
    if (ec) {
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::Configuration,
                         "cannot create the upload scratch directory: " + ec.message()}};
    }
    fs::create_directories(root / "tmp" / "assembly", ec);
    if (ec) {
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::Configuration,
                         "cannot create the assembly directory: " + ec.message()}};
    }

    // Prove it is writable now. Discovering otherwise on the first upload
    // means failing a request the server had already accepted.
    const auto probe = root / "tmp" / (".writable" + temporary_suffix());
    {
        std::ofstream out{probe, std::ios::binary};
        if (!out) {
            return Unexpected<StorageError>{StorageError{
                StorageErrorKind::Configuration, "storage root is not writable: " + root.string()}};
        }
    }
    fs::remove(probe, ec);

    auto canonical = fs::weakly_canonical(root, ec);
    return BlobStore{ec ? root : canonical};
}

StorageResult<std::string> BlobStore::storage_key(std::string_view user_id,
                                                  std::string_view content_hash) {
    const auto normalized_user = normalize_uuid(user_id);
    if (!normalized_user) return Unexpected<StorageError>{invalid("user id is not a UUID")};
    if (!is_sha256_hex(content_hash)) {
        return Unexpected<StorageError>{invalid("content hash is not 64 lowercase hex characters")};
    }

    // Two-character fan-out: a flat directory with a million blobs in it is
    // slow to list and, on some filesystems, slow to look up.
    return *normalized_user + "/" + std::string{content_hash.substr(0, 2)} + "/" +
           std::string{content_hash};
}

StorageResult<fs::path> BlobStore::blob_path(std::string_view key) const {
    // Re-derive rather than trust: a key that reached here through anything
    // but storage_key() would be the only way a path could be influenced
    // from outside, so it is parsed back into its parts and checked again.
    const auto first = key.find('/');
    if (first == std::string_view::npos) return Unexpected<StorageError>{invalid("malformed key")};
    const auto second = key.find('/', first + 1);
    if (second == std::string_view::npos) return Unexpected<StorageError>{invalid("malformed key")};

    const auto user = key.substr(0, first);
    const auto prefix = key.substr(first + 1, second - first - 1);
    const auto hash = key.substr(second + 1);

    if (!is_uuid(user)) return Unexpected<StorageError>{invalid("key does not start with a UUID")};
    if (!is_sha256_hex(hash)) return Unexpected<StorageError>{invalid("key has no valid digest")};
    if (prefix != hash.substr(0, 2)) {
        return Unexpected<StorageError>{invalid("key prefix does not match its digest")};
    }

    return root_ / "blobs" / std::string{user} / std::string{prefix} / std::string{hash};
}

bool BlobStore::blob_exists(std::string_view key) const {
    auto path = blob_path(key);
    if (!path) return false;
    std::error_code ec;
    return fs::is_regular_file(*path, ec);
}

StorageResult<std::uint64_t> BlobStore::blob_size(std::string_view key) const {
    auto path = blob_path(key);
    if (!path) return Unexpected<StorageError>{path.error()};

    std::error_code ec;
    const auto size = fs::file_size(*path, ec);
    if (ec) {
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::NotFound, "no such blob: " + std::string{key}}};
    }
    return static_cast<std::uint64_t>(size);
}

StorageResult<void> BlobStore::remove_blob(std::string_view key) const {
    auto path = blob_path(key);
    if (!path) return Unexpected<StorageError>{path.error()};

    std::error_code ec;
    fs::remove(*path, ec);
    if (ec) return Unexpected<StorageError>{io_error("cannot remove blob", ec)};
    return {};
}

// --- upload scratch space ---------------------------------------------------

fs::path BlobStore::session_directory(std::string_view session_id) const {
    return root_ / "tmp" / "uploads" / std::string{session_id};
}

StorageResult<void> BlobStore::begin_session(std::string_view session_id) const {
    if (!is_uuid(session_id)) {
        return Unexpected<StorageError>{invalid("session id is not a UUID")};
    }

    std::error_code ec;
    fs::create_directories(session_directory(session_id), ec);
    if (ec) return Unexpected<StorageError>{io_error("cannot create the session directory", ec)};
    return {};
}

StorageResult<std::string> BlobStore::write_chunk(std::string_view session_id, int index,
                                                  std::span<const std::byte> bytes) const {
    if (!is_uuid(session_id)) {
        return Unexpected<StorageError>{invalid("session id is not a UUID")};
    }
    if (index < 0 || index > kMaxChunkIndex) {
        return Unexpected<StorageError>{invalid("chunk index is out of range")};
    }

    const auto directory = session_directory(session_id);
    std::error_code ec;
    if (!fs::is_directory(directory, ec)) {
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::NotFound, "no scratch space for that session"}};
    }

    const auto final_path = directory / chunk_filename(index);
    const auto temporary = directory / (chunk_filename(index) + temporary_suffix());

    {
        std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
        if (!out) {
            return Unexpected<StorageError>{
                StorageError{StorageErrorKind::Io, "cannot open " + temporary.string()}};
        }
        if (!bytes.empty()) {
            out.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
        }
        out.flush();
        if (!out) {
            out.close();
            fs::remove(temporary, ec);
            return Unexpected<StorageError>{
                StorageError{StorageErrorKind::Io, "cannot write " + temporary.string()}};
        }
    }

    // Rename over whatever was there. A re-sent chunk is the same bytes by
    // the time it gets here -- the caller has already compared its digest --
    // so replacing is safe and makes the upload resumable.
    fs::rename(temporary, final_path, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Unexpected<StorageError>{io_error("cannot install the chunk", ec)};
    }

    return utilities::sha256_bytes(bytes);
}

bool BlobStore::has_chunk(std::string_view session_id, int index) const {
    if (!is_uuid(session_id) || index < 0 || index > kMaxChunkIndex) return false;
    std::error_code ec;
    return fs::is_regular_file(session_directory(session_id) / chunk_filename(index), ec);
}

StorageResult<AssembledBlob> BlobStore::assemble(std::string_view session_id, int chunk_count,
                                                 std::string_view expected_hash,
                                                 std::uint64_t expected_size,
                                                 std::string_view key) const {
    if (!is_uuid(session_id)) {
        return Unexpected<StorageError>{invalid("session id is not a UUID")};
    }
    if (chunk_count < 0 || chunk_count > kMaxChunkIndex + 1) {
        return Unexpected<StorageError>{invalid("chunk count is out of range")};
    }
    if (!is_sha256_hex(expected_hash)) {
        return Unexpected<StorageError>{invalid("expected hash is not a SHA-256 digest")};
    }

    auto destination = blob_path(key);
    if (!destination) return Unexpected<StorageError>{destination.error()};

    const auto directory = session_directory(session_id);
    const auto scratch =
        root_ / "tmp" / "assembly" / (std::string{session_id} + temporary_suffix());

    std::error_code ec;
    utilities::Sha256 digest;
    std::uint64_t total = 0;

    {
        std::ofstream out{scratch, std::ios::binary | std::ios::trunc};
        if (!out) {
            return Unexpected<StorageError>{
                StorageError{StorageErrorKind::Io, "cannot open the assembly file"}};
        }

        std::vector<char> buffer(kCopyBlock);
        for (int index = 0; index < chunk_count; ++index) {
            const auto part = directory / chunk_filename(index);
            std::ifstream in{part, std::ios::binary};
            if (!in) {
                out.close();
                fs::remove(scratch, ec);
                return Unexpected<StorageError>{StorageError{
                    StorageErrorKind::NotFound, "chunk " + std::to_string(index) + " is missing"}};
            }

            while (in) {
                in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto read = static_cast<std::size_t>(in.gcount());
                if (read == 0) break;

                digest.update(std::span<const std::byte>{
                    reinterpret_cast<const std::byte*>(buffer.data()), read});
                out.write(buffer.data(), static_cast<std::streamsize>(read));
                total += read;

                if (!out) {
                    out.close();
                    fs::remove(scratch, ec);
                    return Unexpected<StorageError>{
                        StorageError{StorageErrorKind::Io, "writing the assembled file failed"}};
                }
            }
            if (in.bad()) {
                out.close();
                fs::remove(scratch, ec);
                return Unexpected<StorageError>{StorageError{
                    StorageErrorKind::Io, "reading chunk " + std::to_string(index) + " failed"}};
            }
        }

        out.flush();
        if (!out) {
            out.close();
            fs::remove(scratch, ec);
            return Unexpected<StorageError>{
                StorageError{StorageErrorKind::Io, "flushing the assembled file failed"}};
        }
    }

    const std::string actual = digest.finish();

    // Length first: it is the cheaper mismatch to describe, and a client that
    // got the length wrong almost certainly got the content wrong too.
    if (total != expected_size) {
        fs::remove(scratch, ec);
        return Unexpected<StorageError>{
            StorageError{StorageErrorKind::SizeMismatch, "assembled " + std::to_string(total) +
                                                             " bytes, expected " +
                                                             std::to_string(expected_size)}};
    }
    if (actual != expected_hash) {
        // The bytes are discarded, never stored under the claimed hash. A
        // content-addressed store whose addresses can lie is not one.
        fs::remove(scratch, ec);
        return Unexpected<StorageError>{StorageError{
            StorageErrorKind::HashMismatch,
            "assembled content hashes to " + actual + ", not " + std::string{expected_hash}}};
    }

    fs::create_directories(destination->parent_path(), ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(scratch, ignored);
        return Unexpected<StorageError>{io_error("cannot create the blob directory", ec)};
    }

    if (fs::is_regular_file(*destination, ec)) {
        // Another upload of the same content won the race. Both copies are
        // byte-identical by construction, so keeping the installed one and
        // dropping ours is correct and avoids replacing a file a reader may
        // have open.
        std::error_code ignored;
        fs::remove(scratch, ignored);
        return AssembledBlob{actual, total, /*already_present=*/true};
    }

    fs::rename(scratch, *destination, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(scratch, ignored);
        return Unexpected<StorageError>{io_error("cannot install the blob", ec)};
    }

    return AssembledBlob{actual, total, /*already_present=*/false};
}

StorageResult<void> BlobStore::discard_session(std::string_view session_id) const {
    if (!is_uuid(session_id)) {
        return Unexpected<StorageError>{invalid("session id is not a UUID")};
    }

    std::error_code ec;
    fs::remove_all(session_directory(session_id), ec);
    if (ec) return Unexpected<StorageError>{io_error("cannot remove the session directory", ec)};
    return {};
}

StorageResult<std::vector<std::string>> BlobStore::stale_sessions(
    std::chrono::seconds older_than) const {
    std::vector<std::string> stale;
    std::error_code ec;

    const auto uploads = root_ / "tmp" / "uploads";
    const auto cutoff = fs::file_time_type::clock::now() - older_than;

    for (fs::directory_iterator it{uploads, ec}, end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;

        const std::string name = it->path().filename().string();
        // Anything not named like a session was not made by this code; it is
        // left alone rather than deleted on a guess.
        if (!is_uuid(name)) continue;

        const auto written = fs::last_write_time(it->path(), ec);
        if (ec) {
            ec.clear();
            continue;
        }
        if (written < cutoff) stale.push_back(name);
    }

    if (ec) return Unexpected<StorageError>{io_error("cannot scan the upload directory", ec)};
    return stale;
}

}  // namespace syncbox::storage
