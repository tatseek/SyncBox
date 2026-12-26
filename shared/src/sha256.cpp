#include "syncbox/utilities/sha256.hpp"

#include <openssl/evp.h>

#include <array>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <vector>

namespace syncbox::utilities {
namespace {

constexpr std::array<char, 16> kHexDigits{'0', '1', '2', '3', '4', '5', '6', '7',
                                          '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};

[[nodiscard]] std::string to_hex(std::span<const unsigned char> bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char b : bytes) {
        out.push_back(kHexDigits[b >> 4]);
        out.push_back(kHexDigits[b & 0x0F]);
    }
    return out;
}

}  // namespace

std::string_view describe(HashError error) noexcept {
    switch (error) {
        case HashError::OpenFailed:
            return "file could not be opened for reading";
        case HashError::ReadFailed:
            return "an I/O error occurred while reading the file";
        case HashError::NotARegularFile:
            return "target is not a regular file";
        case HashError::DigestFailed:
            return "the SHA-256 implementation reported an error";
    }
    return "unknown hashing error";
}

/// Wraps the OpenSSL digest context so the header stays free of <openssl/*>.
struct Sha256::Impl {
    EVP_MD_CTX* ctx{nullptr};

    Impl() {
        ctx = EVP_MD_CTX_new();
        if (ctx == nullptr) {
            throw std::bad_alloc{};
        }
        if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
            EVP_MD_CTX_free(ctx);
            ctx = nullptr;
            throw std::runtime_error{"EVP_DigestInit_ex failed for SHA-256"};
        }
    }

    ~Impl() {
        if (ctx != nullptr) {
            EVP_MD_CTX_free(ctx);
        }
    }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;
};

Sha256::Sha256() : impl_(std::make_unique<Impl>()) {}
Sha256::~Sha256() = default;
Sha256::Sha256(Sha256&&) noexcept = default;
Sha256& Sha256::operator=(Sha256&&) noexcept = default;

void Sha256::update(std::span<const std::byte> data) {
    if (data.empty()) {
        return;
    }
    if (EVP_DigestUpdate(impl_->ctx, data.data(), data.size()) != 1) {
        throw std::runtime_error{"EVP_DigestUpdate failed"};
    }
}

void Sha256::update(std::string_view text) {
    update(std::as_bytes(std::span{text.data(), text.size()}));
}

std::string Sha256::finish() {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(impl_->ctx, digest.data(), &length) != 1) {
        throw std::runtime_error{"EVP_DigestFinal_ex failed"};
    }
    return to_hex(std::span{digest.data(), length});
}

Expected<std::string, HashError> sha256_file(const std::filesystem::path& path,
                                             std::size_t block_size) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec) {
        return Unexpected<HashError>{HashError::OpenFailed};
    }
    // Symlinks are not followed by default (spec section 11.3), and a
    // directory or device has no content hash.
    if (!std::filesystem::is_regular_file(status)) {
        return Unexpected<HashError>{HashError::NotARegularFile};
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return Unexpected<HashError>{HashError::OpenFailed};
    }

    if (block_size == 0) {
        block_size = 64 * 1024;
    }

    try {
        Sha256 hasher;
        std::vector<char> buffer(block_size);
        while (in) {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize got = in.gcount();
            if (got > 0) {
                hasher.update(std::as_bytes(
                    std::span{buffer.data(), static_cast<std::size_t>(got)}));
            }
        }
        // eof is the expected exit; anything else is a genuine read error.
        if (in.bad() || (!in.eof() && in.fail())) {
            return Unexpected<HashError>{HashError::ReadFailed};
        }
        return hasher.finish();
    } catch (const std::exception&) {
        return Unexpected<HashError>{HashError::DigestFailed};
    }
}

std::string sha256_bytes(std::span<const std::byte> data) {
    Sha256 hasher;
    hasher.update(data);
    return hasher.finish();
}

std::string sha256_string(std::string_view text) {
    Sha256 hasher;
    hasher.update(text);
    return hasher.finish();
}

}  // namespace syncbox::utilities
