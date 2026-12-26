#pragma once

#include <compare>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "syncbox/utilities/expected.hpp"

/// Logical paths inside a synchronization root.
///
/// See docs/decisions/ADR-005-path-case-and-normalization.md for the rules
/// implemented here and the reasoning behind them.
namespace syncbox::models {

/// Why a candidate path was refused. Ordered roughly by how early the check
/// runs; the first failing rule is the one reported.
enum class PathError {
    Empty,              ///< No path, or only separators.
    Absolute,           ///< Rooted path, or one carrying a drive letter.
    DotComponent,       ///< Contains "." as a component.
    TraversalComponent, ///< Contains ".." as a component.
    EmptyComponent,     ///< Contains "" between separators, e.g. "a//b".
    TrailingDotOrSpace, ///< A component ends in '.' or ' ' (Win32 strips these).
    ReservedName,       ///< Windows device name, e.g. CON, NUL, COM1, LPT9.
    IllegalCharacter,   ///< One of <>:"|?* or a control character 0-31.
    TooLong,            ///< Exceeds the configured maximum length.
};

/// Human-readable, stable description of a PathError, suitable for logs and
/// for surfacing to a user (spec FR-04: unsupported paths are handled safely
/// and reported, not silently skipped).
[[nodiscard]] std::string_view describe(PathError error) noexcept;

/// A validated path relative to a sync root.
///
/// Holds two forms, always derived together (ADR-005):
///   - display()    case-preserving, '/'-separated, as the user created it
///   - normalized() case-folded, for identity and uniqueness comparisons
///
/// The only way to obtain one is through make(), so an instance is always
/// valid and its two forms can never drift apart.
class RelativePath {
  public:
    /// Longest logical path accepted, in bytes. Chosen to stay clear of the
    /// Win32 MAX_PATH limit of 260 once a sync-root prefix is prepended.
    static constexpr std::size_t kMaxLength = 1024;

    /// Validates and normalizes a candidate path.
    /// @param raw path relative to a sync root, using '/' or '\' separators.
    /// @returns the validated path, or the first rule it violated.
    [[nodiscard]] static Expected<RelativePath, PathError> make(std::string_view raw);

    /// Builds from a filesystem path relative to @p root.
    /// @returns PathError::Absolute if @p absolute is not inside @p root.
    [[nodiscard]] static Expected<RelativePath, PathError> relative_to(
        const std::filesystem::path& absolute, const std::filesystem::path& root);

    /// Case-preserving form, '/'-separated. What the user sees and what is
    /// written to disk.
    [[nodiscard]] const std::string& display() const noexcept { return display_; }

    /// Case-folded form. Identity and uniqueness are decided on this value,
    /// never on display().
    [[nodiscard]] const std::string& normalized() const noexcept { return normalized_; }

    /// Path components of the display form, in order. Never empty.
    [[nodiscard]] std::vector<std::string_view> components() const;

    /// Final component of the display form.
    [[nodiscard]] std::string_view filename() const noexcept;

    /// Converts to a native path under @p root, for filesystem operations.
    [[nodiscard]] std::filesystem::path to_native(const std::filesystem::path& root) const;

    /// Two paths are equal when their normalized forms match, so paths
    /// differing only by case denote the same logical file (ADR-005 rule 2).
    [[nodiscard]] friend bool operator==(const RelativePath& a, const RelativePath& b) noexcept {
        return a.normalized_ == b.normalized_;
    }

    /// Orders by normalized form, giving a stable, case-independent sort.
    [[nodiscard]] friend auto operator<=>(const RelativePath& a,
                                          const RelativePath& b) noexcept {
        return a.normalized_ <=> b.normalized_;
    }

  private:
    RelativePath(std::string display, std::string normalized)
        : display_(std::move(display)), normalized_(std::move(normalized)) {}

    std::string display_;
    std::string normalized_;
};

/// Case-folds @p input for comparison purposes.
///
/// LIMITATION (ADR-005): ASCII only. Characters outside U+0000..U+007F are
/// passed through unchanged, and NFC normalization is not applied. Non-ASCII
/// filenames may therefore compare as distinct when a user would consider them
/// the same. Resolving this needs Unicode tables (ICU or equivalent) and is
/// deliberately deferred.
[[nodiscard]] std::string fold_case_ascii(std::string_view input);

/// True if @p component is a Windows reserved device name, with or without an
/// extension: CON, PRN, AUX, NUL, COM1-COM9, LPT1-LPT9. Comparison is
/// case-insensitive, so "con.txt" and "CON" both match.
[[nodiscard]] bool is_reserved_device_name(std::string_view component) noexcept;

}  // namespace syncbox::models
