#pragma once

/// @file
/// Naming a conflict copy (spec 13.5).
///
/// Lives in shared/ because both sides need it and must agree: the server
/// generates these names, and the client has to recognise one so it does not
/// treat a conflict copy as an ordinary local edit and start the cycle again.

#include <string>
#include <string_view>

#include "syncbox/models/relative_path.hpp"
#include "syncbox/utilities/expected.hpp"

namespace syncbox::models {

/// Builds the path a conflicting edit is preserved under.
///
/// `notes/report.txt` becomes `notes/report (conflict laptop 3f9a1c22).txt`.
///
/// **Deterministic**, which is the property that matters most: the same
/// device committing the same content against the same stale base produces
/// the same name every time. A name built from the wall clock would create a
/// new copy on every retry, so a client retrying through a flaky link would
/// litter the directory with identical files.
///
/// The marker goes before the extension so the file still opens in whatever
/// program owns that type.
///
/// @param original      the path the device meant to write.
/// @param device_label  a human-readable device name; sanitised, and
///                      replaced by @p fallback_id when nothing usable
///                      survives.
/// @param content_hash  the conflicting content's SHA-256; its first eight
///                      characters disambiguate two different edits from the
///                      same device.
/// @param fallback_id   used when the device name sanitises to nothing.
[[nodiscard]] Expected<RelativePath, PathError> make_conflict_path(const RelativePath& original,
                                                                   std::string_view device_label,
                                                                   std::string_view content_hash,
                                                                   std::string_view fallback_id);

/// Strips characters that cannot appear in a path component, collapses
/// runs of whitespace, and trims. Returns an empty string when nothing
/// usable remains.
///
/// Exposed because a device name is user-supplied text on its way to
/// becoming a filename, which is exactly the conversion worth testing on its
/// own (spec 16.2).
[[nodiscard]] std::string sanitize_label(std::string_view label, std::size_t max_length = 40);

/// True when @p path looks like something make_conflict_path produced.
///
/// Used by the client to avoid resolving a conflict copy into another
/// conflict copy.
[[nodiscard]] bool looks_like_conflict_copy(std::string_view path) noexcept;

}  // namespace syncbox::models
