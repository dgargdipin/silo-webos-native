#include "ui/display_store.hpp"

#include <string>

#include "media/json_store.hpp"

namespace ui::display_store {
namespace {
using theme::ContrastPreset;
using theme::DisplaySettings;
using theme::TextSizePreset;

constexpr int kVersion = 1;
constexpr const char* kTextNormal = "normal";
constexpr const char* kTextLarge = "large";
constexpr const char* kContrastNormal = "normal";
constexpr const char* kContrastHigh = "high";

bool parseDocument(const nlohmann::json& doc, DisplaySettings& out, std::string& error) {
    if (!doc.is_object()) {
        error = "display settings document is not an object";
        return false;
    }
    const auto version = doc.find("version");
    if (version == doc.end()) {
        error = "display settings document has no schema version";
        return false;
    }
    if (!version->is_number_integer() || version->get<int>() != kVersion) {
        error = "unsupported display settings schema version";
        return false;
    }
    DisplaySettings parsed;
    if (const auto it = doc.find("text_size"); it != doc.end()) {
        if (!it->is_string()) {
            error = "\"text_size\" is not a string";
            return false;
        }
        const std::string value = it->get<std::string>();
        if (value == kTextNormal) parsed.textSize = TextSizePreset::Normal;
        else if (value == kTextLarge) parsed.textSize = TextSizePreset::Large;
        else {
            error = "unsupported \"text_size\" value";
            return false;
        }
    }
    if (const auto it = doc.find("contrast"); it != doc.end()) {
        if (!it->is_string()) {
            error = "\"contrast\" is not a string";
            return false;
        }
        const std::string value = it->get<std::string>();
        if (value == kContrastNormal) parsed.contrast = ContrastPreset::Normal;
        else if (value == kContrastHigh) parsed.contrast = ContrastPreset::High;
        else {
            error = "unsupported \"contrast\" value";
            return false;
        }
    }
    if (const auto it = doc.find("reduce_motion"); it != doc.end()) {
        if (!it->is_boolean()) {
            error = "\"reduce_motion\" is not a boolean";
            return false;
        }
        parsed.reducedMotion = it->get<bool>();
    }
    out = parsed;
    return true;
}

nlohmann::json documentFor(const DisplaySettings& settings) {
    nlohmann::json doc = nlohmann::json::object();
    doc["version"] = kVersion;
    doc["text_size"] = settings.textSize == TextSizePreset::Large ? kTextLarge : kTextNormal;
    doc["contrast"] = settings.contrast == ContrastPreset::High ? kContrastHigh : kContrastNormal;
    doc["reduce_motion"] = settings.reducedMotion;
    return doc;
}

} // namespace

Loaded load(const std::string& path) {
    Loaded out;
    if (path.empty()) return out;
    const media::StoreRead read = media::readJsonStore(path);
    if (read.status == media::StoreStatus::Absent) return out;
    if (read.status != media::StoreStatus::Ok) {
        out.ok = false;
        out.error = read.error.empty() ? "display settings file could not be read" : read.error;
        return out;
    }
    DisplaySettings parsed;
    std::string why;
    if (!parseDocument(read.document, parsed, why)) {
        out.ok = false;
        out.error = why;
        return out;
    }
    out.present = true;
    out.settings = parsed;
    return out;
}

bool save(const std::string& path, const DisplaySettings& settings, std::string& error) {
    error.clear();
    if (path.empty()) {
        error = "no durable state directory";
        return false;
    }
    const media::StoreRead existing = media::readJsonStore(path);
    if (existing.status != media::StoreStatus::Absent) {
        if (existing.status != media::StoreStatus::Ok) {
            error = "refusing to overwrite unreadable display settings file: " +
                    (existing.error.empty() ? std::string(media::storeStatusName(existing.status))
                                            : existing.error);
            return false;
        }
        DisplaySettings ignored;
        std::string why;
        if (!parseDocument(existing.document, ignored, why)) {
            error = "refusing to overwrite invalid display settings file: " + why;
            return false;
        }
    }
    const media::StoreWrite write = media::writeJsonStoreAtomic(path, documentFor(settings));
    if (write.status == media::StoreStatus::Ok) return true;
    error = write.error.empty() ? "display settings write failed" : write.error;
    return false;
}

} // namespace ui::display_store
