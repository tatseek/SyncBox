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

std::string_view to_string(SyncOperation operation) {
    switch (operation) {
        case SyncOperation::Upload:   return "upload";
        case SyncOperation::Download: return "download";
        case SyncOperation::Delete:   return "delete";
        case SyncOperation::Rename:   return "rename";
        case SyncOperation::Scan:     return "scan";
        case SyncOperation::Pull:     return "pull";
    }
    return "upload";
}

std::optional<SyncOperation> sync_operation_from_string(std::string_view text) {
    if (text == "upload")   return SyncOperation::Upload;
    if (text == "download") return SyncOperation::Download;
    if (text == "delete")   return SyncOperation::Delete;
    if (text == "rename")   return SyncOperation::Rename;
    if (text == "scan")     return SyncOperation::Scan;
    if (text == "pull")     return SyncOperation::Pull;
    return std::nullopt;
}

std::string_view to_string(SyncErrorKind kind) {
    switch (kind) {
        case SyncErrorKind::Configuration: return "configuration";
        case SyncErrorKind::Unauthorized:  return "unauthorized";
        case SyncErrorKind::Transport:     return "transport";
        case SyncErrorKind::Protocol:      return "protocol";
        case SyncErrorKind::LocalIo:       return "local_io";
        case SyncErrorKind::StateStore:    return "state_store";
        case SyncErrorKind::Conflict:      return "conflict";
    }
    return "transport";
}

std::optional<SyncErrorKind> sync_error_kind_from_string(std::string_view text) {
    if (text == "configuration") return SyncErrorKind::Configuration;
    if (text == "unauthorized")  return SyncErrorKind::Unauthorized;
    if (text == "transport")     return SyncErrorKind::Transport;
    if (text == "protocol")      return SyncErrorKind::Protocol;
    if (text == "local_io")      return SyncErrorKind::LocalIo;
    if (text == "state_store")   return SyncErrorKind::StateStore;
    if (text == "conflict")      return SyncErrorKind::Conflict;
    return std::nullopt;
}

}  // namespace syncbox::models
