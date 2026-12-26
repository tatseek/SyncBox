#include "syncbox/filesystem/file_identity.hpp"

#include <array>
#include <cstdio>
#include <system_error>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace syncbox::filesystem {

std::string FileIdentity::to_string() const {
    std::array<char, 40> buffer{};
    const int written = std::snprintf(buffer.data(), buffer.size(), "%llx:%llx",
                                      static_cast<unsigned long long>(volume_id),
                                      static_cast<unsigned long long>(file_id));
    if (written <= 0) {
        return {};
    }
    return std::string{buffer.data(), static_cast<std::size_t>(written)};
}

#if defined(_WIN32)

bool file_identity_supported() noexcept { return true; }

std::optional<FileIdentity> read_file_identity(const std::filesystem::path& path) {
    // FILE_FLAG_BACKUP_SEMANTICS is required to obtain a handle to a
    // directory. FILE_FLAG_OPEN_REPARSE_POINT stops the call resolving a
    // symlink, so the identity describes the link rather than its target
    // (spec section 11.3: do not follow symlinks by default).
    const HANDLE handle = ::CreateFileW(
        path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);

    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = ::GetFileInformationByHandle(handle, &info);
    ::CloseHandle(handle);

    if (ok == FALSE) {
        return std::nullopt;
    }

    FileIdentity identity;
    identity.volume_id = info.dwVolumeSerialNumber;
    identity.file_id = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) |
                       static_cast<std::uint64_t>(info.nFileIndexLow);
    return identity;
}

#else

// POSIX identity is (st_dev, st_ino), which std::filesystem does not expose
// portably. Filled in when the Linux client is built; until then callers fall
// back to delete-plus-create, which read_file_identity returning nullopt
// already signals.
bool file_identity_supported() noexcept { return false; }

std::optional<FileIdentity> read_file_identity(const std::filesystem::path&) {
    return std::nullopt;
}

#endif

}  // namespace syncbox::filesystem
