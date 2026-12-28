#include "syncbox/models/entities.hpp"

namespace syncbox::models {

std::string_view to_string(EntryType type) {
    return type == EntryType::Directory ? "directory" : "file";
}

std::optional<EntryType> entry_type_from_string(std::string_view text) {
    if (text == "file") return EntryType::File;
    if (text == "directory") return EntryType::Directory;
    return std::nullopt;
}

std::string_view to_string(UploadStatus status) {
    switch (status) {
        case UploadStatus::Open:       return "open";
        case UploadStatus::Assembling: return "assembling";
        case UploadStatus::Committed:  return "committed";
        case UploadStatus::Failed:     return "failed";
        case UploadStatus::Expired:    return "expired";
    }
    return "open";
}

std::optional<UploadStatus> upload_status_from_string(std::string_view text) {
    if (text == "open")       return UploadStatus::Open;
    if (text == "assembling") return UploadStatus::Assembling;
    if (text == "committed")  return UploadStatus::Committed;
    if (text == "failed")     return UploadStatus::Failed;
    if (text == "expired")    return UploadStatus::Expired;
    return std::nullopt;
}

std::string_view to_string(ChangeEventType type) {
    switch (type) {
        case ChangeEventType::Create: return "create";
        case ChangeEventType::Update: return "update";
        case ChangeEventType::Delete: return "delete";
        case ChangeEventType::Rename: return "rename";
    }
    return "create";
}

std::optional<ChangeEventType> change_event_type_from_string(std::string_view text) {
    if (text == "create") return ChangeEventType::Create;
    if (text == "update") return ChangeEventType::Update;
    if (text == "delete") return ChangeEventType::Delete;
    if (text == "rename") return ChangeEventType::Rename;
    return std::nullopt;
}

}  // namespace syncbox::models
