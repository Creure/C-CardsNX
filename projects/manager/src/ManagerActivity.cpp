#include "ManagerActivity.hpp"

#include <nxui/Application.hpp>
#include <nxui/core/Animation.hpp>
#include <nxui/core/I18n.hpp>
#include <nxui/core/Input.hpp>
#include <nxui/core/Renderer.hpp>
#include <nxui/widgets/Box.hpp>
#include <switchu/file_log.hpp>
#include <switchu/sd_commit.hpp>
#include <switch.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace switchu::manager {
namespace {

// A widget that just runs a draw function (backgrounds, icons, rings).
class Painter final : public nxui::Widget {
public:
    explicit Painter(std::function<void(nxui::Renderer&)> fn) : m_fn(std::move(fn)) {
        setRect({0.f, 0.f, 1280.f, 720.f});
    }
protected:
    void onRender(nxui::Renderer& renderer) override { if (m_fn) m_fn(renderer); }
private:
    std::function<void(nxui::Renderer&)> m_fn;
};

float seconds() {
    return static_cast<float>(armTicksToNs(armGetSystemTick()) / 1'000'000ULL) / 1000.f;
}

// NXToggle's look: CardsNX's Soft style. One dark surface; what's raised has a dark shadow below
// right and a light one above left, what's chosen is pressed in, the soft blue is what's on.
const nxui::Color kFace(0.118f, 0.129f, 0.161f, 1.f);        // #1e2129
const nxui::Color kShadowDark(0.071f, 0.078f, 0.098f, 1.f);  // #121419
const nxui::Color kShadowLight(0.165f, 0.180f, 0.224f, 1.f); // #2a2e39
const nxui::Color kBlue(0.557f, 0.651f, 1.f, 1.f);           // #8ea6ff
const nxui::Color kBlueDeep(0.290f, 0.420f, 0.957f, 1.f);    // #4a6bf4
const nxui::Color kText(0.902f, 0.914f, 0.949f, 1.f);        // #e6e9f2
const nxui::Color kMuted(0.604f, 0.631f, 0.702f, 1.f);       // #9aa1b3
const nxui::Color kRed(1.f, 0.42f, 0.506f, 1.f);             // #ff6b81
const nxui::Color kAmber(1.f, 0.72f, 0.36f, 1.f);

nxui::Color mixed(const nxui::Color& a, const nxui::Color& b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

// Raised: a few wider, fainter shadow layers each way (soft), then the face.
void softRaised(nxui::Renderer& r, const nxui::Rect& b, float radius, float a = 1.f, const nxui::Color& face = kFace) {
    for (int k = 4; k >= 1; --k) {
        const float s = 2.5f * static_cast<float>(k), o = 4.f + static_cast<float>(k);
        r.drawRoundedRect({b.x + o - s, b.y + o - s, b.width + 2.f * s, b.height + 2.f * s}, kShadowDark.withAlpha(0.2f * a), radius + s);
        r.drawRoundedRect({b.x - o - s, b.y - o - s, b.width + 2.f * s, b.height + 2.f * s}, kShadowLight.withAlpha(0.12f * a), radius + s);
    }
    r.drawRoundedRect(b, face.withAlpha(face.a * a), radius);
}

// Pressed in: dark along the top-left inside edge, light along the bottom-right.
void softPressed(nxui::Renderer& r, const nxui::Rect& b, float radius, float a = 1.f) {
    r.drawRoundedRect(b, kShadowLight.withAlpha(a), radius);
    r.drawRoundedRect({b.x, b.y, b.width - 2.f, b.height - 2.f}, kShadowDark.withAlpha(a), radius);
    r.drawRoundedRect({b.x + 4.f, b.y + 4.f, b.width - 5.f, b.height - 5.f}, mixed(kFace, kShadowDark, 0.25f).withAlpha(a),
                      std::max(0.f, radius - 2.f));
}

// The one surface, a little lighter towards the top right.
void drawBackdrop(nxui::Renderer& r) {
    r.drawRect({0.f, 0.f, 1280.f, 720.f}, kFace);
    for (int i = 0; i < 6; ++i)
        r.drawCircle({1060.f, -40.f}, 520.f - 70.f * static_cast<float>(i), nxui::Color(1.f, 1.f, 1.f, 0.006f), 64);
}

// A button in that look: filled with the blue (lighter towards the top), or raised plain, or
// nothing at all (a look tile: drawDecor draws it under the button).
class SoftButton final : public ActionButton {
public:
    explicit SoftButton(int kind) : m_kind(kind) {}

protected:
    void onRender(nxui::Renderer& r) override {
        if (m_kind == 2) return;
        const float a = opacity(), radius = cornerRadius();
        if (m_kind == 1) {
            softRaised(r, m_rect, radius, a);
            return;
        }
        softRaised(r, m_rect, radius, a, kBlueDeep);
        for (int band = 1; band <= 6; ++band) { // (bands, more of them at the top: a gradient)
            r.pushClipRect({m_rect.x, m_rect.y, m_rect.width, m_rect.height * static_cast<float>(band) / 6.f});
            r.drawRoundedRect(m_rect, nxui::Color(0.55f, 0.65f, 1.f, 0.07f * a), radius);
            r.popClipRect();
        }
    }

private:
    int m_kind;
};

// An arc drawn as short thick segments with round ends (angles in degrees, 0 = up, clockwise).
void drawArc(nxui::Renderer& r, nxui::Vec2 c, float radius, float from, float to, float width,
             const nxui::Color& color) {
    const int steps = std::max(8, static_cast<int>(std::abs(to - from) / 4.f));
    auto at = [&](float deg) {
        const float a = (deg - 90.f) * 3.14159265f / 180.f;
        return nxui::Vec2{c.x + std::cos(a) * radius, c.y + std::sin(a) * radius};
    };
    for (int i = 0; i < steps; ++i)
        r.drawLine(at(from + (to - from) * i / steps), at(from + (to - from) * (i + 1) / steps), color, width);
    const nxui::Vec2 a = at(from), b = at(to);
    r.drawCircle(a, width * 0.5f, color, 16);
    r.drawCircle(b, width * 0.5f, color, 16);
}

// "HomeNX" in a line about turning HOME on or off, as "CardsNX": NXToggle is CardsNX's now.
std::string named(std::string s, bool cards = true) {
    if (!cards) return s;
    for (size_t at = s.find("HomeNX"); at != std::string::npos; at = s.find("HomeNX", at + 7))
        s.replace(at, 6, "CardsNX");
    return s;
}

std::string tr(const char* key, const char* fallback) {
    return named(nxui::I18n::instance().tr(key, fallback));
}

// HOME's look, read by the menu when it starts: "cards" = CardsNX's card row.
constexpr const char* kHomeStyle = "sdmc:/config/CardsNX/frontend.txt";

// CardsNX is HOME (the menu reads this when it starts): written when it's turned on or installed.
void useCardsAsHome() {
    std::string line;
    {
        std::ifstream in(kHomeStyle);
        std::getline(in, line);
    }
    if (line.rfind("cards", 0) == 0) return;
    std::error_code ec;
    std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
    std::ofstream out(kHomeStyle, std::ios::trunc);
    out << "cards\n";
}

// CardsNX's look, in its own settings: "style" 0..5, "layout" 0..1. It reads them when HOME starts.
constexpr const char* kCardsSettings = "sdmc:/config/CardsNX/settings.json";
const char* const kStyleNames[] = {"Default", "Material 3", "Soft", "Snow", "SmokeNX", "2OS"}; // (SmokeNX: the Steam Deck-style look)
constexpr int kLookStyles = 6;
constexpr int kSmokeStyle = 4;  // SmokeNX: its own frontend here (in CardsNX it's style 4)
constexpr int kTwoStyle = 5;    // 2OS (the Switch 2's look): its own frontend too (style 5)
constexpr int kStyleTiles = 4;  // the look buttons: CardsNX's styles, then the frontends, then the layouts
constexpr int kFrontendAt = 4, kLayoutAt = 7; // (three frontends)

nlohmann::json cardsSettings() {
    std::ifstream in(kCardsSettings);
    nlohmann::json j = in ? nlohmann::json::parse(in, nullptr, false) : nlohmann::json();
    return j.is_object() ? j : nlohmann::json::object();
}

int lookValue(const nlohmann::json& j, const char* key, int most) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? std::clamp(it->get<int>(), 0, most) : 0;
}

bool writeLook(int style, int layout) {
    nlohmann::json j = cardsSettings(); // (everything else in it stays as it is)
    j["style"] = style;
    j["layout"] = layout;
    std::error_code ec;
    std::filesystem::create_directories("sdmc:/config/CardsNX", ec);
    const std::string temp = std::string(kCardsSettings) + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        out << j.dump(2);
        if (!out) return false;
    }
    std::remove(kCardsSettings); // (renaming over a file fails on the SD card)
    return std::rename(temp.c_str(), kCardsSettings) == 0;
}
} // namespace

ManagerActivity::ButtonView ManagerActivity::createButton(
        const nxui::Rect& rect, const std::string& text,
        std::function<void()> action, int kind) {
    ButtonView view;
    view.button = std::make_shared<SoftButton>(kind);
    view.button->setRect(rect);
    view.button->setTheme(&m_theme);
    view.button->setCornerRadius(kind == 2 ? 22.f : rect.height * 0.5f); // (pills; the focus ring follows it)
    view.button->setFocusable(true);
    view.button->setAccessibilityRole("button");
    view.button->setAccessibilityLabel(text);
    view.button->setOnActivate(std::move(action));
    view.label = std::make_shared<nxui::Label>(text);
    view.label->setFont(&m_bodyFont);
    view.label->setScale(0.86f);
    view.label->setTextColor(kind == 0 ? nxui::Color(1.f, 1.f, 1.f, 1.f) : kText);
    view.label->setHAlign(nxui::Label::HAlign::Center);
    view.label->setVAlign(nxui::Label::VAlign::Center);
    view.label->setSize(std::max(0.f, rect.width - 28.f),
                        std::max(0.f, rect.height - 18.f));
    view.label->setShrink(0.f);
    view.label->setVisible(kind != 2);
    view.button->addChild(view.label);
    view.button->layout();
    rootBox().addChild(view.button);
    return view;
}

// The focus ring sits a little out from the button, in its own shape.
float ManagerActivity::focusRadius(const nxui::Widget* w) const {
    for (const ButtonView* v : {&m_toggleButton, &m_updateButton, &m_rebootButton, &m_laterButton})
        if (v->button && v->button.get() == w) return v->button->cornerRadius() + 6.f;
    for (const ButtonView& v : m_lookButtons)
        if (v.button && v.button.get() == w) return v.button->cornerRadius() + 6.f;
    return 20.f;
}

bool ManagerActivity::onCreate() {
    auto& renderer = app().renderer();
    renderer.setBoxWireframeEnabled(false);

    if (!m_titleFont.load(app().gpu(), renderer, "romfs:/fonts/DejaVuSans.ttf", 34)
        || !m_bodyFont.load(app().gpu(), renderer, "romfs:/fonts/DejaVuSans.ttf", 24)
        || !m_smallFont.load(app().gpu(), renderer, "romfs:/fonts/DejaVuSans.ttf", 18)) {
        switchu::FileLog::log("[ui] font loading failed");
        return false;
    }

    // The Soft look's colours for the dialogs and the rest.
    m_theme.panelBase = kFace;
    m_theme.panelBorder = kShadowLight;
    m_theme.panelHighlight = kShadowLight;
    m_theme.textPrimary = kText;
    m_theme.textSecondary = kMuted;
    m_theme.cursorNormal = kBlue;
    m_theme.cursorGlow = kBlue;
    m_backdrop = std::make_shared<Painter>(drawBackdrop);
    rootBox().addChild(m_backdrop);
    m_appIcon.loadFromFile(app().gpu(), renderer, "romfs:/icon.jpg", 256);
    // The three cards (the on/off state on the left; CardsNX's look and the updates on the right),
    // the power button, the look tiles and the icons are drawn by drawDecor.
    m_decor = std::make_shared<Painter>([this](nxui::Renderer& r) { drawDecor(r); });
    rootBox().addChild(m_decor);
    m_titleLabel = std::make_shared<nxui::Label>(tr("manager.title", "NXToggle"));
    m_titleLabel->setFont(&m_titleFont);
    m_titleLabel->setScale(1.2f);
    m_titleLabel->setTextColor(kText);
    m_titleLabel->setHAlign(nxui::Label::HAlign::Left);
    m_titleLabel->setVAlign(nxui::Label::VAlign::Center);
    m_titleLabel->setRect({152.f, 34.f, 640.f, 50.f});
    rootBox().addChild(m_titleLabel);
    m_subtitleLabel = std::make_shared<nxui::Label>(
        tr("manager.subtitle3", "Turn CardsNX on or off, change its look, and keep it up to date."));
    m_subtitleLabel->setFont(&m_smallFont);
    m_subtitleLabel->setScale(0.92f);
    m_subtitleLabel->setTextColor(kMuted);
    m_subtitleLabel->setHAlign(nxui::Label::HAlign::Left);
    m_subtitleLabel->setVAlign(nxui::Label::VAlign::Center);
    m_subtitleLabel->setRect({154.f, 82.f, 760.f, 26.f});
    rootBox().addChild(m_subtitleLabel);
    // Under the power button: the state, what it means, and any warning.
    m_statusLabel = std::make_shared<nxui::Label>();
    m_statusLabel->setFont(&m_titleFont);
    m_statusLabel->setHAlign(nxui::Label::HAlign::Center);
    m_statusLabel->setVAlign(nxui::Label::VAlign::Center);
    m_statusLabel->setTextColor(kText);
    m_statusLabel->setRect({104.f, 408.f, 460.f, 44.f});
    rootBox().addChild(m_statusLabel);
    m_detailLabel = std::make_shared<nxui::Label>();
    m_detailLabel->setFont(&m_smallFont);
    m_detailLabel->setScale(0.92f);
    m_detailLabel->setMultiline(true);
    m_detailLabel->setLineSpacing(1.18f);
    m_detailLabel->setTextColor(kMuted);
    m_detailLabel->setHAlign(nxui::Label::HAlign::Center);
    m_detailLabel->setVAlign(nxui::Label::VAlign::Center);
    m_detailLabel->setRect({94.f, 448.f, 460.f, 44.f});
    rootBox().addChild(m_detailLabel);
    m_noticeLabel = std::make_shared<nxui::Label>();
    m_noticeLabel->setFont(&m_smallFont);
    m_noticeLabel->setScale(0.86f);
    m_noticeLabel->setMultiline(true);
    m_noticeLabel->setTextColor(kAmber);
    m_noticeLabel->setHAlign(nxui::Label::HAlign::Center);
    m_noticeLabel->setVAlign(nxui::Label::VAlign::Center);
    m_noticeLabel->setRect({94.f, 494.f, 460.f, 28.f});
    rootBox().addChild(m_noticeLabel);
    // Updates card: what's installed / available, under its title.
    m_updateInfoLabel = std::make_shared<nxui::Label>();
    m_updateInfoLabel->setFont(&m_smallFont);
    m_updateInfoLabel->setScale(0.92f);
    m_updateInfoLabel->setMultiline(true);
    m_updateInfoLabel->setTextColor(kMuted);
    m_updateInfoLabel->setHAlign(nxui::Label::HAlign::Left);
    m_updateInfoLabel->setVAlign(nxui::Label::VAlign::Top);
    m_updateInfoLabel->setRect({705.f, 474.f, 480.f, 56.f});
    rootBox().addChild(m_updateInfoLabel);
    m_toggleButton = createButton({151.f, 530.f, 347.f, 64.f}, "", [this]() {
        requestToggle();
    });
    m_updateButton = createButton({637.f, 560.f, 320.f, 56.f}, "", [this]() {
        requestUpdate();
    });
    const nlohmann::json cards = cardsSettings();
    m_lookStyle = lookValue(cards, "style", kLookStyles - 1);
    m_lookLayout = lookValue(cards, "layout", 1);
    m_cardsStyle = m_lookStyle == kSmokeStyle || m_lookStyle == kTwoStyle ? 0 : m_lookStyle;
    // The frontend (CardsNX or SmokeNX), CardsNX's four styles under it, then the two layouts.
    m_lookButtons[kFrontendAt] = createButton({637.f, 184.f, 150.f, 44.f}, "CardsNX",
                                    [this]() { requestLook(m_cardsStyle, m_lookLayout); }, 2);
    m_lookButtons[kFrontendAt + 1] = createButton({797.f, 184.f, 150.f, 44.f}, "SmokeNX",
                                    [this]() { requestLook(kSmokeStyle, m_lookLayout); }, 2);
    m_lookButtons[kFrontendAt + 2] = createButton({957.f, 184.f, 150.f, 44.f}, "2OS",
                                    [this]() { requestLook(kTwoStyle, m_lookLayout); }, 2);
    for (int i = 0; i < kStyleTiles; ++i) // (picking one from SmokeNX goes back to CardsNX in it)
        m_lookButtons[i] = createButton({637.f + 138.f * static_cast<float>(i), 240.f, 128.f, 100.f}, std::string(kStyleNames[i]),
                                        [this, i]() { requestLook(i, m_lookLayout); }, 2);
    m_lookButtons[kLayoutAt] = createButton({711.f, 352.f, 128.f, 40.f}, tr("manager.layout_default", "Default"),
                                    [this]() { requestLook(m_lookStyle, 0); }, 2);
    m_lookButtons[kLayoutAt + 1] = createButton({851.f, 352.f, 108.f, 40.f}, tr("manager.layout_halo", "Halo"),
                                    [this]() { requestLook(m_lookStyle, 1); }, 2);
    m_rebootButton = createButton({151.f, 530.f, 168.f, 64.f},
        tr("manager.reboot_now", "Restart now"), [this]() { requestReboot(); });
    m_laterButton = createButton({329.f, 530.f, 168.f, 64.f},
        tr("manager.later", "Later"), [this]() { app().requestExit(); }, 1);
    m_helpLabel = std::make_shared<nxui::Label>();
    m_helpLabel->setFont(&m_smallFont);
    m_helpLabel->setScale(0.72f);
    m_helpLabel->setTextColor(kMuted);
    m_helpLabel->setHAlign(nxui::Label::HAlign::Center);
    m_helpLabel->setVAlign(nxui::Label::VAlign::Center);
    m_helpLabel->setRect({300.f, 662.f, 680.f, 36.f});
    rootBox().addChild(m_helpLabel);

    m_cursor = std::make_shared<SelectionCursor>();
    m_cursor->setColor(kBlue);
    m_cursor->setBorderWidth(3.f);
    rootBox().addChild(m_cursor);

    m_dialog = std::make_shared<OverlayDialog>();
    m_dialog->setFont(&m_bodyFont);
    m_dialog->setSmallFont(&m_smallFont);
    m_dialog->setTheme(&m_theme);
    rootBox().addChild(m_dialog);

    m_updateProgressDialog = std::make_shared<UpdateProgressDialog>();
    m_updateProgressDialog->setFonts(&m_titleFont, &m_smallFont);
    m_updateProgressDialog->setTheme(&m_theme);
    m_updateProgressDialog->setLabels(
        tr("manager.update_download", "Download"),
        tr("manager.update_installation", "Installation"));
    rootBox().addChild(m_updateProgressDialog);

    rootBox().addAction(static_cast<uint64_t>(nxui::Button::B), [this]() {
        if (!m_loading && !m_rebooting
            && m_updateState != UpdateUiState::Checking
            && m_updateState != UpdateUiState::Installing)
            app().requestExit();
    });

    focusManager().onFocusChanged([this](nxui::Widget*, nxui::Widget* current) {
        if (current && m_cursor && !(m_dialog && m_dialog->isActive()))
            m_cursor->moveTo(current->focusRect().expanded(6.f), focusRadius(current), 0.13f);
    });

    refreshState();
    refreshPresentation();
    focusFirstAvailable();
    return true;
}

void ManagerActivity::onDestroy() {
    if (m_updateCheckFuture.valid()) m_updateCheckFuture.wait();
    if (m_updateInstallFuture.valid()) m_updateInstallFuture.wait();
    endUpdateInputBlock();
    ReleaseUpdater::shutdownNetwork();
    switchu::FileLog::log("[ui] manager closing restart_required=%d",
                          m_restartRequired ? 1 : 0);
}

void ManagerActivity::refreshState() {
    m_snapshot = m_installation.inspect();
    // There is no SwitchU runtime service to query from a regular homebrew.
    // At launch, the active override is therefore the best persistent source
    // of truth. After a local toggle we retain that launch state until reboot
    // and present the renamed file separately as the next-boot configuration.
    if (!m_restartRequired)
        m_runtimeState = m_snapshot.state;
    switchu::FileLog::log("[state] override=%u menu_payload=%d",
                          static_cast<unsigned>(m_snapshot.state),
                          m_snapshot.menuPayloadPresent ? 1 : 0);
}

void ManagerActivity::setButtonVisible(ButtonView& view, bool visible, bool focusable) {
    view.button->setVisible(visible);
    view.button->setFocusable(visible && focusable);
    view.button->setOpacity(focusable ? 1.f : 0.48f);
}

void ManagerActivity::refreshPresentation() {
    const bool validState = m_snapshot.state == InstallationState::Enabled
        || m_snapshot.state == InstallationState::Disabled;
    const bool runtimeEnabled = m_runtimeState == InstallationState::Enabled;
    const bool configuredEnabled = m_snapshot.state == InstallationState::Enabled;

    const bool missing = m_snapshot.state == InstallationState::Missing;
    if (m_runtimeState == InstallationState::Enabled) {
        m_statusLabel->setText(tr("manager.status_on", "HomeNX is on"));
        m_stateColor = kBlue;
    } else if (m_runtimeState == InstallationState::Disabled) {
        m_statusLabel->setText(tr("manager.status_off", "HomeNX is off"));
        m_stateColor = kMuted;
    } else if (missing) {
        m_statusLabel->setText(tr("manager.not_installed", "CardsNX isn't installed"));
        m_stateColor = kAmber;
    } else {
        m_statusLabel->setText(tr("manager.status_unknown", "HomeNX state unavailable"));
        m_stateColor = kAmber;
    }

    const bool updaterBusy = m_updateState == UpdateUiState::Checking
        || m_updateState == UpdateUiState::Installing;
    if (m_updateState == UpdateUiState::Checking) {
        m_detailLabel->setText(tr("manager.update_checking",
            "Checking the latest GitHub release..."));
        m_noticeLabel->setText("");
    } else if (m_updateState == UpdateUiState::Installing) {
        m_detailLabel->setText(tr("manager.update_installing",
            "Downloading and installing the HomeNX update..."));
        m_noticeLabel->setText(tr("manager.do_not_close", "Do not close the application."));
    } else if (m_loading) {
        m_detailLabel->setText(tr("manager.applying", "Applying the change safely..."));
        m_noticeLabel->setText(tr("manager.do_not_close", "Do not close the application."));
    } else if (!m_errorMessage.empty()) {
        m_detailLabel->setText(m_errorMessage);
        m_noticeLabel->setText(tr("manager.no_change", "No unrelated data was modified."));
    } else if (m_restartRequired && m_lookChanged) {
        m_detailLabel->setText(tr("manager.next_boot_look", "CardsNX's new look shows after the restart."));
        m_noticeLabel->setText(tr("manager.restart_required", "Restart required"));
    } else if (m_restartRequired) {
        m_detailLabel->setText(configuredEnabled
            ? tr("manager.next_boot_enabled", "HomeNX will be enabled after the next restart.")
            : tr("manager.next_boot_disabled", "HomeNX will be disabled after the next restart."));
        m_noticeLabel->setText(tr("manager.restart_required", "Restart required"));
    } else if (m_snapshot.state == InstallationState::Conflict) {
        m_detailLabel->setText(tr("manager.conflict",
            "Both enabled and disabled override files exist. Resolve the installation manually."));
        m_noticeLabel->setText(tr("manager.operation_blocked", "Operation blocked for safety"));
    } else if (missing) {
        m_detailLabel->setText(tr("manager.install_hint", "Install it on the right: NXToggle gets the newest build from GitHub."));
        m_noticeLabel->setText("");
    } else {
        m_detailLabel->setText(runtimeEnabled
            ? tr("manager.enabled_detail", "The HomeNX HOME menu is configured for this boot.")
            : tr("manager.disabled_detail", "The original Nintendo HOME menu is configured for this boot."));
        m_noticeLabel->setText("");
    }

    if (!m_restartRequired && !m_loading && !updaterBusy) {
        if (m_updateState == UpdateUiState::Available) {
            m_noticeLabel->setText(
                tr("manager.update_available", "A new HomeNX version is available: ")
                + m_latestRelease.shown());
        } else if (m_updateState == UpdateUiState::Error && !m_updateError.empty()) {
            m_noticeLabel->setText(tr("manager.update_check_failed",
                "Update check failed. You can retry."));
        }
    }

    const std::string toggleText = configuredEnabled
        ? tr("manager.disable", "Disable HomeNX")
        : tr("manager.enable", "Enable HomeNX");
    m_toggleButton.label->setText(toggleText);
    m_toggleButton.button->setAccessibilityLabel(toggleText);

    std::string updateText;
    switch (m_updateState) {
        case UpdateUiState::Checking:
            updateText = tr("manager.update_checking_button", "Checking for updates...");
            break;
        case UpdateUiState::Available:
            updateText = missing ? tr("manager.install_cards", "Install CardsNX")
                                 : tr("manager.update_to", "Update to ") + m_latestRelease.shown();
            break;
        case UpdateUiState::UpToDate:
            updateText = tr("manager.up_to_date", "Up to date")
                + std::string(" (") + ReleaseUpdater::displayVersion() + ")";
            break;
        case UpdateUiState::Installing: {
            const int percent = std::clamp(
                static_cast<int>(m_updateInstallProgress.load() * 100.f), 0, 100);
            updateText = tr("manager.updating", "Updating...") + std::string(" ")
                + std::to_string(percent) + "%";
            break;
        }
        case UpdateUiState::Error:
            updateText = tr("manager.update_retry", "Retry update check");
            break;
        default:
            updateText = missing ? tr("manager.install_cards", "Install CardsNX") : tr("manager.check_updates", "Check for updates");
            break;
    }
    m_updateButton.label->setText(updateText);
    std::string info = missing ? tr("manager.not_on_sd", "Not on this SD card yet.")
                               : tr("manager.installed", "Installed") + std::string(": ") + ReleaseUpdater::displayVersion();
    if (m_updateState == UpdateUiState::Available)
        info += "\n" + tr("manager.new_version", "New") + std::string(": ") + m_latestRelease.shown();
    else if (m_updateState == UpdateUiState::UpToDate)
        info += "\n" + tr("manager.newest", "That's the newest one.");
    else if (m_updateState == UpdateUiState::Error)
        info += "\n" + tr("manager.update_check_failed", "Update check failed. You can retry.");
    m_updateInfoLabel->setText(info);
    m_updateButton.button->setAccessibilityLabel(updateText);

    setButtonVisible(m_toggleButton, !m_restartRequired,
                     validState && !m_loading && !updaterBusy);
    setButtonVisible(m_updateButton, !m_restartRequired,
                     !m_loading && !updaterBusy);
    for (ButtonView& look : m_lookButtons) // (they stay while a restart waits: style and layout both, then restart)
        setButtonVisible(look, true, !m_loading && !updaterBusy);
    setButtonVisible(m_rebootButton, m_restartRequired,
                     !m_loading && !m_rebooting && !updaterBusy);
    setButtonVisible(m_laterButton, m_restartRequired,
                     !m_loading && !m_rebooting && !updaterBusy);

    m_helpLabel->setText(m_restartRequired
        ? tr("manager.help_restart", "A: confirm  •  B: later")
        : tr("manager.help", "D-pad / stick: navigate  •  A: confirm  •  B: quit"));
    if (m_cursor)
        m_cursor->setVisible(!m_loading && !m_rebooting && !updaterBusy);
}

void ManagerActivity::focusFirstAvailable() {
    if (m_restartRequired && m_rebootButton.button->isFocusable())
        focusManager().setFocus(m_rebootButton.button.get());
    else if (m_toggleButton.button->isFocusable())
        focusManager().setFocus(m_toggleButton.button.get());
    else if (m_updateButton.button->isFocusable())
        focusManager().setFocus(m_updateButton.button.get());
}

void ManagerActivity::startUpdateCheck() {
    if (m_loading || m_rebooting || m_restartRequired
        || m_updateState == UpdateUiState::Checking
        || m_updateState == UpdateUiState::Installing)
        return;
    m_updateError.clear();
    m_updateState = UpdateUiState::Checking;
    m_updateCheckFuture = std::async(std::launch::async, []() {
        return ReleaseUpdater::checkLatest();
    });
    refreshPresentation();
}

void ManagerActivity::requestUpdate() {
    if (m_updateState != UpdateUiState::Available) {
        m_autoInstall = m_snapshot.state == InstallationState::Missing; // (Install CardsNX: straight on once it's found)
        startUpdateCheck();
        return;
    }
    const std::string message =
        tr("manager.update_confirm_message", "Download and install HomeNX ")
        + m_latestRelease.shown()
        + tr("manager.update_confirm_suffix",
             " from GitHub? Your configuration and themes will be preserved.");
    m_dialog->show(
        tr("manager.update_confirm_title", "Install HomeNX update?"),
        message,
        {
            {tr("manager.cancel", "Cancel"), {}, true},
            {tr("manager.update_install", "Install update"),
             [this]() { startUpdateInstall(); }, true},
        }, 0);
    focusManager().setFocus(m_dialog.get());
}

void ManagerActivity::startUpdateInstall() {
    if (m_updateState != UpdateUiState::Available)
        return;
    const bool preserveDisabled = m_snapshot.state == InstallationState::Disabled;
    const ReleaseInfo release = m_latestRelease;
    m_updateDownloadProgress.store(0.f);
    m_updateInstallProgress.store(0.f);
    m_updateWorkerStage.store(static_cast<int>(UpdateWorkerStage::Idle));
    m_lastDownloadPercent = -1;
    m_lastInstallPercent = -1;
    m_lastUpdateStage = static_cast<int>(UpdateWorkerStage::Idle);
    m_updateState = UpdateUiState::Installing;
    beginUpdateInputBlock();
    m_updateProgressDialog->show(
        tr("manager.update_progress_title", "Installing HomeNX update"));
    m_updateProgressDialog->setProgress(
        0.f, 0.f, tr("manager.update_preparing", "Preparing update..."));
    m_updateInstallFuture = std::async(std::launch::async,
        [this, release, preserveDisabled]() {
            return ReleaseUpdater::install(release, preserveDisabled,
                                           m_updateDownloadProgress,
                                           m_updateInstallProgress,
                                           m_updateWorkerStage);
        });
    refreshPresentation();
}

void ManagerActivity::syncUpdater() {
    using namespace std::chrono_literals;
    if (m_updateState == UpdateUiState::Checking && m_updateCheckFuture.valid()
        && m_updateCheckFuture.wait_for(0s) == std::future_status::ready) {
        try {
            m_latestRelease = m_updateCheckFuture.get();
            m_updateState = m_latestRelease.updateAvailable || m_snapshot.state == InstallationState::Missing
                ? UpdateUiState::Available : UpdateUiState::UpToDate; // (not installed: the newest is the one to install)
        } catch (const std::exception& ex) {
            m_updateError = ex.what();
            m_updateState = UpdateUiState::Error;
            switchu::FileLog::log("[updater] check failed: %s", ex.what());
        } catch (...) {
            m_updateError = "Unknown update check error";
            m_updateState = UpdateUiState::Error;
        }
        refreshPresentation();
        focusFirstAvailable();
        if (m_autoInstall) {
            m_autoInstall = false;
            if (m_updateState == UpdateUiState::Available)
                startUpdateInstall();
        }
    }

    if (m_updateState == UpdateUiState::Installing && m_updateInstallFuture.valid()) {
        const int downloadPercent = std::clamp(
            static_cast<int>(m_updateDownloadProgress.load() * 100.f), 0, 100);
        const int installPercent = std::clamp(
            static_cast<int>(m_updateInstallProgress.load() * 100.f), 0, 100);
        const int workerStage = m_updateWorkerStage.load();
        if (downloadPercent != m_lastDownloadPercent
            || installPercent != m_lastInstallPercent
            || workerStage != m_lastUpdateStage) {
            m_lastDownloadPercent = downloadPercent;
            m_lastInstallPercent = installPercent;
            m_lastUpdateStage = workerStage;
            std::string status;
            switch (static_cast<UpdateWorkerStage>(workerStage)) {
                case UpdateWorkerStage::Downloading:
                    status = tr("manager.update_stage_downloading", "Downloading update...");
                    break;
                case UpdateWorkerStage::Verifying:
                    status = tr("manager.update_stage_verifying", "Verifying download...");
                    break;
                case UpdateWorkerStage::Extracting:
                    status = tr("manager.update_stage_extracting", "Preparing installation...");
                    break;
                case UpdateWorkerStage::Installing:
                    status = tr("manager.update_stage_installing", "Installing files...");
                    break;
                default:
                    status = tr("manager.update_preparing", "Preparing update...");
                    break;
            }
            m_updateProgressDialog->setProgress(
                m_updateDownloadProgress.load(), m_updateInstallProgress.load(), status);
            refreshPresentation();
        }
        if (m_updateInstallFuture.wait_for(0s) == std::future_status::ready) {
            const UpdateInstallResult result = m_updateInstallFuture.get();
            m_updateProgressDialog->hide();
            endUpdateInputBlock();
            if (result.success) {
                useCardsAsHome();
                m_updateState = UpdateUiState::UpToDate;
                m_restartRequired = true;
                m_errorMessage.clear();
                refreshState();
            } else {
                m_updateState = UpdateUiState::Error;
                m_updateError = result.error;
                m_dialog->show(
                    tr("manager.update_error_title", "Update failed"),
                    result.error,
                    {{tr("manager.ok", "OK"), {}, true}});
                focusManager().setFocus(m_dialog.get());
            }
            refreshPresentation();
            focusFirstAvailable();
        }
    }
}

void ManagerActivity::beginUpdateInputBlock() {
    if (!m_exitLockedForUpdate) {
        const Result rc = appletLockExit();
        m_exitLockedForUpdate = R_SUCCEEDED(rc);
        switchu::FileLog::log("[updater] exit lock result=0x%X", rc);
    }
    if (!m_homeBlockedForUpdate) {
        const Result rc = appletBeginBlockingHomeButtonShortAndLongPressed(0);
        m_homeBlockedForUpdate = R_SUCCEEDED(rc);
        switchu::FileLog::log("[updater] HOME block result=0x%X", rc);
    }
}

void ManagerActivity::endUpdateInputBlock() {
    if (m_homeBlockedForUpdate) {
        const Result rc = appletEndBlockingHomeButtonShortAndLongPressed();
        switchu::FileLog::log("[updater] HOME unblock result=0x%X", rc);
        m_homeBlockedForUpdate = false;
    }
    if (m_exitLockedForUpdate) {
        const Result rc = appletUnlockExit();
        switchu::FileLog::log("[updater] exit unlock result=0x%X", rc);
        m_exitLockedForUpdate = false;
    }
}

void ManagerActivity::requestToggle() {
    if (m_loading || m_restartRequired)
        return;
    const bool enable = m_snapshot.state == InstallationState::Disabled;
    const std::string title = enable
        ? tr("manager.confirm_enable_title", "Enable HomeNX?")
        : tr("manager.confirm_disable_title", "Disable HomeNX?");
    const std::string message = tr("manager.confirm_toggle_message",
        "The change will take effect after a restart.");
    m_dialog->show(title, message,
        {
            {tr("manager.cancel", "Cancel"), {}, true},
            {enable ? tr("manager.enable", "Enable HomeNX") : tr("manager.disable", "Disable HomeNX"),
             [this, enable]() {
                 m_pendingTargetEnabled = enable;
                 m_loading = true;
                 m_errorMessage.clear();
                 m_operationDelayFrames = 2;
                 refreshPresentation();
             }, true},
        }, 0);
    focusManager().setFocus(m_dialog.get());
}

// CardsNX's look: written into its settings at once; it shows when HOME starts again.
void ManagerActivity::requestLook(int style, int layout) {
    if (m_loading || (style == m_lookStyle && layout == m_lookLayout))
        return;
    if (!writeLook(style, layout)) {
        m_errorMessage = tr("manager.look_failed", "The look couldn't be saved on the SD card.");
        refreshPresentation();
        return;
    }
    switchu::FileLog::log("[look] style %d layout %d", style, layout);
    m_lookStyle = style;
    if (style != kSmokeStyle && style != kTwoStyle) m_cardsStyle = style;
    m_lookLayout = layout;
    m_lookChanged = true;
    m_restartRequired = true;
    m_errorMessage.clear();
    refreshPresentation();
}

void ManagerActivity::performPendingToggle() {
    const ToggleResult result = m_installation.setEnabled(m_pendingTargetEnabled);
    m_loading = false;
    m_snapshot = result.snapshot;
    if (result.success) {
        if (m_pendingTargetEnabled) useCardsAsHome();
        m_restartRequired = true;
        m_errorMessage.clear();
    } else {
        showError(result.error, result.detail);
    }
    refreshPresentation();
    focusFirstAvailable();
}

std::string ManagerActivity::errorText(ToggleError error, int detail) const {
    std::string message;
    switch (error) {
        case ToggleError::InvalidState:
            message = tr("manager.error_invalid", "The installation state changed. No action was taken.");
            break;
        case ToggleError::MissingMenuPayload:
            message = tr("manager.error_payload", "The HomeNX menu payload is incomplete. Activation was cancelled.");
            break;
        case ToggleError::RenameFailed:
            message = tr("manager.error_rename", "The Atmosphere override could not be renamed.");
            break;
        case ToggleError::VerificationFailed:
            message = tr("manager.error_verify", "The change could not be verified and was rolled back.");
            break;
        case ToggleError::CommitFailed:
            message = tr("manager.error_commit", "The SD card could not be synchronized. The change was rolled back.");
            break;
        case ToggleError::RollbackFailed:
            message = tr("manager.error_rollback", "Rollback failed. Check the HomeNX override files before restarting.");
            break;
        case ToggleError::RebootFailed:
            message = tr("manager.error_reboot", "The console could not be restarted. The configuration change is still saved.");
            break;
        default:
            message = tr("manager.error_unknown", "An unexpected error occurred.");
            break;
    }
    if (detail != 0) {
        char suffix[32]{};
        std::snprintf(suffix, sizeof(suffix), " (0x%X)", static_cast<unsigned>(detail));
        message += suffix;
    }
    return message;
}

void ManagerActivity::showError(ToggleError error, int detail) {
    m_errorMessage = errorText(error, detail);
    switchu::FileLog::log("[ui] operation error=%u detail=0x%X",
                          static_cast<unsigned>(error),
                          static_cast<unsigned>(detail));
    m_dialog->show(tr("manager.error_title", "Operation failed"), m_errorMessage,
                   {{tr("manager.ok", "OK"), {}, true}});
    focusManager().setFocus(m_dialog.get());
}

void ManagerActivity::requestReboot() {
    if (!m_restartRequired || m_loading || m_rebooting)
        return;
    m_dialog->show(
        tr("manager.reboot_confirm_title", "Restart the console?"),
        tr("manager.reboot_confirm_message",
           "Close any other software and save your work before restarting."),
        {
            {tr("manager.cancel", "Cancel"), {}, true},
            {tr("manager.reboot", "Restart"), [this]() {
                 // Let the confirmation dialog close before invoking power
                 // services. This also keeps any fallback error dialog visible.
                 m_rebooting = true;
                 m_rebootDelayFrames = 2;
                 refreshPresentation();
             }, true},
        }, 0);
    focusManager().setFocus(m_dialog.get());
}

void ManagerActivity::rebootNow() {
    switchu::FileLog::log("[power] reboot requested");
    switchu::FileLog::close();
    if (!switchu::commitSdCard("NXToggle reboot")) {
        switchu::FileLog::open("manager");
        m_rebooting = false;
        showError(ToggleError::CommitFailed, 0);
        refreshPresentation();
        return;
    }

    Result result = spsmInitialize();
    if (R_SUCCEEDED(result)) {
        result = spsmShutdown(true);
        spsmExit();
        if (R_SUCCEEDED(result))
            return;
    }
    const Result fallback = appletStartRebootSequence();
    if (R_SUCCEEDED(fallback))
        return;

    switchu::FileLog::open("manager");
    switchu::FileLog::log("[power] reboot failed spsm=0x%X applet=0x%X",
                          result, fallback);
    m_rebooting = false;
    showError(ToggleError::RebootFailed, static_cast<int>(fallback));
    refreshPresentation();
}

void ManagerActivity::onUpdate(float dt) {
    nxui::AnimationManager::instance().update(dt);
    syncUpdater();
    if (!m_autoUpdateChecked && !m_loading) {
        m_autoUpdateChecked = true;
        if (std::remove("sdmc:/config/CardsNX/update/autostart") == 0) {
            m_autoInstall = true;
            startUpdateCheck();
        }
    }
    if (m_dialog && m_dialog->isActive())
        m_dialog->handleTouch(app().input());

    if (m_operationDelayFrames > 0) {
        --m_operationDelayFrames;
        if (m_operationDelayFrames == 0)
            performPendingToggle();
    }

    if (m_rebootDelayFrames > 0) {
        --m_rebootDelayFrames;
        if (m_rebootDelayFrames == 0)
            rebootNow();
    }

    nxui::Widget* focused = focusManager().current();
    auto syncButton = [focused](ButtonView& view) {
        if (!view.button)
            return;
        const float emphasis = focused == view.button.get() && view.button->isFocusable()
            ? 1.f : 0.f;
        view.button->setVisualState(view.button->isFocusable() ? 1.f : 0.55f,
                                    emphasis);
    };
    syncButton(m_toggleButton);
    syncButton(m_updateButton);
    for (ButtonView& look : m_lookButtons) syncButton(look);
    syncButton(m_rebootButton);
    syncButton(m_laterButton);

    if (m_cursor && focused && !(m_dialog && m_dialog->isActive()) && focused->isFocusable())
        m_cursor->moveTo(focused->focusRect().expanded(6.f), focusRadius(focused), 0.13f);
}

void ManagerActivity::onRender(nxui::Renderer&) {
}

// What the widgets don't draw: the app icon and version pill, the power ring
// in the state's colour, the update icon and the "how it works" list.
void ManagerActivity::drawDecor(nxui::Renderer& r) {
    const float t = seconds();
    // The app icon on a raised square, the version pill (with the state's dot).
    softRaised(r, {64.f, 36.f, 69.f, 69.f}, 20.f);
    if (m_appIcon.valid())
        r.drawTextureRounded(&m_appIcon, {64.f, 36.f, 69.f, 69.f}, 20.f);
    const std::string version = ReleaseUpdater::displayVersion();
    const float vw = m_smallFont.measure(version).x * 0.86f + 52.f;
    const nxui::Rect pill{1216.f - vw, 50.f, vw, 44.f};
    softRaised(r, pill, 22.f);
    r.drawCircle({pill.x + 22.f, pill.y + 22.f}, 5.f, m_stateColor, 16);
    r.drawText(version, {pill.x + 34.f, pill.y + 11.f}, &m_smallFont, kText, 0.86f);

    // The three cards.
    softRaised(r, {64.f, 133.f, 520.f, 507.f}, 43.f);
    softRaised(r, {608.f, 133.f, 608.f, 269.f}, 43.f);
    softRaised(r, {608.f, 421.f, 608.f, 219.f}, 43.f);

    // The power button: pressed in, its ring glowing in the blue while CardsNX is on.
    const nxui::Vec2 c{324.f, 284.f};
    const bool on = m_runtimeState == InstallationState::Enabled;
    const float pulse = on ? 0.5f + 0.5f * std::sin(t * 2.2f) : 0.f;
    if (on) {
        for (int i = 0; i < 6; ++i)
            r.drawCircle(c, 96.f + 8.f * static_cast<float>(i) + 4.f * pulse, kBlue.withAlpha(0.05f * (6 - i) / 6.f), 64);
    }
    softPressed(r, {c.x - 87.f, c.y - 87.f, 174.f, 174.f}, 87.f);
    const nxui::Color glyph = m_stateColor.withAlpha(on ? 1.f : 0.8f);
    drawArc(r, c, 40.f, 35.f, 325.f, 10.f, glyph);
    r.drawLine({c.x, c.y - 52.f}, {c.x, c.y - 8.f}, glyph, 10.f);
    r.drawCircle({c.x, c.y - 52.f}, 5.f, glyph, 16);
    r.drawCircle({c.x, c.y - 8.f}, 5.f, glyph, 16);
    // The state's dot before its words.
    const std::string status = m_statusLabel->text();
    const float sw = m_titleFont.measure(status).x;
    r.drawCircle({324.f - sw * 0.5f - 18.f, 430.f}, 7.f, m_stateColor, 20);

    // The frontend (CardsNX or SmokeNX), CardsNX's four styles (a little picture of each), then the two layouts.
    r.drawText(tr("manager.frontend", "Frontend"), {637.f, 150.f}, &m_bodyFont, kText, 1.f);
    const std::string when = m_lookChanged ? tr("manager.look_after", "Shows after the restart")
                                           : tr("manager.look_when", "Changes when HOME restarts");
    r.drawText(when, {1187.f - m_smallFont.measure(when).x * 0.86f, 158.f}, &m_smallFont, m_lookChanged ? kBlue : kMuted, 0.86f);
    for (int j = 0; j < 3; ++j) { // the frontends: pills, the chosen one pressed in
        const nxui::Rect b = m_lookButtons[kFrontendAt + j].button->rect();
        const int front = m_lookStyle == kSmokeStyle ? 1 : m_lookStyle == kTwoStyle ? 2 : 0;
        const bool chosen = front == j;
        if (chosen) softPressed(r, b, b.height * 0.5f);
        else softRaised(r, b, b.height * 0.5f);
        const std::string name = j == 0 ? "CardsNX" : j == 1 ? "SmokeNX" : "2OS";
        const float nw = m_bodyFont.measure(name).x * 0.86f;
        r.drawText(name, {b.x + (b.width - nw) * 0.5f, b.y + 11.f}, &m_bodyFont, chosen ? kBlue : kMuted, 0.86f);
    }
    for (int i = 0; i < kStyleTiles; ++i) {
        const nxui::Rect b = m_lookButtons[i].button->rect();
        const bool chosen = i == m_lookStyle;
        if (chosen) softPressed(r, b, 22.f);
        else softRaised(r, b, 22.f);
        const nxui::Rect sw{b.x + 10.f, b.y + 10.f, b.width - 20.f, 50.f};
        const nxui::Color bg[] = {{0.20f, 0.32f, 0.66f, 1.f}, {0.059f, 0.067f, 0.09f, 1.f}, kFace, {0.055f, 0.055f, 0.063f, 1.f},
                                  {0.039f, 0.039f, 0.055f, 1.f}};
        r.drawRoundedRect(sw, bg[i], 12.f);
        const float pw = (sw.width - 16.f - 12.f) / 3.f;
        for (int k = 0; k < 3; ++k) {
            const nxui::Rect p{sw.x + 8.f + (pw + 6.f) * static_cast<float>(k), sw.y + 12.f, pw, 26.f};
            switch (i) {
                case 0: r.drawRoundedRect(p, k == 0 ? nxui::Color(1.f, 1.f, 1.f, 1.f) : nxui::Color(1.f, 1.f, 1.f, 0.3f), 13.f); break;
                case 1: r.drawRoundedRect(p, k == 0 ? nxui::Color(0.239f, 0.373f, 0.839f, 1.f) : nxui::Color(0.149f, 0.165f, 0.208f, 1.f), k == 0 ? 13.f : 8.f); break;
                case 2: if (k == 0) softPressed(r, p, 13.f); else softRaised(r, p, 13.f); break;
                default: r.drawRoundedRect(p, k == 0 ? nxui::Color(0.961f, 0.961f, 0.969f, 1.f) : nxui::Color(0.106f, 0.106f, 0.118f, 1.f), 13.f); break;
            }
        }
        const std::string name = kStyleNames[i];
        const float ns = std::min(0.92f, (b.width - 22.f) / std::max(1.f, m_smallFont.measure(name).x)); // (five in the row: a long name smaller)
        r.drawText(name, {b.x + 11.f, b.y + b.height - 34.f}, &m_smallFont, chosen ? kBlue : kText, ns);
        if (chosen) { // a tick in the corner
            const nxui::Vec2 k{b.x + b.width - 16.f, b.y + 16.f};
            r.drawCircle(k, 11.f, kBlue, 24);
            r.drawLine({k.x - 5.f, k.y}, {k.x - 1.5f, k.y + 4.f}, kFace, 3.f);
            r.drawLine({k.x - 1.5f, k.y + 4.f}, {k.x + 5.f, k.y - 4.f}, kFace, 3.f);
        }
    }
    r.drawText(tr("manager.layout", "Layout"), {637.f, 361.f}, &m_smallFont, kMuted, 0.92f);
    for (int j = 0; j < 2; ++j) {
        const nxui::Rect b = m_lookButtons[kLayoutAt + j].button->rect();
        const bool chosen = j == m_lookLayout;
        if (chosen) softPressed(r, b, b.height * 0.5f);
        else softRaised(r, b, b.height * 0.5f);
        const std::string name = j == 0 ? tr("manager.layout_default", "Default") : tr("manager.layout_halo", "Halo");
        const float nw = m_smallFont.measure(name).x * 0.92f;
        r.drawText(name, {b.x + (b.width - nw) * 0.5f, b.y + 11.f}, &m_smallFont, chosen ? kBlue : kMuted, 0.92f);
    }

    // Updates: a round download icon (a red dot: there's a new build). Not installed: Install CardsNX.
    const bool missing = m_snapshot.state == InstallationState::Missing;
    const nxui::Vec2 u{662.f, 470.f};
    softRaised(r, {u.x - 25.f, u.y - 25.f, 50.f, 50.f}, 25.f);
    r.drawLine({u.x, u.y - 12.f}, {u.x, u.y + 4.f}, kText, 4.f);
    r.drawTriangle({u.x - 9.f, u.y}, {u.x + 9.f, u.y}, {u.x, u.y + 10.f}, kText);
    r.drawLine({u.x - 11.f, u.y + 15.f}, {u.x + 11.f, u.y + 15.f}, kText, 3.f);
    if (m_updateState == UpdateUiState::Available)
        r.drawCircle({u.x + 18.f, u.y - 18.f}, 6.f, kRed, 20);
    r.drawText(missing ? tr("manager.install_title", "Install CardsNX") : tr("manager.updates", "Updates"), {705.f, 440.f},
               &m_bodyFont, kText, 1.f);
}

nxui::Widget* ManagerActivity::focusRoot() {
    if (m_loading || m_rebooting || m_updateState == UpdateUiState::Checking
        || m_updateState == UpdateUiState::Installing)
        return nullptr;
    if (m_dialog && m_dialog->isActive())
        return m_dialog.get();
    return &rootBox();
}

} // namespace switchu::manager
