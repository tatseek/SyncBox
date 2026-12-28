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
