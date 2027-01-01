#include "ui/ether_settings_screen.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>
#include <vector>

#include "ui/layout.hpp"
#include "ui/qr_code.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

const std::string kUrlId = "ether-settings-url";
const std::string kUsernameId = "ether-settings-username";
const std::string kPasswordId = "ether-settings-password";
const std::string kTokenId = "ether-settings-token";
const std::string kTabQrId = "ether-settings-tab-qr";
const std::string kTabPasswordId = "ether-settings-tab-password";
const std::string kTabTokenId = "ether-settings-tab-token";
const std::string kRefreshCodeId = "ether-settings-refresh-code";
const std::string kSignInId = "ether-settings-signin";
const std::string kSwitchAccountId = "ether-settings-switch";
const std::string kSignOutId = "ether-settings-signout";
const std::string kErrorId = "ether-settings-error";
const std::string kSaveId = "ether-settings-save";
const std::string kCancelId = "ether-settings-cancel";
const std::string kTextSizeRowId = std::string(EtherSettingsScreen::kTextSizeId);
const std::string kContrastRowId = std::string(EtherSettingsScreen::kContrastId);
const std::string kReduceMotionRowId = std::string(EtherSettingsScreen::kReduceMotionId);

constexpr std::string_view kUrlHint = "http://server:32400 or https://ether.example";
constexpr std::string_view kUsernameHint = "Ether username or email";
constexpr std::string_view kPasswordHint = "Password";
constexpr std::string_view kTokenHint = "Access token from Ether";

Direction directionOf(RemoteKey key) {
    switch (key) {
        case RemoteKey::Up: return Direction::Up;
        case RemoteKey::Down: return Direction::Down;
        case RemoteKey::Left: return Direction::Left;
        default: return Direction::Right;
    }
}

Element label(std::string id, std::string text, int basePx, TextRole role = TextRole::Body,
              bool wrap = false, int maxLines = 1, int boxBase = 0) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    const int box = boxBase > 0 ? boxBase : basePx;
    e.style.height = AxisSize{theme::typeScale(box)};
    e.style.text = theme::roleStyle(role, basePx, wrap, maxLines);
    return e;
}

Element glassField(const std::string& id, std::string_view name, std::string value,
                   std::string_view placeholder, bool activeIme = false) {
    const bool empty = value.empty();
    Element e;
    e.id = id;
    e.style.flow = Flow::Column;
    e.style.gap = 4;
    e.style.height = AxisSize{84};
    e.style.padding = Insets{22, 12, 22, 12};
    e.style.radius = 16;
    e.style.decoration = Decoration::Glass;
    e.style.focusStyle = FocusStyle::LuminousGlass;
    e.style.background = activeIme ? Rgb{46, 56, 78} : Rgb{20, 23, 32};
    e.style.opacity = 225;
    e.style.borderColor = activeIme ? Rgb{152, 200, 255} : Rgb{255, 255, 255};
    e.style.borderAlpha = activeIme ? 190 : 32;
    e.style.borderWidth = activeIme ? 2 : 1;
    e.focusable = true;
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 22);

    Element lbl = label(id + "-label", std::string(name), 14, TextRole::Caption, false, 1, 20);
    lbl.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::SemiBold, 14);
    lbl.style.text.letterSpacingPx = 1;
    lbl.style.text.color = activeIme ? Rgb{174, 212, 255} : Rgb{150, 158, 178};
    e.children.push_back(std::move(lbl));

    Element val = label(id + "-value", empty ? std::string(placeholder) : std::move(value),
                        24, TextRole::Body, false, 1, 34);
    val.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 24);
    val.style.text.color = empty ? Rgb{116, 124, 142} : theme::kTextPrimary;
    e.children.push_back(std::move(val));
    return e;
}

Element pillButton(std::string_view id, std::string_view text, int width, bool primary = false,
                   bool danger = false) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::string(id);
    e.text = std::string(text);
    e.focusable = true;
    e.style.centered = true;
    e.style.decoration = Decoration::Glass;
    e.style.radius = 28;
    if (primary) {
        e.style.background = Rgb{255, 255, 255};
        e.style.opacity = 58;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 96;
    } else if (danger) {
        e.style.background = Rgb{86, 30, 38};
        e.style.opacity = 215;
        e.style.borderColor = Rgb{240, 118, 128};
        e.style.borderAlpha = 76;
    } else {
        e.style.background = Rgb{26, 30, 42};
        e.style.opacity = 215;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 34;
    }
    e.style.borderWidth = 1;
    e.style.width = AxisSize{width};
    e.style.height = AxisSize{56};
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 21);
    return e;
}

Element modeTab(std::string_view id, std::string_view text, int width, bool selected) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::string(id);
    e.text = std::string(text);
    e.focusable = true;
    e.style.centered = true;
    e.style.decoration = Decoration::Tab;
    e.style.radius = 23;
    e.style.width = AxisSize{width};
    e.style.height = AxisSize{46};
    e.style.text = theme::weightedStyle(TextRole::Control,
                                        selected ? FontWeight::Bold : FontWeight::Medium, 19);
    if (selected) {
        e.style.background = Rgb{74, 84, 108};
        e.style.opacity = 235;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 92;
        e.style.borderWidth = 1;
        e.style.text.color = theme::kTextPrimary;
    } else {
        e.style.background = Rgb{20, 23, 32};
        e.style.opacity = 160;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 22;
        e.style.borderWidth = 1;
        e.style.text.color = Rgb{182, 190, 208};
    }
    return e;
}

std::string formatPairCode(std::string_view raw) {
    if (raw.empty()) return "---  ---";
    std::string out;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (i == 3 && raw.size() == 6) out += "   ";
        else if (i > 0) out += ' ';
        out.push_back(raw[i]);
    }
    return out;
}

std::string formatCountdown(int seconds) {
    if (seconds <= 0) return {};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d:%02d left", seconds / 60, seconds % 60);
    return buf;
}

} // namespace

EtherSettingsScreen::EtherSettingsScreen(ether::EtherSettings initial, bool nativeImeMode)
    : initialSettings_(initial),
      url_(initial.baseUrl),
      username_(initial.username),
      token_(initial.token),
      signedIn_(!initial.baseUrl.empty() && !initial.token.empty()),
      nativeImeMode_(nativeImeMode),
      originalDisplay_(theme::displaySettings()),
      display_(theme::displaySettings()) {
    url_.setHint(std::string(kUrlHint));
    username_.setHint(std::string(kUsernameHint));
    password_.setHint(std::string(kPasswordHint));
    password_.setMasked(true);
    token_.setHint(std::string(kTokenHint));
    token_.setMasked(true);
    rebuild();
    animator_.reset(focus_.focusedId());
}

void EtherSettingsScreen::setNativeImeMode(bool on) {
    if (nativeImeMode_ == on) return;
    nativeImeMode_ = on;
    rebuild(focus_.focusedId());
}

const std::string& EtherSettingsScreen::focusedId() const {
    if (area_ == Area::EditingGrid && gridField_ != ActiveField::None)
        return entryFor(gridField_).focusedId();
    return focus_.focusedId();
}

FocusPose EtherSettingsScreen::pose(std::string_view id, FrameTime now) const {
    if (theme::reducedMotion() || area_ == Area::EditingGrid) return FocusPose{};
    FocusPose p = animator_.pose(id, now);
    if (id == kUrlId || id == kUsernameId || id == kPasswordId || id == kTokenId) {
        p.scale = 1.0f + (p.scale - 1.0f) * 0.14f;
        p.liftPx = 0.0f;
        p.shadowOffsetPx *= 0.35f;
    } else {
        p.scale = 1.0f + (p.scale - 1.0f) * 0.5f;
    }
    return p;
}

const TextEntry& EtherSettingsScreen::entryFor(ActiveField field) const {
    switch (field) {
        case ActiveField::Username: return username_;
        case ActiveField::Password: return password_;
        case ActiveField::Token: return token_;
        case ActiveField::Url:
        case ActiveField::None: break;
    }
    return url_;
}

TextEntry& EtherSettingsScreen::entryFor(ActiveField field) {
    switch (field) {
        case ActiveField::Username: return username_;
        case ActiveField::Password: return password_;
        case ActiveField::Token: return token_;
        case ActiveField::Url:
        case ActiveField::None: break;
    }
    return url_;
}

ether::EtherSettings EtherSettingsScreen::current() const {
    ether::EtherSettings settings = initialSettings_;
    settings.baseUrl = url_.value();
    settings.token = token_.value();
    if (!username_.value().empty()) settings.username = username_.value();
    return settings;
}

std::string EtherSettingsScreen::shownValue(const TextEntry& entry, bool editing) const {
    if (editing) return entry.labelText();
    if (!entry.masked()) return entry.value();
    std::string out;
    for (char c : entry.value())
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) out += "\xE2\x80\xA2";
    return out;
}

std::string EtherSettingsScreen::description() const {
    const ether::SettingsCheck check = ether::checkSettings(current());
    const std::string where = url_.value().empty() ? "not configured"
                              : check.ok          ? check.normalizedBaseUrl
                                                  : "settings need a valid URL";
    return "Ether " + where + (signedIn_ ? " (connected)" : " (not connected)");
}

void EtherSettingsScreen::setQrState(QrPairingView view) {
    qr_ = std::move(view);
    const std::string& payload =
        !qr_.verificationUriComplete.empty() ? qr_.verificationUriComplete : qr_.verificationUri;
    if (!payload.empty() && payload != cachedQrPayload_) {
        cachedQrPayload_ = payload;
        cachedQrImage_.reset();
        if (const auto qr = encodeQrCode(payload)) {
            cachedQrImage_ = renderQrImage(*qr, 296);
        }
    } else if (payload.empty()) {
        cachedQrPayload_.clear();
        cachedQrImage_.reset();
    }
    rebuild(focus_.focusedId());
}

void EtherSettingsScreen::setAuthBusy(bool busy, std::string status) {
    authBusy_ = busy;
    authStatus_ = std::move(status);
    if (busy) error_.clear();
    rebuild(focus_.focusedId());
}

void EtherSettingsScreen::setAuthError(std::string error) {
    authBusy_ = false;
    authStatus_.clear();
    error_ = std::move(error);
    rebuild(focus_.focusedId());
}

void EtherSettingsScreen::markSignedOut() {
    signedIn_ = false;
    switchingAccount_ = false;
    token_ = TextEntry{};
    token_.setHint(std::string(kTokenHint));
    token_.setMasked(true);
    initialSettings_.token.clear();
    initialSettings_.refreshToken.clear();
    initialSettings_.username.clear();
    mode_ = SignInMode::QrCode;
    authBusy_ = false;
    authStatus_.clear();
    error_.clear();
    rebuild(kRefreshCodeId);
}

std::string EtherSettingsScreen::activeImeText() const {
    if (imeField_ == ActiveField::None) return {};
    return entryFor(imeField_).value();
}

bool EtherSettingsScreen::commitImeText(std::string_view text) {
    if (imeField_ == ActiveField::None) return false;
    std::string reason;
    if (!entryFor(imeField_).commitUtf8(text, reason)) {
        error_ = reason;
        rebuild(focus_.focusedId());
        return false;
    }
    error_.clear();
    rebuild(focus_.focusedId());
    return true;
}

bool EtherSettingsScreen::eraseImeBackward() {
    if (imeField_ == ActiveField::None) return false;
    if (!entryFor(imeField_).eraseBackward()) return false;
    error_.clear();
    rebuild(focus_.focusedId());
    return true;
}

void EtherSettingsScreen::finishImeEditing() {
    if (imeField_ == ActiveField::None) return;
    imeField_ = ActiveField::None;
    rebuild(focus_.focusedId());
}

EtherSettingsScreen::Result EtherSettingsScreen::submitManual() {
    ether::EtherSettings settings = current();
    if (settings.baseUrl.find_first_not_of(" \t\r\n") == std::string::npos) {
        settings.baseUrl.clear();
        settings.token.clear();
        settings.refreshToken.clear();
        settings.username.clear();
        error_.clear();
        rebuild();
        return Result{Result::Kind::Submit, settings, {}, {}, {}, display_};
    }
    const ether::SettingsCheck check = ether::checkSettings(settings);
    if (!check.ok) {
        error_ = check.reason;
        area_ = Area::Navigation;
        rebuild(kUrlId);
        return {};
    }
    settings.refreshToken.clear();
    error_.clear();
    rebuild();
    return Result{Result::Kind::Submit, settings, {}, {}, {}, display_};
}

EtherSettingsScreen::Result EtherSettingsScreen::submitPassword() {
    ether::EtherSettings settings = current();
    const ether::SettingsCheck check = ether::checkSettings(settings);
    if (!check.ok) {
        error_ = check.reason;
        rebuild(kUrlId);
        return {};
    }
    if (username_.value().empty()) {
        error_ = "Enter your Ether username";
        rebuild(kUsernameId);
        return {};
    }
    if (password_.value().empty()) {
        error_ = "Enter your password";
        rebuild(kPasswordId);
        return {};
    }
    error_.clear();
    authBusy_ = true;
    authStatus_ = "Signing in\xE2\x80\xA6";
    rebuild(kSignInId);
    Result r;
    r.kind = Result::Kind::SubmitPasswordLogin;
    r.settings = settings;
    r.username = username_.value();
    r.password = password_.value();
    r.display = display_;
    return r;
}

EtherSettingsScreen::Result EtherSettingsScreen::startDevicePairing() {
    ether::EtherSettings settings = current();
    const ether::SettingsCheck check = ether::checkSettings(settings);
    if (!check.ok) {
        error_ = check.reason;
        rebuild(kUrlId);
        return {};
    }
    error_.clear();
    qr_.loading = true;
    qr_.errorText.clear();
    qr_.statusText = "Requesting pairing code\xE2\x80\xA6";
    rebuild(kRefreshCodeId);
    Result r;
    r.kind = Result::Kind::StartDeviceAuth;
    r.settings = settings;
    r.display = display_;
    return r;
}

EtherSettingsScreen::Result EtherSettingsScreen::handleKey(RemoteKey key, FrameTime now) {
    if (key == RemoteKey::Back) {
        if (imeField_ != ActiveField::None) {
            imeField_ = ActiveField::None;
            rebuild(focus_.focusedId());
            return {};
        }
        if (area_ == Area::EditingGrid) {
            area_ = Area::Navigation;
            gridField_ = ActiveField::None;
            rebuild(focus_.focusedId());
            return {};
        }
        if (signedIn_ && switchingAccount_) {
            switchingAccount_ = false;
            error_.clear();
            rebuild(kSwitchAccountId);
            animator_.retarget(focus_.focusedId(), now);
            return {};
        }
        theme::setDisplaySettings(originalDisplay_);
        display_ = originalDisplay_;
        Result r;
        r.kind = Result::Kind::Cancel;
        r.display = display_;
        return r;
    }

    if (area_ == Area::EditingGrid && gridField_ != ActiveField::None) {
        TextEntry& entry = entryFor(gridField_);
        const std::string fieldId = gridField_ == ActiveField::Url        ? kUrlId
                                    : gridField_ == ActiveField::Username ? kUsernameId
                                    : gridField_ == ActiveField::Password ? kPasswordId
                                                                          : kTokenId;
        const std::string before = entry.value();
        const TextEntry::Result result = entry.handleKey(key, now);
        if (entry.value() != before) error_.clear();
        if (result == TextEntry::Result::Submitted) {
            area_ = Area::Navigation;
            gridField_ = ActiveField::None;
            rebuild(fieldId);
            animator_.retarget(focus_.focusedId(), now);
        } else {
            rebuild(fieldId);
        }
        return {};
    }

    switch (key) {
        case RemoteKey::Enter: {
            const std::string id = focus_.focusedId();
            if (id == kSaveId) return submitManual();
            if (id == kSignInId) return submitPassword();
            if (id == kRefreshCodeId) return startDevicePairing();
            if (id == kCancelId) {
                if (signedIn_ && switchingAccount_) {
                    switchingAccount_ = false;
                    error_.clear();
                    rebuild(kSwitchAccountId);
                    animator_.retarget(focus_.focusedId(), now);
                    return {};
                }
                theme::setDisplaySettings(originalDisplay_);
                display_ = originalDisplay_;
                Result r;
                r.kind = Result::Kind::Cancel;
                r.display = display_;
                return r;
            }
            if (id == kSwitchAccountId) {
                switchingAccount_ = true;
                mode_ = SignInMode::QrCode;
                error_.clear();
                rebuild(kRefreshCodeId);
                animator_.retarget(focus_.focusedId(), now);
                if (ether::checkSettings(current()).ok) return startDevicePairing();
                return {};
            }
            if (id == kSignOutId) {
                Result r;
                r.kind = Result::Kind::SignOut;
                r.settings = current();
                r.display = display_;
                return r;
            }
            if (id == kTabQrId) {
                mode_ = SignInMode::QrCode;
                error_.clear();
                rebuild(kTabQrId);
                animator_.retarget(focus_.focusedId(), now);
                if (!qr_.active && !qr_.loading && ether::checkSettings(current()).ok)
                    return startDevicePairing();
                return {};
            }
            if (id == kTabPasswordId) {
                mode_ = SignInMode::Password;
                error_.clear();
                rebuild(kTabPasswordId);
                animator_.retarget(focus_.focusedId(), now);
                return {};
            }
            if (id == kTabTokenId) {
                mode_ = SignInMode::ManualToken;
                error_.clear();
                rebuild(kTabTokenId);
                animator_.retarget(focus_.focusedId(), now);
                return {};
            }
            if (id == kTextSizeRowId) {
                display_.textSize = display_.textSize == theme::TextSizePreset::Normal
                                        ? theme::TextSizePreset::Large
                                        : theme::TextSizePreset::Normal;
                theme::setDisplaySettings(display_);
                rebuild(id);
                return {};
            }
            if (id == kContrastRowId) {
                display_.contrast = display_.contrast == theme::ContrastPreset::Normal
                                        ? theme::ContrastPreset::High
                                        : theme::ContrastPreset::Normal;
                theme::setDisplaySettings(display_);
                rebuild(id);
                return {};
            }
            if (id == kReduceMotionRowId) {
                display_.reducedMotion = !display_.reducedMotion;
                theme::setDisplaySettings(display_);
                rebuild(id);
                return {};
            }
            ActiveField field = ActiveField::None;
            if (id == kUrlId) field = ActiveField::Url;
            else if (id == kUsernameId) field = ActiveField::Username;
            else if (id == kPasswordId) field = ActiveField::Password;
            else if (id == kTokenId) field = ActiveField::Token;
            if (field != ActiveField::None) {
                if (nativeImeMode_) {
                    imeField_ = field;
                    rebuild(id);
                    Result r;
                    r.kind = Result::Kind::OpenIme;
                    r.imeInitialText = entryFor(field).value();
                    r.display = display_;
                    return r;
                }
                gridField_ = field;
                area_ = Area::EditingGrid;
                rebuild(id);
                return {};
            }
            return {};
        }
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            if (imeField_ != ActiveField::None) {
                imeField_ = ActiveField::None;
                rebuild(focus_.focusedId());
            }
            if (focus_.move(root_, graph_, directionOf(key))) {
                animator_.retarget(focus_.focusedId(), now);
            }
            return {};
        }
        default:
            return {};
    }
}

void EtherSettingsScreen::rebuild(std::string_view preferredFocus) {
    const std::string keep =
        preferredFocus.empty() ? focus_.focusedId() : std::string(preferredFocus);

    root_ = Element{};
    root_.id = "ether-settings-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, 64, 88, 48};
    root_.style.gap = 28;
    graph_ = FocusGraph{};

    // --- Header ---
    Element header;
    header.id = "ether-settings-header";
    header.style.flow = Flow::Column;
    header.style.gap = 6;
    header.style.height = AxisSize{88};
    Element title = label("ether-settings-title", "Account & Server", 46, TextRole::Title, false, 1, 56);
    title.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold, 46);
    title.style.text.color = theme::kTextPrimary;
    header.children.push_back(std::move(title));
    Element sub = label("ether-settings-subtitle",
                        isSignedInView()
                            ? "Manage your Ether connection and display preferences"
                            : "Sign in instantly with your phone or enter your Ether credentials",
                        20, TextRole::Body, false, 1, 26);
    sub.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 20);
    sub.style.text.color = theme::textMuted();
    header.children.push_back(std::move(sub));
    root_.children.push_back(std::move(header));

    // --- Two-column Apple TV / Nuvio Liquid Glass Layout ---
    // Total inner width = 1744 px = 960 (left) + 36 (gap) + 748 (right).
    Element columns;
    columns.id = "ether-settings-columns";
    columns.style.flow = Flow::Row;
    columns.style.gap = 36;
    columns.style.height = AxisSize{840};

    // Ordered rows of focusable IDs for automatic, bug-free D-pad graph wiring.
    std::vector<std::vector<std::string>> focusRows;

    // LEFT COLUMN: Account / Sign-in + Display Preferences
    Element leftCol;
    leftCol.id = "ether-settings-left";
    leftCol.style.flow = Flow::Column;
    leftCol.style.width = AxisSize{960};
    leftCol.style.gap = 24;

    Element authCard;
    authCard.id = "ether-settings-auth-card";
    authCard.style.flow = Flow::Column;
    authCard.style.padding = Insets{32, 28, 32, 28};
    authCard.style.gap = 18;
    authCard.style.decoration = Decoration::Glass;
    authCard.style.background = Rgb{22, 25, 35};
    authCard.style.opacity = 215;
    authCard.style.radius = 24;
    authCard.style.borderColor = Rgb{255, 255, 255};
    authCard.style.borderAlpha = 36;
    authCard.style.borderWidth = 1;

    if (isSignedInView()) {
        // Connected account card
        Element statusPill;
        statusPill.id = "ether-connected-pill";
        statusPill.style.flow = Flow::Row;
        statusPill.style.gap = 10;
        statusPill.style.height = AxisSize{30};
        Element dotWrap;
        dotWrap.id = "ether-connected-dot-wrap";
        dotWrap.style.padding = Insets{0, 9, 0, 0};
        dotWrap.style.width = AxisSize{12};
        dotWrap.style.height = AxisSize{30};
        Element dot;
        dot.id = "ether-connected-dot";
        dot.style.width = AxisSize{12};
        dot.style.height = AxisSize{12};
        dot.style.radius = 6;
        dot.style.background = theme::kSuccess;
        dotWrap.children.push_back(std::move(dot));
        statusPill.children.push_back(std::move(dotWrap));
        Element badgeText = label("ether-connected-badge", "CONNECTED", 15, TextRole::Caption,
                                  false, 1, 30);
        badgeText.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Bold, 15);
        badgeText.style.text.letterSpacingPx = 2;
        badgeText.style.text.color = theme::kSuccess;
        statusPill.children.push_back(std::move(badgeText));
        authCard.children.push_back(std::move(statusPill));

        const std::string displayUser =
            !initialSettings_.username.empty() ? initialSettings_.username : "Ether Account";
        Element userLbl = label("ether-connected-user", displayUser, 36, TextRole::Heading,
                                false, 1, 46);
        userLbl.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 36);
        userLbl.style.text.color = theme::kTextPrimary;
        authCard.children.push_back(std::move(userLbl));

        Element hostLbl = label("ether-connected-host", url_.value(), 21, TextRole::Body,
                                false, 1, 30);
        hostLbl.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 21);
        hostLbl.style.text.color = Rgb{182, 192, 212};
        authCard.children.push_back(std::move(hostLbl));

        Element actions;
        actions.id = "ether-settings-actions";
        actions.style.flow = Flow::Row;
        actions.style.gap = 16;
        actions.style.padding = Insets{0, 12, 0, 0};
        actions.style.height = AxisSize{70};
        actions.children.push_back(pillButton(kSwitchAccountId, "Switch Account", 248, true));
        actions.children.push_back(pillButton(kSignOutId, "Sign Out", 180, false, true));
        actions.children.push_back(pillButton(kCancelId, "Done", 156));
        authCard.children.push_back(std::move(actions));
        focusRows.push_back({kSwitchAccountId, kSignOutId, kCancelId});

        authCard.style.height = AxisSize{278};
    } else {
        const bool gridEditing = area_ == Area::EditingGrid;
        authCard.children.push_back(glassField(
            kUrlId, "SERVER URL",
            shownValue(url_, gridEditing && gridField_ == ActiveField::Url),
            kUrlHint, imeField_ == ActiveField::Url));
        focusRows.push_back({kUrlId});

        // Sign-in method tabs
        Element tabBar;
        tabBar.id = "ether-settings-tabs";
        tabBar.style.flow = Flow::Row;
        tabBar.style.gap = 10;
        tabBar.style.height = AxisSize{46};
        tabBar.children.push_back(
            modeTab(kTabQrId, "Phone / QR", 196, mode_ == SignInMode::QrCode));
        tabBar.children.push_back(
            modeTab(kTabPasswordId, "Password", 180, mode_ == SignInMode::Password));
        tabBar.children.push_back(
            modeTab(kTabTokenId, "Manual Token", 216, mode_ == SignInMode::ManualToken));
        authCard.children.push_back(std::move(tabBar));
        focusRows.push_back({kTabQrId, kTabPasswordId, kTabTokenId});

        if (mode_ == SignInMode::QrCode) {
            Element hint = label(
                "ether-qr-guide",
                "Scan the QR code on the right with your phone camera, or visit the URL shown and "
                "enter the 6-character code. This TV will sign in automatically.",
                20, TextRole::Body, true, 3, 84);
            hint.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 20, true, 3);
            hint.style.text.color = Rgb{196, 204, 220};
            authCard.children.push_back(std::move(hint));

            Element actions;
            actions.id = "ether-settings-actions";
            actions.style.flow = Flow::Row;
            actions.style.gap = 16;
            actions.style.height = AxisSize{56};
            actions.children.push_back(pillButton(
                kRefreshCodeId, qr_.active ? "New Code" : "Generate Code", 232, true));
            actions.children.push_back(pillButton(kCancelId, "Cancel", 160));
            authCard.children.push_back(std::move(actions));
            focusRows.push_back({kRefreshCodeId, kCancelId});
        } else if (mode_ == SignInMode::Password) {
            authCard.children.push_back(glassField(
                kUsernameId, "USERNAME",
                shownValue(username_, gridEditing && gridField_ == ActiveField::Username),
                kUsernameHint, imeField_ == ActiveField::Username));
            focusRows.push_back({kUsernameId});
            authCard.children.push_back(glassField(
                kPasswordId, "PASSWORD",
                shownValue(password_, gridEditing && gridField_ == ActiveField::Password),
                kPasswordHint, imeField_ == ActiveField::Password));
            focusRows.push_back({kPasswordId});

            Element actions;
            actions.id = "ether-settings-actions";
            actions.style.flow = Flow::Row;
            actions.style.gap = 16;
            actions.style.height = AxisSize{56};
            actions.children.push_back(
                pillButton(kSignInId, authBusy_ ? "Signing In\xE2\x80\xA6" : "Sign In", 216, true));
            actions.children.push_back(pillButton(kCancelId, "Cancel", 160));
            authCard.children.push_back(std::move(actions));
            focusRows.push_back({kSignInId, kCancelId});
        } else {
            authCard.children.push_back(glassField(
                kTokenId, "ACCESS TOKEN",
                shownValue(token_, gridEditing && gridField_ == ActiveField::Token),
                kTokenHint, imeField_ == ActiveField::Token));
            focusRows.push_back({kTokenId});

            Element actions;
            actions.id = "ether-settings-actions";
            actions.style.flow = Flow::Row;
            actions.style.gap = 16;
            actions.style.height = AxisSize{56};
            actions.children.push_back(pillButton(kSaveId, "Save & Connect", 232, true));
            actions.children.push_back(pillButton(kCancelId, "Cancel", 160));
            authCard.children.push_back(std::move(actions));
            focusRows.push_back({kSaveId, kCancelId});
        }

        if (!error_.empty() || !authStatus_.empty()) {
            Element err = label(kErrorId, !error_.empty() ? error_ : authStatus_, 19,
                                TextRole::Body, true, 2, 48);
            err.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 19, true, 2);
            err.style.text.color = !error_.empty() ? theme::kDanger : Rgb{164, 206, 255};
            authCard.children.push_back(std::move(err));
        }

        if (gridEditing && gridField_ != ActiveField::None) {
            Element grid = entryFor(gridField_).root();
            grid.style.padding = Insets{};
            authCard.children.push_back(std::move(grid));
        }

        const int baseH = mode_ == SignInMode::Password ? 452 : 368;
        authCard.style.height = AxisSize{
            baseH + ((!error_.empty() || !authStatus_.empty()) ? 56 : 0) +
            (gridEditing ? 280 : 0)};
    }
    leftCol.children.push_back(std::move(authCard));

    // Compact Display Preferences Glass Card
    Element displayCard;
    displayCard.id = "ether-settings-display";
    displayCard.style.flow = Flow::Column;
    displayCard.style.padding = Insets{32, 22, 32, 24};
    displayCard.style.gap = 14;
    displayCard.style.height = AxisSize{146};
    displayCard.style.decoration = Decoration::Glass;
    displayCard.style.background = Rgb{20, 23, 32};
    displayCard.style.opacity = 195;
    displayCard.style.radius = 22;
    displayCard.style.borderColor = Rgb{255, 255, 255};
    displayCard.style.borderAlpha = 28;
    displayCard.style.borderWidth = 1;

    Element dTitle = label("ether-settings-display-title", "Display Preferences", 21,
                           TextRole::Heading, false, 1, 28);
    dTitle.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 21);
    dTitle.style.text.color = Rgb{218, 224, 238};
    displayCard.children.push_back(std::move(dTitle));

    Element dRow;
    dRow.id = "ether-settings-display-row";
    dRow.style.flow = Flow::Row;
    dRow.style.gap = 14;
    dRow.style.height = AxisSize{52};
    auto displayPill = [](std::string_view id, std::string text, int width) {
        Element e;
        e.type = ElementType::Button;
        e.id = std::string(id);
        e.text = std::move(text);
        e.focusable = true;
        e.style.centered = true;
        e.style.decoration = Decoration::Glass;
        e.style.radius = 26;
        e.style.background = Rgb{28, 32, 44};
        e.style.opacity = 215;
        e.style.borderColor = Rgb{255, 255, 255};
        e.style.borderAlpha = 32;
        e.style.borderWidth = 1;
        e.style.width = AxisSize{width};
        e.style.height = AxisSize{52};
        e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 18);
        return e;
    };
    dRow.children.push_back(displayPill(
        kTextSizeRowId,
        "Text: " + std::string(display_.textSize == theme::TextSizePreset::Large
                                   ? strings::kPresetLarge
                                   : strings::kPresetNormal),
        270));
    dRow.children.push_back(displayPill(
        kContrastRowId,
        "Contrast: " + std::string(display_.contrast == theme::ContrastPreset::High
                                       ? strings::kPresetHigh
                                       : strings::kPresetNormal),
        286));
    dRow.children.push_back(displayPill(
        kReduceMotionRowId,
        "Motion: " + std::string(display_.reducedMotion ? "Reduced" : "Full"),
        270));
    displayCard.children.push_back(std::move(dRow));
    focusRows.push_back({kTextSizeRowId, kContrastRowId, kReduceMotionRowId});
    leftCol.children.push_back(std::move(displayCard));

    columns.children.push_back(std::move(leftCol));

    // RIGHT COLUMN: Luminous QR Pairing Card OR Server Session Info Card
    Element rightCard;
    rightCard.id = "ether-settings-right";
    rightCard.style.flow = Flow::Column;
    rightCard.style.width = AxisSize{748};
    rightCard.style.height = AxisSize{640};
    rightCard.style.padding = Insets{40, 36, 40, 36};
    rightCard.style.gap = 18;
    rightCard.style.decoration = Decoration::Glass;
    rightCard.style.background = Rgb{24, 28, 40};
    rightCard.style.opacity = 220;
    rightCard.style.radius = 28;
    rightCard.style.borderColor = Rgb{255, 255, 255};
    rightCard.style.borderAlpha = 42;
    rightCard.style.borderWidth = 1;

    if (!isSignedInView() && mode_ == SignInMode::QrCode) {
        Element qrHead = label("ether-qr-title", "Quick Connect", 26, TextRole::Heading, false, 1, 34);
        qrHead.style.centered = true;
        qrHead.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 26);
        qrHead.style.text.color = theme::kTextPrimary;
        rightCard.children.push_back(std::move(qrHead));

        // Centered QR card container (296x296)
        Element qrWrap;
        qrWrap.id = "ether-qr-wrap";
        qrWrap.style.flow = Flow::Row;
        qrWrap.style.padding = Insets{186, 4, 0, 4}; // (668 - 296)/2 = 186
        qrWrap.style.height = AxisSize{304};
        if (cachedQrImage_) {
            Element qrImg;
            qrImg.id = "ether-qr-image";
            qrImg.style.width = AxisSize{296};
            qrImg.style.height = AxisSize{296};
            qrImg.style.radius = 20;
            qrImg.style.decoration = Decoration::Image;
            qrImg.style.background = Rgb{255, 255, 255};
            qrImg.style.inlineImage = cachedQrImage_;
            qrWrap.children.push_back(std::move(qrImg));
        } else {
            Element placeholder;
            placeholder.id = "ether-qr-placeholder";
            placeholder.style.width = AxisSize{296};
            placeholder.style.height = AxisSize{296};
            placeholder.style.radius = 20;
            placeholder.style.background = Rgb{16, 19, 28};
            placeholder.style.opacity = 220;
            placeholder.style.borderColor = Rgb{255, 255, 255};
            placeholder.style.borderAlpha = 26;
            placeholder.style.borderWidth = 1;
            placeholder.style.padding = Insets{24, 118, 24, 0};
            Element waitLbl = label("ether-qr-wait",
                                    qr_.loading ? "Generating QR\xE2\x80\xA6"
                                                : "Enter Server URL\nto get QR code",
                                    19, TextRole::Body, true, 2, 58);
            waitLbl.style.centered = true;
            waitLbl.style.text.color = theme::textMuted();
            placeholder.children.push_back(std::move(waitLbl));
            qrWrap.children.push_back(std::move(placeholder));
        }
        rightCard.children.push_back(std::move(qrWrap));

        Element codeLbl = label("ether-qr-code", formatPairCode(qr_.userCode), 46, TextRole::Title,
                                false, 1, 58);
        codeLbl.style.centered = true;
        codeLbl.style.text = theme::weightedStyle(TextRole::Title, FontWeight::ExtraBold, 46);
        codeLbl.style.text.color = qr_.userCode.empty() ? theme::textMuted() : theme::kTextPrimary;
        rightCard.children.push_back(std::move(codeLbl));

        if (!qr_.verificationUri.empty()) {
            Element uriLbl = label("ether-qr-uri", qr_.verificationUri, 19, TextRole::Body,
                                   false, 1, 26);
            uriLbl.style.centered = true;
            uriLbl.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 19);
            uriLbl.style.text.color = Rgb{164, 206, 255};
            rightCard.children.push_back(std::move(uriLbl));
        }

        std::string statusMsg = !qr_.errorText.empty() ? qr_.errorText : qr_.statusText;
        if (qr_.errorText.empty() && qr_.active && qr_.remainingSeconds > 0) {
            if (!statusMsg.empty()) statusMsg += "   \xC2\xB7   ";
            statusMsg += formatCountdown(qr_.remainingSeconds);
        }
        Element stLbl = label("ether-qr-status", statusMsg, 18, TextRole::Caption, true, 2, 44);
        stLbl.style.centered = true;
        stLbl.style.text = theme::weightedStyle(TextRole::Caption, FontWeight::Medium, 18, true, 2);
        stLbl.style.text.color = !qr_.errorText.empty() ? theme::kDanger : Rgb{182, 192, 212};
        rightCard.children.push_back(std::move(stLbl));
    } else {
        Element infoHead = label("ether-info-title",
                                 isSignedInView() ? "TV Playback Ready" : "Direct TV Sign-In",
                                 28, TextRole::Heading, false, 1, 38);
        infoHead.style.text = theme::weightedStyle(TextRole::Heading, FontWeight::Bold, 28);
        infoHead.style.text.color = theme::kTextPrimary;
        rightCard.children.push_back(std::move(infoHead));

        Element infoBody = label(
            "ether-info-body",
            isSignedInView()
                ? "Your LG webOS TV is paired with Ether. Tokens refresh automatically in the "
                  "background so you stay signed in seamlessly.\n\nChoose Switch Account to pair "
                  "another profile with a QR code, or Sign Out to disconnect this TV."
                : "Sign in with your Ether username and password, or switch to Phone / QR to "
                  "approve this TV with one tap on your phone — no typing passwords with a remote.",
            20, TextRole::Body, true, 6, 190);
        infoBody.style.text = theme::weightedStyle(TextRole::Body, FontWeight::Regular, 20, true, 6);
        infoBody.style.text.color = Rgb{188, 196, 214};
        rightCard.children.push_back(std::move(infoBody));
    }
    columns.children.push_back(std::move(rightCard));
    root_.children.push_back(std::move(columns));

    // Wire 2D focus graph cleanly across all focusRows.
    for (std::size_t r = 0; r < focusRows.size(); ++r) {
        const auto& row = focusRows[r];
        for (std::size_t c = 0; c < row.size(); ++c) {
            graph_.landingOrder.push_back(row[c]);
            Neighbors n;
            if (c > 0) n.left = row[c - 1];
            if (c + 1 < row.size()) n.right = row[c + 1];
            if (r > 0) {
                const auto& upRow = focusRows[r - 1];
                n.up = upRow[std::min(c, upRow.size() - 1)];
            }
            if (r + 1 < focusRows.size()) {
                const auto& downRow = focusRows[r + 1];
                n.down = downRow[std::min(c, downRow.size() - 1)];
            }
            graph_.neighbors[row[c]] = std::move(n);
        }
    }

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.restore(root_, graph_, keep);
}

} // namespace ui
