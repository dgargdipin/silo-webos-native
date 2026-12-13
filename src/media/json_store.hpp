#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace media {

// How a durable store read or write ended. Absent and Ok are the only
// non-errors; every other outcome must reach the caller instead of being
// rounded down to "empty" or "success".
enum class StoreStatus {
    Absent,
    Ok,
    Inaccessible,
    Corrupt,
    UnsupportedSchema,
    WriteFailed,
    DurabilityUncertain,
};

const char* storeStatusName(StoreStatus status);

struct StoreRead {
    StoreStatus status = StoreStatus::Absent;
    nlohmann::json document;
    std::string error; // empty when status is Absent or Ok
};

// Reads and parses one JSON document. ENOENT is Absent, an unreadable file is
// Inaccessible, an unparsable (or empty) document is Corrupt.
StoreRead readJsonStore(const std::string& path);

struct StoreWrite {
    StoreStatus status = StoreStatus::WriteFailed;
    std::string error;
};

// Replaces `path` atomically: the document is serialized and re-validated in
// memory, refused if the serialized form exceeds the read limit, then written
// to a unique temp file in the same directory (O_CREAT|O_EXCL|O_NOFOLLOW,
// 0600), fsynced, renamed over the destination and the directory fsynced. Ok
// only if every step succeeded; a failed write leaves the previous file
// untouched.
StoreWrite writeJsonStoreAtomic(const std::string& path, const nlohmann::json& document);

} // namespace media
