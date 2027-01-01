#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "ether/session.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/text_entry.hpp"
#include "ui/theme.hpp"

namespace ui {

// Account & Server settings route:
//   - Nuvio / Apple TV-style QR Code + 6-character Quick Connect device pairing
//   - Username + Password sign-in
//   - Manual Access Token (advanced)
//   - Connected account card with Switch Account & Sign Out
//   - Display preferences (Text Size, Contrast, Reduce Motion)
// Supports native LG webOS IME keyboard on TV and falls back to the embedded
// TextEntry grid in host/headless environments.
class EtherSettingsScreen {
public:
    static constexpr std::string_view kTextSizeId = "ether-settings-text-size";
    static constexpr std::string_view kContrastId = "ether-settings-contrast";
    static constexpr std::string_view kReduceMotionId = "ether-settings-reduce-motion";

    enum class SignInMode { QrCode, Password, ManualToken };

    struct QrPairingView {
        bool active = false;
        bool loading = false;
        std::string userCode;
        std::string verificationUri;
        std::string verificationUriComplete;
        std::string statusText;
        std::string errorText;
        int remainingSeconds = 0;
    };

    struct Result {
        enum class Kind {
            None,
            Submit,
            Cancel,
            StartDeviceAuth,
            SubmitPasswordLogin,
            SignOut,
            OpenIme,
        };
        Kind kind = Kind::None;
        // Set on Submit, StartDeviceAuth, SubmitPasswordLogin.
        ether::EtherSettings settings;
        // Set on SubmitPasswordLogin.
        std::string username;
        std::string password;
        // Set on OpenIme (current field value to seed LG keyboard).
        std::string imeInitialText;
        // Local display preset draft (applied on preview; no network call).
        theme::DisplaySettings display;
    };

    explicit EtherSettingsScreen(ether::EtherSettings initial = {}, bool nativeImeMode = false);

    const Element& root() const { return root_; }
    const std::string& focusedId() const;
    FocusPose pose(std::string_view id, FrameTime now) const;
    std::string description() const;
    const theme::DisplaySettings& display() const { return display_; }

    void setNativeImeMode(bool on);
    bool isSignedInView() const { return signedIn_ && !switchingAccount_; }
    bool isQrModeActive() const { return !isSignedInView() && mode_ == SignInMode::QrCode; }
    std::string currentBaseUrl() const { return url_.value(); }

    // Updates live QR pairing state (from ShellRuntime's off-frame AuthFlowService).
    void setQrState(QrPairingView view);
    void setAuthBusy(bool busy, std::string status = {});
    void setAuthError(std::string error);
    void markSignedOut();

    // Native LG webOS keyboard hooks.
    bool editingWithIme() const { return imeField_ != ActiveField::None; }
    std::string activeImeText() const;
    bool commitImeText(std::string_view text);
    bool eraseImeBackward();
    void finishImeEditing();

    Result handleKey(RemoteKey key, FrameTime now);

private:
    enum class Area { Navigation, EditingGrid };
    enum class ActiveField { None, Url, Username, Password, Token };

    const TextEntry& entryFor(ActiveField field) const;
    TextEntry& entryFor(ActiveField field);
    ether::EtherSettings current() const;
    std::string shownValue(const TextEntry& entry, bool editing) const;
    Result submitManual();
    Result submitPassword();
    Result startDevicePairing();
    void rebuild(std::string_view preferredFocus = {});

    ether::EtherSettings initialSettings_;
    TextEntry url_;
    TextEntry username_;
    TextEntry password_;
    TextEntry token_;
    bool signedIn_ = false;
    bool switchingAccount_ = false;
    bool nativeImeMode_ = false;
    SignInMode mode_ = SignInMode::QrCode;
    Area area_ = Area::Navigation;
    ActiveField gridField_ = ActiveField::None;
    ActiveField imeField_ = ActiveField::None;
    bool authBusy_ = false;
    std::string authStatus_;
    std::string error_;
    QrPairingView qr_;
    std::string cachedQrPayload_;
    std::shared_ptr<const Image> cachedQrImage_;
    theme::DisplaySettings originalDisplay_;
    theme::DisplaySettings display_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
};

} // namespace ui
