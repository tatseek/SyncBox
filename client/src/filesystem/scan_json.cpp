#include "syncbox/filesystem/scan_json.hpp"

#include <fstream>

#include "syncbox/utilities/path_encoding.hpp"

namespace syncbox::filesystem {
namespace {

/// Reads a key that must be present and of the expected type.
template <typename T>
[[nodiscard]] bool read_field(const nlohmann::json& object, const char* key, T& out) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return false;
    }
    try {
        out = it->get<T>();
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

}  // namespace

nlohmann::ordered_json to_json(const ScanResult& result) {
    nlohmann::ordered_json entries = nlohmann::ordered_json::array();
    for (const ScanEntry& entry : result.entries) {
        nlohmann::ordered_json item{
            {"path", entry.path.display()},
            {"normalized_path", entry.path.normalized()},
            {"type", to_string(entry.type)},
            {"modified_unix_ns", entry.modified_unix_ns},
        };
        if (entry.type == EntryType::File) {
            item["size_bytes"] = entry.size_bytes;
            // null rather than omitted: a consumer can then distinguish
            // "hashing was not attempted" from "hashing failed" by checking
            // the issues list, without guessing from an absent key.
            item["content_hash"] = entry.content_hash.has_value()
                                       ? nlohmann::ordered_json(*entry.content_hash)
                                       : nlohmann::ordered_json(nullptr);
        }
        item["identity"] = entry.identity.has_value()
                               ? nlohmann::ordered_json(entry.identity->to_string())
                               : nlohmann::ordered_json(nullptr);
        entries.push_back(std::move(item));
    }

    nlohmann::ordered_json issues = nlohmann::ordered_json::array();
    for (const ScanIssue& issue : result.issues) {
        issues.push_back({{"path", issue.path}, {"reason", issue.reason}});
    }

    return nlohmann::ordered_json{
        {"schema_version", kScanSchemaVersion},
        {"root", utilities::generic_utf8(result.root)},
        {"stats",
         {{"files", result.stats.files},
          {"directories", result.stats.directories},
          {"total_bytes", result.stats.total_bytes},
          {"hashed_files", result.stats.hashed_files},
          {"bytes_hashed", result.stats.bytes_hashed},
          {"skipped", result.stats.skipped},
          {"issues", result.issues.size()},
          {"duration_ms", result.stats.duration.count()}}},
        {"entries", std::move(entries)},
        {"issues", std::move(issues)},
    };
}

Expected<ScanResult, std::string> from_json(const nlohmann::json& document) {
    if (!document.is_object()) {
        return Unexpected<std::string>{"scan document is not a JSON object"};
    }

    int version = 0;
    if (!read_field(document, "schema_version", version)) {
        return Unexpected<std::string>{"scan document has no schema_version"};
    }
    if (version > kScanSchemaVersion) {
        return Unexpected<std::string>{
            "scan document uses schema version " + std::to_string(version) +
            ", but this build understands at most " + std::to_string(kScanSchemaVersion)};
    }

    ScanResult result;
    std::string root;
    if (read_field(document, "root", root)) {
        result.root = root;
    }

    const auto entries = document.find("entries");
    if (entries == document.end() || !entries->is_array()) {
        return Unexpected<std::string>{"scan document has no entries array"};
    }

    for (const auto& item : *entries) {
        std::string path_text;
        if (!read_field(item, "path", path_text)) {
            return Unexpected<std::string>{"an entry has no path"};
        }
        auto path = models::RelativePath::make(path_text);
        if (!path.has_value()) {
            return Unexpected<std::string>{"entry path '" + path_text + "' is invalid: " +
                                           std::string{models::describe(path.error())}};
        }

        std::string type_text;
        if (!read_field(item, "type", type_text)) {
            return Unexpected<std::string>{"entry '" + path_text + "' has no type"};
        }
        if (type_text != "file" && type_text != "directory") {
            return Unexpected<std::string>{"entry '" + path_text + "' has unknown type '" +
                                           type_text + "'"};
        }

        ScanEntry entry{.path = std::move(*path),
                        .type = type_text == "directory" ? EntryType::Directory : EntryType::File};
        (void)read_field(item, "modified_unix_ns", entry.modified_unix_ns);
        (void)read_field(item, "size_bytes", entry.size_bytes);

        std::string hash;
        if (read_field(item, "content_hash", hash)) {
            entry.content_hash = std::move(hash);
        }

        // Identity is rendered as "volume:file" in hexadecimal. It is a hint
        // for rename detection, so a malformed value is dropped rather than
        // failing the whole document.
        std::string identity;
        if (read_field(item, "identity", identity)) {
            const std::size_t colon = identity.find(':');
            if (colon != std::string::npos) {
                try {
                    FileIdentity parsed;
                    parsed.volume_id = std::stoull(identity.substr(0, colon), nullptr, 16);
                    parsed.file_id = std::stoull(identity.substr(colon + 1), nullptr, 16);
                    entry.identity = parsed;
                } catch (const std::exception&) {
                    // Leave identity unset.
                }
            }
        }

        if (entry.type == EntryType::File) {
            result.stats.total_bytes += entry.size_bytes;
            ++result.stats.files;
            if (entry.content_hash.has_value()) {
                ++result.stats.hashed_files;
            }
        } else {
            ++result.stats.directories;
        }

        result.entries.push_back(std::move(entry));
    }

    const auto issues = document.find("issues");
    if (issues != document.end() && issues->is_array()) {
        for (const auto& item : *issues) {
            ScanIssue issue;
            (void)read_field(item, "path", issue.path);
            (void)read_field(item, "reason", issue.reason);
            result.issues.push_back(std::move(issue));
        }
    }

    return result;
}

Expected<ScanResult, std::string> read_scan_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return Unexpected<std::string>{"could not open " + utilities::generic_utf8(path)};
    }
    nlohmann::json document;
    try {
        in >> document;
    } catch (const nlohmann::json::exception& error) {
        return Unexpected<std::string>{"could not parse " + utilities::generic_utf8(path) + ": " +
                                       error.what()};
    }
    return from_json(document);
}

}  // namespace syncbox::filesystem
