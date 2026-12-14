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
    // Read succeeded and one impossible record was repaired in memory (its
    // stale bound dropped, the position kept). Nothing is lost; the caller can
    // report that the file was repaired.
    Repaired,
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

// One step of the atomic write a test can force to fail. The default (None) is
// production: no injected fault, each step reports what it really did.
enum class WriteFault {
    None,
    BeforeRename, // the destination cannot be replaced: nothing changed
    AfterRename,  // the file is in place, the directory barrier fails
    SlowBarrier,  // each barrier sleeps `delayMs` before it reports success
};
// Process-wide because the write runs on the state worker's thread.
void setWriteFault(WriteFault fault, int delayMs = 0);

struct StoreWrite {
    StoreStatus status = StoreStatus::WriteFailed;
    std::string error;
};

// Replaces `path` atomically: the document is serialized and re-validated in
// memory, refused if the serialized form exceeds the read limit, then written
// to a unique temp file in the same directory (O_CREAT|O_EXCL|O_NOFOLLOW,
// 0600), fsynced, renamed over the destination and the directory fsynced. Ok
// only if every step succeeded; a failed write leaves the previous file
// untouched. DurabilityUncertain is the one status where the destination may
// already hold this document (the rename landed, its barrier did not), so the
// caller must re-read it instead of keeping an older view.
StoreWrite writeJsonStoreAtomic(const std::string& path, const nlohmann::json& document);

} // namespace media
