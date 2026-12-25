// Library screens: scanning, the library (select) screen, loading.
#include "app/App.h"
#include "app/Icons.h"
#include "app/Lighting.h"
#include "app/UiHelpers.h"
#include "app/UiKit.h"

#include <ShlObj.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/I18n.h"
#include "core/Log.h"
#include "core/TextUtil.h"
#include "asset/StageManifest.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "studio/FileDialog.h"

namespace mmdx {

using namespace ui;

namespace {

constexpr float kAppBarH = 64.0f;
constexpr float kPad = 28.0f;
constexpr float kPanelW = 440.0f;

bool MatchesFilter(const std::string& needle, const std::string& a, const std::string& b) {
    return needle.empty() || ToLowerAscii(a).find(needle) != std::string::npos ||
           ToLowerAscii(b).find(needle) != std::string::npos;
}

void CheckBadge(ImDrawList* dl, ImVec2 c, float t) {
    if (t <= 0.01f) return;
    const float r = Dp(12.0f) * (0.6f + 0.4f * t);
    dl->AddCircleFilled(ImVec2(c.x, c.y + Dp(1.0f)), r + Dp(1.5f), WithAlpha(IM_COL32(10, 40, 40, 255), 0.18f * t), 24);
    dl->AddCircleFilled(c, r, WithAlpha(P().accent, t), 24);
    Icon(dl, icon::Check, 14.0f, c, WithAlpha(P().onAccent, t));
}

} // namespace

// ---------------------------------------------------------------------------
// Shared pieces
// ---------------------------------------------------------------------------

uint64_t App::CharacterThumb(int index) {
    if (index < 0 || index >= (int)library_.characters.size()) return 0;
    const CharacterAsset& a = library_.characters[(size_t)index];
    return thumbs_.Get("c:" + a.id, ThumbnailKind::Character, {a.modelPath});
}

uint64_t App::StageThumb(int index) {
    if (index < 0 || index >= (int)library_.stages.size()) return 0;
    const StageAsset& a = library_.stages[(size_t)index];
    return thumbs_.Get("s:" + a.id, ThumbnailKind::Stage, a.parts);
}

namespace {

int NaturalCompare(const std::string& a, const std::string& b) {
    auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    auto lowerByte = [](char c) -> unsigned char {
        const unsigned char u = (unsigned char)c;
        return (u >= 'A' && u <= 'Z') ? (unsigned char)(u + ('a' - 'A')) : u;
    };
    size_t ia = 0, ib = 0;
    const size_t na = a.size(), nb = b.size();
    while (ia < na && ib < nb) {
        if (isDigit(a[ia]) && isDigit(b[ib])) {
            size_t ea = ia;
            while (ea < na && isDigit(a[ea])) ++ea;
            size_t eb = ib;
            while (eb < nb && isDigit(b[eb])) ++eb;
            size_t za = ia;
            while (za < ea && a[za] == '0') ++za;
            size_t zb = ib;
            while (zb < eb && b[zb] == '0') ++zb;
            const size_t lenA = ea - za, lenB = eb - zb;
            if (lenA != lenB) return lenA < lenB ? -1 : 1;
            for (size_t k = 0; k < lenA; ++k) {
                if (a[za + k] != b[zb + k]) return (unsigned char)a[za + k] < (unsigned char)b[zb + k] ? -1 : 1;
            }
            const size_t leadA = za - ia, leadB = zb - ib;
            if (leadA != leadB) return leadA < leadB ? -1 : 1;
            ia = ea;
            ib = eb;
        } else {
            const unsigned char ca = lowerByte(a[ia]);
            const unsigned char cb = lowerByte(b[ib]);
            if (ca != cb) return ca < cb ? -1 : 1;
            ++ia;
            ++ib;
        }
    }
    if (ia == na && ib == nb) return 0;
    return ia == na ? -1 : 1;
}

} // namespace

std::vector<int> App::LibraryOrder(char kind) const {
    const size_t n = kind == 'c' ? library_.characters.size()
                                 : (kind == 's' ? library_.stages.size()
                                                : (kind == 'm' ? library_.songs.size() : 0));
    std::vector<int> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = (int)i;
    auto nameOf = [&](int idx) -> const std::string& {
        if (kind == 'c') return library_.characters[(size_t)idx].displayName;
        if (kind == 's') return library_.stages[(size_t)idx].displayName;
        return library_.songs[(size_t)idx].displayName;
    };
    auto idOf = [&](int idx) -> const std::string& {
        if (kind == 'c') return library_.characters[(size_t)idx].id;
        if (kind == 's') return library_.stages[(size_t)idx].id;
        return library_.songs[(size_t)idx].id;
    };
    std::vector<int> ranks;
    if (settings_.librarySort == 1) {
        ranks.resize(n, -1);
        for (size_t i = 0; i < n; ++i) ranks[i] = settings_.RecentAssetRank(kind, idOf((int)i));
    }
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        if (!ranks.empty()) {
            const int ra = ranks[(size_t)a], rb = ranks[(size_t)b];
            if (ra != rb) {
                if (ra >= 0 && rb >= 0) return ra < rb;
                return ra >= 0;
            }
        }
        const int cmp = NaturalCompare(nameOf(a), nameOf(b));
        if (cmp != 0) return cmp < 0;
        return idOf(a) < idOf(b);
    });
    return order;
}

// Theme choice (system / light / dark): an icon button at `pos` and its popup, right-aligned at (popupRight, popupY).
// Shared by the app bar and the studio's top bar; applies through SetThemeSetting (before the next frame).
void App::DrawThemeButton(ImVec2 pos, float popupRight, float popupY) {
    ImGui::SetCursorScreenPos(pos);
    if (IconButton("##theme", IsDark() ? icon::Moon : icon::Sun, Tr("테마"))) ImGui::OpenPopup("##themepopup");
    ImGui::SetNextWindowPos(ImVec2(popupRight, popupY), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(Dp(200.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(12.0f), Dp(12.0f)));
    if (ImGui::BeginPopup("##themepopup")) {
        const char* names[] = {Tr("시스템 설정"), Tr("라이트"), Tr("다크")};
        const char* icons[] = {icon::Globe, icon::Sun, icon::Moon};
        for (int i = 0; i < 3; ++i) {
            if (Chip((std::string("##theme") + std::to_string(i)).c_str(), names[i], icons[i], settings_.theme == i, -1.0f)) {
                SetThemeSetting(i);
                ImGui::CloseCurrentPopup();
            }
            Gap(4.0f);
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

// Settings popup (language, camera sensitivity, editing, interface, key bindings): an icon button at `pos` and its
// popup, right-aligned at (popupRight, popupY). Shared by the app bar and the studio ribbon.
void App::DrawSettingsButton(ImVec2 pos, float popupRight, float popupY) {
    settingsPopupOpen_ = false;
    ImGui::SetCursorScreenPos(pos);
    if (IconButton("##settings", icon::Gear, Tr("설정"))) ImGui::OpenPopup("##settingspopup");
    ImGui::SetNextWindowPos(ImVec2(popupRight, popupY), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(Dp(360.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(16.0f), Dp(14.0f)));
    static bool s_pendingSave = false;  // a slider moved: the ini is written when the drag ends, not every frame
    if (ImGui::BeginPopup("##settingspopup")) {
        settingsPopupOpen_ = true;
        // Save only when a value actually changed (switch toggled, slider released, key rebind, reset).
        // Never save unconditionally every frame while the popup is open, and never on every drag frame.
        bool changed = false;
        bool sliderActive = false;  // a slider row is being dragged right now
        const auto flushSave = [&](bool dragging) {
            if (!dragging && (changed || s_pendingSave)) {
                settings_.Save(settingsPath_);
                changed = false;
                s_pendingSave = false;
            }
        };

        const float popupW = ImGui::GetContentRegionAvail().x;
        const float availH = ImGui::GetIO().DisplaySize.y - ImGui::GetWindowPos().y - Dp(96.0f);
        const float bodyH = std::clamp(availH, Dp(220.0f), Dp(620.0f));

        // Scrollable body; the reset button stays pinned in a footer below it (always visible).
        ImGui::BeginChild("##settingsbody", ImVec2(popupW, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);

        SectionLabel(Tr("언어"));
        {
            // Two-column grid with explicit positions (guaranteed alignment regardless of SameLine behaviour).
            const Language langs[] = {Language::Auto, Language::Korean, Language::English, Language::Japanese,
                                    Language::Chinese};
            const float innerW = ImGui::GetContentRegionAvail().x;
            const float colGap = Dp(8.0f), rowGap = Dp(6.0f);
            const float chipH = Dp(34.0f);
            const float colW = (innerW - colGap) * 0.5f;
            const int cols = 2;
            const int rows = 3;  // 5 items in 2 columns -> 3 rows
            const ImVec2 origin = ImGui::GetCursorScreenPos();
            for (int i = 0; i < 5; ++i) {
                const int col = i % cols, row = i / cols;
                const Language l = langs[i];
                std::string label = LanguageName(l);
                if (l == Language::Auto) label += "  (" + std::string(LanguageName(DetectSystemLanguage())) + ")";
                ImGui::SetCursorScreenPos(ImVec2(origin.x + col * (colW + colGap), origin.y + row * (chipH + rowGap)));
                if (Chip((std::string("##lang") + std::to_string((int)l)).c_str(), label.c_str(), nullptr,
                         settings_.language == (int)l, colW / Dpi())) {
                    settings_.language = (int)l;
                    SetLanguage(l);
                    changed = true;
                }
            }
            ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + rows * (chipH + rowGap)));
        }

        // A labelled slider row from the kit: no second input box (Ctrl+click on the slider types a value).
        // The ini is written when the drag ends (see flushSave), never on every drag frame.
        const auto speedRow = [&](const char* id, const char* labelKo, float* v, float vmin, float vmax) {
            const bool rowChanged = SliderRow(id, Tr(labelKo), v, vmin, vmax, "%.2f");
            *v = std::clamp(*v, vmin, vmax);
            // SliderRow's last item is the slider: a drag keeps the ini untouched, releasing it writes once.
            if (ImGui::IsItemActive()) sliderActive = true;
            if (rowChanged) {
                changed = true;
                s_pendingSave = true;
            }
        };

        SectionLabel(Tr("카메라"));
        changed |= Switch("##set_invx", Tr("가로 축 반전"), &settings_.cameraInvertX);
        changed |= Switch("##set_invy", Tr("세로 축 반전"), &settings_.cameraInvertY);
        speedRow("##set_rotspd", TrKey("회전 감도"), &settings_.cameraRotateSpeed, 0.05f, 10.0f);
        speedRow("##set_panspd", TrKey("이동 감도"), &settings_.cameraPanSpeed, 0.05f, 10.0f);
        speedRow("##set_zoomspd", TrKey("줌 감도"), &settings_.cameraZoomSpeed, 0.05f, 10.0f);
        speedRow("##set_fovspd", TrKey("화각 감도"), &settings_.cameraFovSpeed, 0.05f, 10.0f);
        speedRow("##set_flyspd", TrKey("비행 속도"), &settings_.cameraFlySpeed, 0.05f, 20.0f);

        SectionLabel(Tr("편집"));
        speedRow("##set_precision", TrKey("Ctrl 정밀도"), &settings_.editorPrecisionFactor, 0.01f, 1.0f);
        ui::Tooltip(Tr("기즈모를 드래그할 때 Ctrl을 누르면 이 배율만큼 정밀하게 이동·회전합니다."));

        SectionLabel(Tr("인터페이스"));
        changed |= Switch("##set_enames", Tr("본·모프 영문 이름 표시"), &settings_.showEnglishNames);
        ui::Tooltip(Tr("PMX에 영어 이름이 있으면 목록과 툴팁에서 표시합니다 (내부 식별자는 그대로)."));
        speedRow("##set_boneoverlay", TrKey("본 오버레이 크기"), &settings_.boneOverlayScale, 0.5f, 2.5f);
        ui::Tooltip(Tr("뷰포트에서 본 마커(점과 선)의 크기입니다."));

        SectionLabel(Tr("입력"));
        {
            // Rebindable studio keys (bone tools + transport). Click a row, then press the new key.
            // The table keeps the Korean source strings; Tr() runs while drawing so a language switch retranslates.
            static std::string recAction;
            struct KeyRow { const char* action; const char* label; };
            static const KeyRow kRows[] = {
                {"toolMove",     TrKey("이동 도구 (W)")},
                {"toolRotate",   TrKey("회전 도구 (E)")},
                {"toolAutoIk",   TrKey("자동 IK 전환 (K)")},
                {"toggleBones",  TrKey("본 표시 전환 (C)")},
                {"registerPose", TrKey("키 등록 (I)")},
                {"togglePlay",   TrKey("재생/일시정지 (Space)")},
            };
            for (int ai = 0; ai < (int)(sizeof(kRows) / sizeof(kRows[0])); ++ai) {
                const bool rec = recAction == kRows[ai].action;
                const int cur = rec ? -1 : settings_.KeyFor(kRows[ai].action);
                const char* nm = cur >= 0 ? ImGui::GetKeyName((ImGuiKey)cur) : nullptr;
                const char* keyLabel = rec ? Tr("[키 입력 중...]") : ((nm && nm[0]) ? nm : "-");
                const char* rowLabel = Tr(kRows[ai].label);
                // label left, the key name on a right-aligned Secondary button (one row, like SliderRow's layout)
                const float rowW = ImGui::GetContentRegionAvail().x;
                const ImVec2 rowPos = ImGui::GetCursorScreenPos();
                const float rowH = Dp(34.0f), btnW = Dp(132.0f), btnH = Dp(30.0f);
                TextEllipsis(ImGui::GetWindowDrawList(), Font::Regular, size::Body,
                             ImVec2(rowPos.x, rowPos.y + (rowH - TextSize(Font::Regular, size::Body, rowLabel).y) * 0.5f),
                             rowPos.x + rowW - btnW - Dp(10.0f), P().ink, rowLabel);
                ImGui::SetCursorScreenPos(ImVec2(rowPos.x + rowW - btnW, rowPos.y + (rowH - btnH) * 0.5f));
                if (Button((std::string("##keybtn") + std::to_string(ai)).c_str(), keyLabel, nullptr,
                           ButtonKind::Secondary, ImVec2(132.0f, 30.0f))) {
                    if (rec) recAction.clear();
                    else recAction = kRows[ai].action;
                }
                ImGui::SetCursorScreenPos(ImVec2(rowPos.x, rowPos.y + rowH));
                if (rec) {
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {  // Escape cancels recording and is never bindable
                        recAction.clear();
                    } else {
                        for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
                            const ImGuiKey kk = (ImGuiKey)k;
                            if (kk == ImGuiKey_Escape || kk == ImGuiKey_LeftCtrl || kk == ImGuiKey_RightCtrl ||
                                kk == ImGuiKey_LeftShift || kk == ImGuiKey_RightShift || kk == ImGuiKey_LeftAlt ||
                                kk == ImGuiKey_RightAlt || kk == ImGuiKey_LeftSuper || kk == ImGuiKey_RightSuper)
                                continue;
                            if (ImGui::IsKeyPressed(kk)) {
                                settings_.keys[kRows[ai].action] = k;
                                recAction.clear();
                                changed = true;
                                break;
                            }
                        }
                    }
                }
                Gap(2.0f);
            }
        }

        ImGui::EndChild();

        // pinned footer: reset (always visible)
        ImGui::Separator();
        if (Button("##resetdefaults", Tr("카메라·단축키 기본값으로 재설정"), icon::Refresh, ButtonKind::Danger, ImVec2(-1.0f, 34.0f))) {
            settings_.cameraInvertX = settings_.cameraInvertY = false;
            settings_.cameraRotateSpeed = settings_.cameraPanSpeed = settings_.cameraZoomSpeed = 1.0f;
            settings_.cameraFovSpeed = settings_.cameraFlySpeed = 1.0f;
            settings_.editorPrecisionFactor = 0.1f;
            settings_.boneOverlayScale = 1.0f;
            settings_.keys.clear();
            changed = true;
        }
        flushSave(sliderActive);
        ImGui::EndPopup();
    } else if (s_pendingSave) {  // closed while a value was still unsaved (a drag that ended with the popup)
        settings_.Save(settingsPath_);
        s_pendingSave = false;
    }
    ImGui::PopStyleVar();
}

void App::DrawAppBar(int activeNav) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const float W = ImGui::GetIO().DisplaySize.x;
    const float h = Dp(kAppBarH);
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, h), p.surface);
    dl->AddLine(ImVec2(0, h - 0.5f), ImVec2(W, h - 0.5f), p.line);

    // Wordmark: the product name in bold ink, the "12" in Miku teal, the version in a quiet caption.
    const float x0 = Dp(kPad);
    const ImVec2 ws = TextSize(Font::Bold, 20.0f, "MMDX");
    const float ty = (h - ws.y) * 0.5f;
    Text(dl, Font::Bold, 20.0f, ImVec2(x0, ty), p.ink, "MMDX");
    Text(dl, Font::Bold, 20.0f, ImVec2(x0 + ws.x, ty), p.accentInk, "12");
    const std::string version = std::string("v") + MMDX12_VERSION;
    const ImVec2 vs = TextSize(Font::Regular, size::Small, version.c_str());
    Text(dl, Font::Regular, size::Small, ImVec2(x0 + TextSize(Font::Bold, 20.0f, "MMDX12").x + Dp(6.0f),
                                                ty + ws.y - vs.y), p.ink3, version.c_str());
    const float navX = x0 + TextSize(Font::Bold, 20.0f, "MMDX12").x + vs.x + Dp(42.0f);

    // Primary navigation.
    ImGui::SetCursorScreenPos(ImVec2(navX, (h - Dp(38.0f)) * 0.5f));
    const char* nav[] = {Tr("라이브러리"), Tr("이펙트"), Tr("갤러리"), Tr("MME"), Tr("벤치마크")};
    const char* navIcons[] = {icon::Stack, icon::Diamond, icon::Globe, icon::Sparkle, icon::Gauge};
    int sel = activeNav;
    const bool navChanged = Segmented("##nav", nav, 5, &sel, 0.0f, 38.0f, navIcons);
    const float navEnd = ImGui::GetItemRectMax().x;   // the right cluster must not run into the tabs
    if (navChanged) {
        if (sel == 4) {
            screen_ = Screen::BenchLobby;
            RefreshLeaderboard();
        } else if (sel == 3) {
            screen_ = Screen::Mme;
        } else if (sel == 2) {
            screen_ = Screen::Gallery;
        } else if (sel == 1) {
            screen_ = Screen::Shaders;
        } else {
            screen_ = Screen::Select;
        }
    }

    // Library folder (right side): opens a small editor popup.
    const std::string path = PathToUtf8(library_.root.empty() ? ResolveLibraryPath() : library_.root);
    // The path pill takes what is left between the tabs and the icon buttons (narrow windows / large UI scales):
    // full width when it fits, a folder icon alone when it does not, and the MCP badge only when it still fits.
    const float right = W - Dp(kPad);
    // four 36 px icon buttons + gaps, then the labelled team join button
    const float teamJoinW = TeamJoinButtonWidth();
    const float teamJoinX = right - Dp(160.0f) - teamJoinW;
    const float pillRight = teamJoinX - Dp(10.0f);
    const bool mcpShown = mcpServer_ && mcpServer_->IsConnected();
    const float mcpSpace = mcpShown ? Dp(68.0f + 12.0f) : 0.0f;
    float room = pillRight - (navEnd + Dp(16.0f));
    const bool mcpFits = mcpShown && room - mcpSpace >= Dp(36.0f);
    if (mcpFits) room -= mcpSpace;
    const bool compactPath = room < Dp(160.0f);
    const float pillW = compactPath ? Dp(36.0f) : std::min(Dp(300.0f), room);
    const ImVec2 pa(pillRight - pillW, (h - Dp(36.0f)) * 0.5f);

    if (mcpFits) {
        const float mcpW = Dp(68.0f);
        const ImVec2 mcpPos(pa.x - mcpW - Dp(12.0f), (h - Dp(28.0f)) * 0.5f);
        dl->AddRectFilled(mcpPos, ImVec2(mcpPos.x + mcpW, mcpPos.y + Dp(28.0f)), WithAlpha(p.accent, 0.15f), Dp(14.0f));
        dl->AddRect(mcpPos, ImVec2(mcpPos.x + mcpW, mcpPos.y + Dp(28.0f)), WithAlpha(p.accent, 0.4f), Dp(14.0f));
        Icon(dl, icon::Cpu, 14.0f, ImVec2(mcpPos.x + Dp(14.0f), mcpPos.y + Dp(14.0f)), p.accentInk);
        Text(dl, Font::Bold, size::Caption, ImVec2(mcpPos.x + Dp(28.0f), mcpPos.y + Dp(7.0f)), p.accentInk, "MCP");
        ImGui::SetCursorScreenPos(mcpPos);
        ImGui::InvisibleButton("##mcpbadge", ImVec2(mcpW, Dp(28.0f)));
        if (ImGui::IsItemHovered()) {
            std::string tip = std::string(Tr("MCP 연결됨: ")) + mcpServer_->PipeName();
            Tooltip(tip.c_str());
        }
    }

    ImGui::SetCursorScreenPos(pa);
    bool hovered = false;
    const bool clicked = CardItem("##libpath", pa, ImVec2(pa.x + pillW, pa.y + Dp(36.0f)), &hovered);
    const float hv = Anim(ImGui::GetID("##libpathanim"), hovered);
    dl->AddRectFilled(pa, ImVec2(pa.x + pillW, pa.y + Dp(36.0f)), Mix(p.sunken, Mix(p.sunken, p.lineStrong, 0.5f), hv),
                      Dp(18.0f));
    Icon(dl, icon::FolderOpen, 16.0f, ImVec2(pa.x + (compactPath ? pillW * 0.5f : Dp(20.0f)), pa.y + Dp(18.0f)), p.ink2);
    if (!compactPath)
        TextEllipsis(dl, Font::Regular, size::Small, ImVec2(pa.x + Dp(36.0f), pa.y + Dp(9.0f)),
                     pa.x + pillW - Dp(14.0f), p.ink2, path.c_str());
    if (hovered) Tooltip(compactPath ? path.c_str() : Tr("라이브러리 폴더 변경"));
    if (clicked) ImGui::OpenPopup("##libpopup");
    DrawSettingsButton(ImVec2(right - Dp(76.0f), (h - Dp(36.0f)) * 0.5f), right - Dp(40.0f), h + Dp(6.0f));
    ImGui::SetCursorScreenPos(ImVec2(right - Dp(36.0f), (h - Dp(36.0f)) * 0.5f));
    if (IconButton("##rescan", icon::Refresh, Tr("라이브러리 다시 검색"))) StartScan();

    DrawThemeButton(ImVec2(right - Dp(156.0f), (h - Dp(36.0f)) * 0.5f), right - Dp(120.0f), h + Dp(6.0f));
    DrawTeamJoinButton(ImVec2(teamJoinX, (h - Dp(36.0f)) * 0.5f));

    // About: name, version, license/credits one-liner.
    ImGui::SetCursorScreenPos(ImVec2(right - Dp(116.0f), (h - Dp(36.0f)) * 0.5f));
    if (IconButton("##about", icon::Info, Tr("정보"))) ImGui::OpenPopup("##aboutpopup");
    ImGui::SetNextWindowPos(ImVec2(right - Dp(80.0f), h + Dp(6.0f)), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(Dp(320.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(18.0f), Dp(16.0f)));
    if (ImGui::BeginPopup("##aboutpopup")) {
        ImDrawList* pdl = ImGui::GetWindowDrawList();
        TextEllipsis(pdl, Font::Bold, size::Title, ImGui::GetCursorScreenPos(), ImGui::GetCursorScreenPos().x + Dp(280.0f),
                     p.ink, "MMDX12");
        Gap(8.0f);
        {
            const std::string line = std::string(Tr("버전")) + " " + MMDX12_VERSION;
            Text(pdl, Font::Regular, size::Small, ImGui::GetCursorScreenPos(), p.ink2, line.c_str());
            ImGui::Dummy(ImVec2(0, Dp(20.0f)));
        }
        Gap(2.0f);
        PushFont(Font::Regular, size::Caption);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
        if (updater::kNightlyBuild) {
            ImGui::TextWrapped("%s", Tr("자동으로 만든 테스트 빌드예요. 여기서 저장한 프로젝트는 정식 버전에서 열리지 않을 수 있어요."));
            Gap(6.0f);
        }
        ImGui::TextWrapped("%s", Tr("MIT 라이선스. MikuMikuDance는 MikuMikuDance 개발팀의 저작물입니다."));
        ImGui::PopStyleColor();
        PopFont();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    ImGui::SetNextWindowPos(ImVec2(pa.x + pillW + Dp(166.0f), h + Dp(6.0f)), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(Dp(440.0f), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(18.0f), Dp(16.0f)));
    if (ImGui::BeginPopup("##libpopup")) {
        TextField("##libedit", Tr("라이브러리 폴더"), libraryPathEdit_, sizeof(libraryPathEdit_), -1.0f);
        Gap(4.0f);
        PushFont(Font::Regular, size::Caption);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(p.ink3));
        ImGui::TextWrapped(Tr("캐릭터(PMX·VRM·glTF·FBX), 스테이지, VMD 모션과 음원이 들어 있는 폴더입니다. characters·stages·songs 폴더에 나눠 두면 확실하고, 아무렇게나 두어도 내용으로 분류합니다. 카드를 우클릭하면 종류를 바꾸거나 숨길 수 있습니다."));
        ImGui::PopStyleColor();
        PopFont();
        Gap(8.0f);
        if (Button("##libapply", Tr("적용하고 다시 검색"), icon::Refresh, ButtonKind::Primary)) {
            settings_.libraryPath = libraryPathEdit_;
            settings_.Save(settingsPath_);
            ImGui::CloseCurrentPopup();
            StartScan();
        }
        ImGui::SameLine();
        if (Button("##libopen", Tr("탐색기에서 열기"), icon::FolderOpen, ButtonKind::Secondary))
            ShellExecuteW(nullptr, L"open", Utf8ToPath(libraryPathEdit_).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        int hiddenCount = 0;
        for (auto& [rel, k] : LoadLibraryOverrides().byPath) hiddenCount += k == AssetKind::Hidden;
        if (hiddenCount > 0) {
            Gap(6.0f);
            const std::string label = Tr("숨긴 항목 다시 표시") + std::string(" (") + std::to_string(hiddenCount) + ")";
            if (Button("##libunhide", label.c_str(), icon::Eye, ButtonKind::Ghost)) {
                ImGui::CloseCurrentPopup();
                ClearHiddenOverrides();
                libraryOverridesCache_ = LoadLibraryOverrides();  // the hidden-items list changed: refresh its cache
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

// Right-click menu on a library card: reclassify, hide, or show the files in Explorer.
void App::AssetContextMenu(const std::vector<std::filesystem::path>& files, bool character) {
    if (files.empty()) return;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(12.0f), Dp(12.0f)));
    ImGui::SetNextWindowSize(ImVec2(Dp(240.0f), 0));
    if (ImGui::BeginPopupContextItem("##assetmenu")) {
        const LibraryOverrides ov = LoadLibraryOverrides();
        bool overridden = false;
        const std::filesystem::path root = library_.root.lexically_normal();
        for (const auto& f : files) {
            std::string rel = PathToUtf8(f.lexically_normal().lexically_relative(root));
            for (char& c : rel)
                if (c == '\\') c = '/';
            overridden |= ov.byPath.count(rel) > 0;
        }
        std::optional<AssetKind> pick;
        if (character && MenuItem("##asstage", Tr("스테이지로 사용"), icon::Mountains)) pick = AssetKind::Stage;
        if (!character && files.size() == 1 && MenuItem("##aschar", Tr("캐릭터로 사용"), icon::User))
            pick = AssetKind::Character;
        Gap(4.0f);
        if (MenuItem("##ashide", Tr("숨기기"), icon::EyeSlash)) pick = AssetKind::Hidden;
        if (overridden) {
            Gap(4.0f);
            if (MenuItem("##asauto", Tr("자동 분류로 되돌리기"), icon::Refresh)) pick = AssetKind::Auto;
        }
        Gap(4.0f);
        if (MenuItem("##asfolder", Tr("탐색기에서 보기"), icon::FolderOpen)) {
            const std::wstring args = L"/select,\"" + files[0].lexically_normal().wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            ImGui::CloseCurrentPopup();
        }
        if (pick) {
            ImGui::CloseCurrentPopup();
            SetLibraryOverride(files, *pick);
            libraryOverridesCache_ = LoadLibraryOverrides();  // the hidden-items list changed: refresh its cache
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
}

// Stage thumbnail (or the studio backdrop) with the character portrait standing in front.
void App::DrawScenePreview(const CharacterAsset* ch, const StageAsset* st, float x0, float y0, float x1, float y1,
                           float rounding) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const ImVec2 a(x0, y0), b(x1, y1);
    const int stageIndex = st ? (int)(st - library_.stages.data()) : -1;
    const uint64_t stageTex = st ? StageThumb(stageIndex) : 0;
    if (st && stageTex) {
        // cover-fit the 16:10 thumbnail
        const float aspect = (x1 - x0) / (y1 - y0), src = 512.0f / 320.0f;
        ImVec2 uv0(0, 0), uv1(1, 1);
        if (aspect > src) {
            const float v = src / aspect;
            uv0.y = (1 - v) * 0.5f;
            uv1.y = 1 - uv0.y;
        } else {
            const float u = aspect / src;
            uv0.x = (1 - u) * 0.5f;
            uv1.x = 1 - uv0.x;
        }
        dl->AddRectFilled(a, b, IM_COL32(28, 32, 40, 255), rounding);
        dl->AddImageRounded(ImTextureRef(stageTex), a, b, uv0, uv1, IM_COL32_WHITE, rounding);
    } else if (st) {
        Skeleton(dl, a, b, rounding);
    } else {
        // Studio: the same sky-to-floor ramp the renderer uses without a stage.
        dl->AddRectFilled(a, b, IM_COL32(222, 233, 242, 255), rounding);
        const float hy = y0 + (y1 - y0) * 0.58f;
        dl->PushClipRect(a, b, true);
        dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, hy), IM_COL32(176, 205, 232, 255),
                                    IM_COL32(176, 205, 232, 255), IM_COL32(232, 239, 245, 255),
                                    IM_COL32(232, 239, 245, 255));
        dl->AddRectFilledMultiColor(ImVec2(x0, hy), ImVec2(x1, y1), IM_COL32(220, 229, 238, 255),
                                    IM_COL32(220, 229, 238, 255), IM_COL32(196, 210, 224, 255),
                                    IM_COL32(196, 210, 224, 255));
        dl->PopClipRect();
    }
    if (ch) {
        const int ci = (int)(ch - library_.characters.data());
        const uint64_t tex = CharacterThumb(ci);
        const float h = (y1 - y0) * 0.96f, w = h * 0.75f;
        const float cx = (x0 + x1) * 0.5f;
        if (tex) {
            dl->PushClipRect(a, b, true);
            dl->AddImage(ImTextureRef(tex), ImVec2(cx - w * 0.5f, y1 - h), ImVec2(cx + w * 0.5f, y1));
            dl->PopClipRect();
        }
    }
    dl->AddRect(a, b, WithAlpha(p.ink, 0.06f), rounding);
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

void App::DrawScanning() {
    BeginScreen("##scanning");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const ImVec2 c = ImGui::GetMainViewport()->GetCenter();
    const float w = Dp(360.0f);

    const ImVec2 ws = TextSize(Font::Bold, 34.0f, "MMDX12");
    const ImVec2 wm = TextSize(Font::Bold, 34.0f, "MMDX");
    const float y = c.y - Dp(70.0f);
    Text(dl, Font::Bold, 34.0f, ImVec2(c.x - ws.x * 0.5f, y), p.ink, "MMDX");
    Text(dl, Font::Bold, 34.0f, ImVec2(c.x - ws.x * 0.5f + wm.x, y), p.accentInk, "12");

    const int visited = scanProgress_.filesVisited.load(std::memory_order_relaxed);
    const int total = scanProgress_.filesTotal.load(std::memory_order_relaxed);
    const char* label = Tr("라이브러리를 살펴보는 중");
    const ImVec2 ls = TextSize(Font::Semibold, size::Body, label);
    Text(dl, Font::Semibold, size::Body, ImVec2(c.x - ls.x * 0.5f, y + ws.y + Dp(22.0f)), p.ink2, label);
    const float by = y + ws.y + Dp(54.0f);
    if (total > 0)
        ProgressBar(dl, ImVec2(c.x - w * 0.5f, by), ImVec2(c.x + w * 0.5f, by + Dp(6.0f)), (float)visited / (float)total);
    else
        Skeleton(dl, ImVec2(c.x - w * 0.5f, by), ImVec2(c.x + w * 0.5f, by + Dp(6.0f)), Dp(3.0f));
    const std::string count = total > 0 ? Thousands((uint64_t)visited) + " / " + Thousands((uint64_t)total) + Tr(" 파일")
                                        : Thousands((uint64_t)visited) + Tr(" 파일");
    const ImVec2 cs = TextSize(Font::Regular, size::Caption, count.c_str());
    Text(dl, Font::Regular, size::Caption, ImVec2(c.x - cs.x * 0.5f, by + Dp(16.0f)), p.ink3, count.c_str());
    const std::string version = std::string("v") + MMDX12_VERSION;
    const ImVec2 vs = TextSize(Font::Regular, size::Caption, version.c_str());
    Text(dl, Font::Regular, size::Caption, ImVec2(c.x - vs.x * 0.5f, ImGui::GetMainViewport()->Size.y - Dp(28.0f)),
         p.ink3, version.c_str());
    EndScreen();
}

// ---------------------------------------------------------------------------
// Library (select)
// ---------------------------------------------------------------------------

void App::DrawSelect() {
    BeginScreen("##select");
    DrawAppBar(0);
    const Palette& p = P();
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float pad = Dp(kPad), gap = Dp(24.0f);
    const float top = Dp(kAppBarH) + pad;
    const float panelX = ds.x - pad - Dp(kPanelW);
    const float leftX = pad, leftR = panelX - gap;

    // ---- header row: category tabs + search
    {
        const std::string l0 = Tr("캐릭터  ") + std::to_string(library_.characters.size());
        const std::string l1 = Tr("스테이지  ") + std::to_string(library_.stages.size());
        const std::string l2 = Tr("곡  ") + std::to_string(library_.songs.size());
        const char* labels[] = {l0.c_str(), l1.c_str(), l2.c_str()};
        const char* icons[] = {icon::Person, icon::Mountains, icon::Music};
        ImGui::SetCursorScreenPos(ImVec2(leftX, top));
        Segmented("##tabs", labels, 3, &libraryTab_, 0.0f, 40.0f, icons);
        char* filter = libraryTab_ == 0 ? filterCharacter_ : (libraryTab_ == 1 ? filterStage_ : filterSong_);
        const float sw = std::min(280.0f, (leftR - leftX) / Dpi() * 0.4f);
        if (revalidating_) {
            const char* updatingLabel = Tr("라이브러리 갱신 중...");
            const ImVec2 us = TextSize(Font::Regular, size::Caption, updatingLabel);
            const float indX = leftR - Dp(sw) - us.x - Dp(16.0f);
            if (indX > leftX + Dp(360.0f)) {
                Text(ImGui::GetWindowDrawList(), Font::Regular, size::Caption,
                     ImVec2(indX, top + Dp(12.0f)), p.ink3, updatingLabel);
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(leftR - Dp(sw), top + Dp(1.0f)));
        const char* hints[] = {Tr("캐릭터 검색"), Tr("스테이지 검색"), Tr("곡 검색")};
        SearchField("##search", filter, 128, hints[libraryTab_], sw);
    }

    // ---- library view controls (their own row BELOW the tabs, so they never overlap the tab buttons)
    const float controlsY = top + Dp(48.0f);
    const float gridTop = controlsY + Dp(40.0f);
    ImGui::SetCursorScreenPos(ImVec2(leftX + Dp(2.0f), controlsY));
    {
        // view toggle + hidden items, styled like the category tabs (segmented)
        const char* viewLabels[2] = {Tr("격자"), Tr("목록")};
        int viewMode = libraryListView_ ? 1 : 0;
        if (Segmented("##libview", viewLabels, 2, &viewMode, 108.0f, 30.0f)) libraryListView_ = viewMode == 1;
        ImGui::SameLine(0, Dp(10.0f));
        if (Chip("##showhidden", Tr("숨긴 항목"), icon::EyeSlash, libraryShowHidden_, 150.0f)) {
            libraryShowHidden_ = !libraryShowHidden_;
            if (libraryShowHidden_) libraryOverridesCache_ = LoadLibraryOverrides();  // read the file once per open
        }
        ImGui::SameLine(0, Dp(12.0f));
        if (!libraryShowHidden_) {
            // stepped column count (2..7): minus / "열 N" / plus, one compact row
            const float stepH = Dp(30.0f), btn = Dp(24.0f);
            ImGui::PushID("##tilescale");
            float x = ImGui::GetCursorScreenPos().x;
            ImGui::SetCursorScreenPos(ImVec2(x, controlsY + (stepH - btn) * 0.5f));
            if (IconButton("##minus", icon::Minus, Tr("열 줄이기"), false, 24.0f) && libraryCols_ > 2) --libraryCols_;
            x = ImGui::GetItemRectMax().x + Dp(6.0f);
            char label[32];
            std::snprintf(label, sizeof(label), Tr("열 %d"), libraryCols_);
            const ImVec2 ts = TextSize(Font::Semibold, size::Small, label);
            Text(ImGui::GetWindowDrawList(), Font::Semibold, size::Small,
                 ImVec2(x, controlsY + (stepH - ts.y) * 0.5f), p.ink2, label);
            x += std::max(ts.x, Dp(44.0f)) + Dp(6.0f);
            ImGui::SetCursorScreenPos(ImVec2(x, controlsY + (stepH - btn) * 0.5f));
            if (IconButton("##plus", icon::Plus, Tr("열 늘리기"), false, 24.0f) && libraryCols_ < 7) ++libraryCols_;
            ImGui::PopID();
            libraryCols_ = std::clamp(libraryCols_, 2, 7);
            const char* sortLabels[2] = {Tr("이름"), Tr("최근 사용")};
            const float sortW = Dp(8.0f) + TextSize(Font::Semibold, size::Small, sortLabels[0]).x + Dp(28.0f) +
                                TextSize(Font::Semibold, size::Small, sortLabels[1]).x + Dp(28.0f);
            const float stepperEnd = ImGui::GetItemRectMax().x;
            const float sortX = std::max(stepperEnd + Dp(10.0f), leftR - sortW);
            ImGui::SetCursorScreenPos(ImVec2(sortX, controlsY));
            if (Segmented("##libsort", sortLabels, 2, &settings_.librarySort, 0.0f, 30.0f))
                settings_.Save(settingsPath_);
        }
    }
    // ---- content grid
    ImGui::SetCursorScreenPos(ImVec2(leftX - Dp(6.0f), gridTop - Dp(6.0f)));
    ImGui::BeginChild("##grid", ImVec2(leftR - leftX + Dp(12.0f), ds.y - gridTop - pad + Dp(12.0f)), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float inset = Dp(6.0f);
        const float availW = ImGui::GetContentRegionAvail().x - inset * 2.0f - Dp(10.0f);
        const ImVec2 origin(ImGui::GetCursorScreenPos().x + inset, ImGui::GetCursorScreenPos().y + inset);
        const float cgap = Dp(16.0f);
        float contentH = 0;

        // One list row's look, shared by the list view and the hidden-items list: surface, hover tint, the accent
        // tint of a selected grid card, the name in ink and the meta in a caption on the right.
        const auto drawRowLook = [&](ImVec2 a, ImVec2 b, const char* name, const char* meta, float hv, float sv,
                                     float rightInset) {
            const float r = Dp(10.0f);
            dl->AddRectFilled(a, b, Mix(Mix(p.surface, p.sunken, hv * 0.35f), p.accentSoft, sv), r);
            dl->AddRect(a, b, Mix(WithAlpha(p.ink, 0.05f), p.accent, sv), r, 0, sv > 0.5f ? Dp(2.0f) : 1.0f);
            const float cy = (a.y + b.y) * 0.5f;
            const float maxX = b.x - Dp(12.0f) - rightInset;
            const ImVec2 ns = TextSize(Font::Semibold, size::Body, name);
            TextEllipsis(dl, Font::Semibold, size::Body, ImVec2(a.x + Dp(14.0f), cy - ns.y * 0.5f), maxX, p.ink, name);
            if (meta && *meta) {
                const ImVec2 ms = TextSize(Font::Regular, size::Caption, meta);
                const float metaX = maxX - ms.x;
                const float nameEnd = a.x + Dp(14.0f) + ns.x;
                if (metaX > nameEnd + Dp(12.0f))
                    Text(dl, Font::Regular, size::Caption, ImVec2(metaX, cy - ms.y * 0.5f), p.ink3, meta);
            }
        };

        if (libraryShowHidden_) {
            // The list is reloaded when the view opens and after an unhide (never once per frame: no file read here).
            const LibraryOverrides& ov = libraryOverridesCache_;
            const std::filesystem::path root = ResolveLibraryPath().lexically_normal();
            const float rowH = Dp(38.0f), rgap = Dp(4.0f);
            int count = 0;
            bool unhid = false;
            for (const auto& [rel, k] : ov.byPath) {
                if (k != AssetKind::Hidden) continue;
                const ImVec2 ra(origin.x, origin.y + count * (rowH + rgap));
                const ImVec2 rb(origin.x + availW, ra.y + rowH);
                ++count;
                if (!ImGui::IsRectVisible(ra, rb)) continue;
                const std::filesystem::path full = root / Utf8ToPath(rel);
                const std::string name = PathToUtf8(full.filename());
                const char* action = Tr("다시 표시");
                const float btnW = Dp(96.0f), btnH = Dp(28.0f);
                ImGui::PushID(rel.c_str());
                const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ra, rb);
                drawRowLook(ra, rb, name.c_str(), rel.c_str(), Anim(ImGui::GetID("##hv"), hovered, 14.0f), 0.0f,
                            btnW + Dp(18.0f));
                ImGui::SetCursorScreenPos(ImVec2(rb.x - Dp(10.0f) - btnW, ra.y + (rowH - btnH) * 0.5f));
                if (Button("##unhide", action, icon::Eye, ButtonKind::Ghost, ImVec2(96.0f, 28.0f))) {
                    SetLibraryOverride({full}, AssetKind::Auto);
                    unhid = true;
                }
                ImGui::PopID();
            }
            if (unhid) libraryOverridesCache_ = LoadLibraryOverrides();  // the list changed: reload once
            contentH = std::max(contentH, count * (rowH + rgap));
            if (count == 0) {
                const ImVec2 ms = TextSize(Font::Semibold, size::Title, Tr("숨긴 항목 없음"));
                Text(dl, Font::Semibold, size::Title, ImVec2(origin.x + (availW - ms.x) * 0.5f, origin.y + Dp(80.0f)),
                     p.ink2, Tr("숨긴 항목 없음"));
            }
        } else if (libraryListView_) {
            // Rows wear the grid cards' look: hover, the accent tint of the selection, click to select and the same
            // right-click menu (one CardItem per row, exactly like a card).
            const float rowH = Dp(38.0f), rgap = Dp(4.0f);
            const auto rowRect = [&](int i) {
                const ImVec2 ra(origin.x, origin.y + i * (rowH + rgap));
                return std::pair<ImVec2, ImVec2>(ra, ImVec2(ra.x + availW, ra.y + rowH));
            };
            if (libraryTab_ == 0) {
                const std::string needle = ToLowerAscii(filterCharacter_);
                int n = 0;
                for (const int i : LibraryOrder('c')) {
                    const CharacterAsset& a = library_.characters[(size_t)i];
                    if (!MatchesFilter(needle, a.displayName, a.id)) continue;
                    const auto [ra, rb] = rowRect(n);
                    ++n;
                    if (!ImGui::IsRectVisible(ra, rb)) continue;
                    const std::string meta = std::string(Tr("정점 ")) + Thousands(a.vertexCount) +
                                             std::string(Tr("  ·  본 ")) + Thousands(a.boneCount);
                    ImGui::PushID(i);
                    bool hovered = false;
                    if (CardItem("##row", ra, rb, &hovered, a.displayName.c_str())) {
                        selCharacter_ = i;
                        settings_.lastCharacter = a.id;
                    }
                    AssetContextMenu({a.modelPath}, true);
                    const bool sel = selCharacter_ == i;
                    drawRowLook(ra, rb, a.displayName.c_str(), meta.c_str(), Anim(ImGui::GetID("##hv"), hovered),
                                Anim(ImGui::GetID("##sv"), sel, 14.0f), 0.0f);
                    ImGui::PopID();
                }
                contentH = std::max(contentH, n * (rowH + rgap));
                if (n == 0) contentH = std::max(contentH, Dp(120.0f));
            } else if (libraryTab_ == 1) {
                const std::string needle = ToLowerAscii(filterStage_);
                int n = 0;
                {   // the built-in "studio" row (no stage), like the grid's studio card
                    const auto [ra, rb] = rowRect(n);
                    ++n;
                    if (ImGui::IsRectVisible(ra, rb)) {
                        ImGui::PushID(-1);
                        bool hovered = false;
                        if (CardItem("##row", ra, rb, &hovered, Tr("스튜디오"))) {
                            selStage_ = -1;
                            settings_.lastStage.clear();
                        }
                        const bool sel = selStage_ == -1;
                        drawRowLook(ra, rb, Tr("스튜디오"), Tr("스테이지 없이 밝은 바닥 위에서"),
                                    Anim(ImGui::GetID("##hv"), hovered), Anim(ImGui::GetID("##sv"), sel, 14.0f), 0.0f);
                        ImGui::PopID();
                    }
                }
                for (const int i : LibraryOrder('s')) {
                    const StageAsset& a = library_.stages[(size_t)i];
                    if (!MatchesFilter(needle, a.displayName, a.id)) continue;
                    const auto [ra, rb] = rowRect(n);
                    ++n;
                    if (!ImGui::IsRectVisible(ra, rb)) continue;
                    const std::string meta = (a.format != "PMX" ? a.format + "  ·  " : std::string()) + Tr("파트 ") +
                                             std::to_string(a.parts.size()) + Tr("  ·  정점 ") + Thousands(a.vertexCount);
                    ImGui::PushID(i);
                    bool hovered = false;
                    if (CardItem("##row", ra, rb, &hovered, a.displayName.c_str())) {
                        selStage_ = i;
                        settings_.lastStage = a.id;
                    }
                    AssetContextMenu(a.parts, false);
                    const bool sel = selStage_ == i;
                    drawRowLook(ra, rb, a.displayName.c_str(), meta.c_str(), Anim(ImGui::GetID("##hv"), hovered),
                                Anim(ImGui::GetID("##sv"), sel, 14.0f), 0.0f);
                    ImGui::PopID();
                }
                contentH = std::max(contentH, n * (rowH + rgap));
            } else {
                const std::string needle = ToLowerAscii(filterSong_);
                int n = 0;
                for (const int i : LibraryOrder('m')) {
                    const SongAsset& a = library_.songs[(size_t)i];
                    if (!MatchesFilter(needle, a.displayName, a.id)) continue;
                    const auto [ra, rb] = rowRect(n);
                    ++n;
                    if (!ImGui::IsRectVisible(ra, rb)) continue;
                    const std::string meta = a.audioPath.empty() ? std::string(Tr("음원 없음")) : MinSec(a.durationSec);
                    ImGui::PushID(i);
                    bool hovered = false;
                    if (CardItem("##row", ra, rb, &hovered, a.displayName.c_str())) {
                        selSong_ = i;
                        settings_.lastSong = a.id;
                        ResetVideoRange();
                    }
                    const bool sel = selSong_ == i;
                    drawRowLook(ra, rb, a.displayName.c_str(), meta.c_str(), Anim(ImGui::GetID("##hv"), hovered),
                                Anim(ImGui::GetID("##sv"), sel, 14.0f), 0.0f);
                    ImGui::PopID();
                }
                contentH = std::max(contentH, n * (rowH + rgap));
                if (n == 0) contentH = std::max(contentH, Dp(120.0f));
            }
        } else if (libraryTab_ == 0) {
            const std::string needle = ToLowerAscii(filterCharacter_);
            const int cols = std::clamp(libraryCols_, 2, 7);
            const float cw = (availW - cgap * (cols - 1)) / cols;
            const float thumbH = cw * 4.0f / 3.0f, ch = thumbH + Dp(64.0f);
            int n = 0;
            for (const int i : LibraryOrder('c')) {
                const CharacterAsset& a = library_.characters[(size_t)i];
                if (!MatchesFilter(needle, a.displayName, a.id)) continue;
                const int col = n % cols, row = n / cols;
                ++n;
                const ImVec2 ca(origin.x + col * (cw + cgap), origin.y + row * (ch + cgap));
                const ImVec2 cb(ca.x + cw, ca.y + ch);
                contentH = std::max(contentH, cb.y - origin.y);
                if (!ImGui::IsRectVisible(ImVec2(ca.x, ca.y - Dp(20)), ImVec2(cb.x, cb.y + Dp(20)))) continue;
                ImGui::PushID(i);
                bool hovered = false;
                if (CardItem("##card", ca, cb, &hovered, a.displayName.c_str())) {
                    selCharacter_ = i;
                    settings_.lastCharacter = a.id;
                }
                AssetContextMenu({a.modelPath}, true);
                const bool sel = selCharacter_ == i;
                const float hv = Anim(ImGui::GetID("##hv"), hovered);
                const float sv = Anim(ImGui::GetID("##sv"), sel, 14.0f);
                const float lift = -Dp(3.0f) * hv;
                const ImVec2 a0(ca.x, ca.y + lift), b0(cb.x, cb.y + lift);
                const float r = Dp(14.0f);
                SoftShadow(dl, a0, b0, r, Dp(10.0f + 8.0f * hv), 0.07f + 0.07f * hv, ImVec2(0, Dp(3.0f + 3.0f * hv)));
                dl->AddRectFilled(a0, b0, p.surface, r);
                const ImVec2 ta(a0.x, a0.y), tb(b0.x, a0.y + thumbH);
                dl->AddRectFilled(ta, tb, Mix(p.surface, p.accentSoft, 0.85f), r, ImDrawFlags_RoundCornersTop);
                // light floor fade behind the portrait
                dl->AddRectFilledMultiColor(ImVec2(ta.x, tb.y - thumbH * 0.35f), tb, WithAlpha(p.surface, 0.0f),
                                            WithAlpha(p.surface, 0.0f), WithAlpha(p.surface, 0.55f),
                                            WithAlpha(p.surface, 0.55f));
                if (const uint64_t tex = CharacterThumb(i))
                    dl->AddImageRounded(ImTextureRef(tex), ta, tb, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, r,
                                        ImDrawFlags_RoundCornersTop);
                else
                    Skeleton(dl, ImVec2(ta.x + Dp(10), ta.y + Dp(10)), ImVec2(tb.x - Dp(10), tb.y - Dp(10)), Dp(10.0f));
                TextEllipsis(dl, Font::Semibold, size::Body, ImVec2(a0.x + Dp(14.0f), tb.y + Dp(12.0f)), b0.x - Dp(12.0f),
                             p.ink, a.displayName.c_str());
                const std::string meta = (a.format != "PMX" ? a.format + "  ·  " : std::string()) + Tr("정점 ") +
                                         Thousands(a.vertexCount) + Tr("  ·  본 ") + Thousands(a.boneCount);
                TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(a0.x + Dp(14.0f), tb.y + Dp(35.0f)),
                             b0.x - Dp(12.0f), p.ink3, meta.c_str());
                if (sv > 0.01f) dl->AddRect(a0, b0, WithAlpha(p.accent, sv), r, 0, Dp(2.0f));
                else dl->AddRect(a0, b0, WithAlpha(p.ink, 0.05f), r);
                CheckBadge(dl, ImVec2(b0.x - Dp(20.0f), a0.y + Dp(20.0f)), sv);
                ImGui::PopID();
            }
            if (n == 0) {
                const char* msg = library_.characters.empty() ? Tr("라이브러리의 characters 폴더에 모델을 넣어 주세요")
                                                              : Tr("검색 결과가 없습니다");
                const ImVec2 ms = TextSize(Font::Semibold, size::Title, msg);
                Text(dl, Font::Semibold, size::Title, ImVec2(origin.x + (availW - ms.x) * 0.5f, origin.y + Dp(80.0f)),
                     p.ink2, msg);
                if (library_.characters.empty() && !library_.root.empty()) {
                    // a new library: open the folder the message talks about (Explorer), then press rescan
                    const float bw = Dp(200.0f);
                    ImGui::SetCursorScreenPos(ImVec2(origin.x + (availW - bw) * 0.5f, origin.y + Dp(124.0f)));
                    if (Button("##openlib", Tr("라이브러리 폴더 열기"), icon::FolderOpen, ButtonKind::Secondary, ImVec2(200.0f, 0.0f))) {
                        std::error_code ec;
                        std::filesystem::create_directories(library_.root / L"characters", ec);
                        ShellExecuteW(nullptr, L"open", (library_.root / L"characters").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                }
                contentH = Dp(190.0f);
            }
        } else if (libraryTab_ == 1) {
            const std::string needle = ToLowerAscii(filterStage_);
            const int cols = std::clamp(libraryCols_, 2, 7);
            const float cw = (availW - cgap * (cols - 1)) / cols;
            const float thumbH = cw * 10.0f / 16.0f, ch = thumbH + Dp(64.0f);
            int n = 0;
            std::vector<int> order = LibraryOrder('s');
            order.insert(order.begin(), -1);
            for (const int i : order) {
                const StageAsset* a = i >= 0 ? &library_.stages[(size_t)i] : nullptr;
                if (a && !MatchesFilter(needle, a->displayName, a->id)) continue;
                const int col = n % cols, row = n / cols;
                ++n;
                const ImVec2 ca(origin.x + col * (cw + cgap), origin.y + row * (ch + cgap));
                const ImVec2 cb(ca.x + cw, ca.y + ch);
                contentH = std::max(contentH, cb.y - origin.y);
                if (!ImGui::IsRectVisible(ImVec2(ca.x, ca.y - Dp(20)), ImVec2(cb.x, cb.y + Dp(20)))) continue;
                ImGui::PushID(i);
                bool hovered = false;
                if (CardItem("##card", ca, cb, &hovered, a ? a->displayName.c_str() : Tr("스튜디오"))) {
                    selStage_ = i;
                    settings_.lastStage = a ? a->id : std::string();
                }
                if (a) AssetContextMenu(a->parts, false);
                const bool sel = selStage_ == i;
                const float hv = Anim(ImGui::GetID("##hv"), hovered);
                const float sv = Anim(ImGui::GetID("##sv"), sel, 14.0f);
                const float lift = -Dp(3.0f) * hv;
                const ImVec2 a0(ca.x, ca.y + lift), b0(cb.x, cb.y + lift);
                const float r = Dp(14.0f);
                SoftShadow(dl, a0, b0, r, Dp(10.0f + 8.0f * hv), 0.07f + 0.07f * hv, ImVec2(0, Dp(3.0f + 3.0f * hv)));
                dl->AddRectFilled(a0, b0, p.surface, r);
                const ImVec2 ta(a0.x, a0.y), tb(b0.x, a0.y + thumbH);
                if (a) {
                    if (const uint64_t tex = StageThumb(i)) {
                        dl->AddRectFilled(ta, tb, IM_COL32(28, 32, 40, 255), r, ImDrawFlags_RoundCornersTop);
                        dl->AddImageRounded(ImTextureRef(tex), ta, tb, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, r,
                                            ImDrawFlags_RoundCornersTop);
                    } else {
                        Skeleton(dl, ImVec2(ta.x + Dp(10), ta.y + Dp(10)), ImVec2(tb.x - Dp(10), tb.y - Dp(10)), Dp(10.0f));
                    }
                } else {
                    dl->PushClipRect(ta, tb, true);
                    DrawScenePreview(nullptr, nullptr, ta.x, ta.y, tb.x, tb.y + r, r);
                    dl->PopClipRect();
                    Icon(dl, icon::Sun, 30.0f, ImVec2((ta.x + tb.x) * 0.5f, (ta.y + tb.y) * 0.5f), WithAlpha(p.ink2, 0.55f));
                }
                const char* name = a ? a->displayName.c_str() : Tr("스튜디오");
                TextEllipsis(dl, Font::Semibold, size::Body, ImVec2(a0.x + Dp(14.0f), tb.y + Dp(12.0f)), b0.x - Dp(12.0f),
                             p.ink, name);
                const std::string meta = a ? (a->format != "PMX" ? a->format + "  ·  " : std::string()) + Tr("파트 ") +
                                                 std::to_string(a->parts.size()) + Tr("  ·  정점 ") + Thousands(a->vertexCount)
                                           : std::string(Tr("스테이지 없이 밝은 바닥 위에서"));
                TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(a0.x + Dp(14.0f), tb.y + Dp(35.0f)),
                             b0.x - Dp(12.0f), p.ink3, meta.c_str());
                if (sv > 0.01f) dl->AddRect(a0, b0, WithAlpha(p.accent, sv), r, 0, Dp(2.0f));
                else dl->AddRect(a0, b0, WithAlpha(p.ink, 0.05f), r);
                CheckBadge(dl, ImVec2(b0.x - Dp(20.0f), a0.y + Dp(20.0f)), sv);
                ImGui::PopID();
            }
            if (n == 1 && !needle.empty()) {  // only the built-in "no stage" card is left
                const char* msg = Tr("검색 결과가 없습니다");
                const ImVec2 ms = TextSize(Font::Semibold, size::Title, msg);
                Text(dl, Font::Semibold, size::Title, ImVec2(origin.x + (availW - ms.x) * 0.5f, origin.y + ch + Dp(40.0f)),
                     p.ink2, msg);
                contentH = std::max(contentH, ch + Dp(100.0f));
            }
        } else {
            const std::string needle = ToLowerAscii(filterSong_);
            const float rowH = Dp(68.0f), rgap = Dp(8.0f);
            int n = 0;
            for (const int i : LibraryOrder('m')) {
                const SongAsset& a = library_.songs[(size_t)i];
                if (!MatchesFilter(needle, a.displayName, a.id)) continue;
                const ImVec2 ra(origin.x, origin.y + n * (rowH + rgap)), rb(origin.x + availW, ra.y + rowH);
                ++n;
                contentH = std::max(contentH, rb.y - origin.y);
                if (!ImGui::IsRectVisible(ra, rb)) continue;
                ImGui::PushID(i);
                bool hovered = false;
                if (CardItem("##row", ra, rb, &hovered, a.displayName.c_str())) {
                    selSong_ = i;
                    settings_.lastSong = a.id;
                    ResetVideoRange();
                }
                const bool sel = selSong_ == i;
                const float hv = Anim(ImGui::GetID("##hv"), hovered);
                const float sv = Anim(ImGui::GetID("##sv"), sel, 14.0f);
                const float r = Dp(14.0f);
                SoftShadow(dl, ra, rb, r, Dp(8.0f), 0.05f + 0.05f * hv, ImVec2(0, Dp(2.0f)));
                dl->AddRectFilled(ra, rb, Mix(Mix(p.surface, p.sunken, hv * 0.35f), p.accentSoft, sv), r);
                dl->AddRect(ra, rb, Mix(WithAlpha(p.ink, 0.05f), p.accent, sv), r, 0, sv > 0.5f ? Dp(2.0f) : 1.0f);
                const ImVec2 ia(ra.x + Dp(14.0f), ra.y + Dp(14.0f)), ib(ia.x + Dp(40.0f), ia.y + Dp(40.0f));
                dl->AddRectFilled(ia, ib, Mix(p.accentSoft, p.surface, sv), Dp(10.0f));
                Icon(dl, icon::Music, 20.0f, ImVec2((ia.x + ib.x) * 0.5f, (ia.y + ib.y) * 0.5f), p.accentInk);
                const float tx = ib.x + Dp(14.0f);
                const float durX = rb.x - Dp(64.0f);
                TextEllipsis(dl, Font::Semibold, size::Body, ImVec2(tx, ra.y + Dp(14.0f)), durX - Dp(16.0f), p.ink,
                             a.displayName.c_str());
                // feature badges
                float bx = tx;
                const float by = ra.y + Dp(38.0f);
                ImVec2 bs;
                if (!a.audioPath.empty()) {
                    Badge(dl, ImVec2(bx, by), Tr("음원"), WithAlpha(p.accent, 0.16f), p.accentInk, &bs);
                    bx += bs.x + Dp(6.0f);
                } else {
                    Badge(dl, ImVec2(bx, by), Tr("음원 없음"), p.warnSoft, p.warn, &bs);
                    bx += bs.x + Dp(6.0f);
                }
                if (!a.cameraVmd.empty()) {
                    Badge(dl, ImVec2(bx, by), Tr("카메라 모션"), WithAlpha(p.ink, 0.06f), p.ink2, &bs);
                    bx += bs.x + Dp(6.0f);
                }
                if (!a.extraVmds.empty()) Badge(dl, ImVec2(bx, by), Tr("표정"), WithAlpha(p.ink, 0.06f), p.ink2, &bs);
                const std::string dur = MinSec(a.durationSec);
                const ImVec2 dsz = TextSize(Font::Semibold, size::Body, dur.c_str());
                if (sv > 0.01f)
                    CheckBadge(dl, ImVec2(rb.x - Dp(28.0f), ra.y + rowH * 0.5f), sv);
                const float durRight = sv > 0.01f ? rb.x - Dp(52.0f) : rb.x - Dp(20.0f);
                Text(dl, Font::Semibold, size::Body, ImVec2(durRight - dsz.x, ra.y + (rowH - dsz.y) * 0.5f), p.ink2,
                     dur.c_str());
                ImGui::PopID();
            }
            if (n == 0) {
                const char* msg = library_.songs.empty() ? Tr("라이브러리 폴더에 VMD 댄스 모션을 넣어 주세요")
                                                         : Tr("검색 결과가 없습니다");
                const ImVec2 ms = TextSize(Font::Semibold, size::Title, msg);
                Text(dl, Font::Semibold, size::Title, ImVec2(origin.x + (availW - ms.x) * 0.5f, origin.y + Dp(80.0f)),
                     p.ink2, msg);
                if (library_.songs.empty() && !library_.root.empty()) {
                    // a new library: open the folder the message talks about (Explorer), then press rescan
                    const float bw = Dp(200.0f);
                    ImGui::SetCursorScreenPos(ImVec2(origin.x + (availW - bw) * 0.5f, origin.y + Dp(124.0f)));
                    if (Button("##openlib", Tr("라이브러리 폴더 열기"), icon::FolderOpen, ButtonKind::Secondary, ImVec2(200.0f, 0.0f))) {
                        std::error_code ec;
                        std::filesystem::create_directories(library_.root / L"songs", ec);
                        ShellExecuteW(nullptr, L"open", (library_.root / L"songs").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                }
                contentH = Dp(190.0f);
            }
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(ImVec2(availW, contentH + inset * 2.0f));
    }
    ImGui::EndChild();

    // ---- right panel: the scene being assembled + graphics + play
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 pa(panelX, top), pb(ds.x - pad, ds.y - pad);
        Panel(dl, pa, pb, Dp(18.0f), 1.0f);
        const float ip = Dp(20.0f);
        const float innerW = pb.x - pa.x - ip * 2.0f;
        const CharacterAsset* ch = selCharacter_ >= 0 ? &library_.characters[(size_t)selCharacter_] : nullptr;
        const StageAsset* st = selStage_ >= 0 ? &library_.stages[(size_t)selStage_] : nullptr;
        const SongAsset* song = selSong_ >= 0 ? &library_.songs[(size_t)selSong_] : nullptr;

        // preview
        const float prevH = innerW * 0.38f;
        DrawScenePreview(ch, st, pa.x + ip, pa.y + ip, pb.x - ip, pa.y + ip + prevH, Dp(12.0f));
        if (!ch) {
            const char* msg = Tr("캐릭터를 골라 주세요");
            const ImVec2 ms = TextSize(Font::Semibold, size::Body, msg);
            Text(dl, Font::Semibold, size::Body, ImVec2(pa.x + ip + (innerW - ms.x) * 0.5f, pa.y + ip + prevH * 0.5f - ms.y),
                 WithAlpha(p.ink2, 0.8f), msg);
        }
        float y = pa.y + ip + prevH + Dp(18.0f);
        TextEllipsis(dl, Font::Bold, size::Heading, ImVec2(pa.x + ip, y), pb.x - ip, song ? p.ink : p.ink3,
                     song ? song->displayName.c_str() : Tr("곡을 골라 주세요"));
        y += Dp(32.0f);
        {
            std::string sub = (ch ? ch->displayName : std::string(Tr("캐릭터 미선택"))) + "  ·  " +
                              (st ? st->displayName : std::string(Tr("스튜디오")));
            if (song) sub += "  ·  " + MinSec(song->durationSec);
            TextEllipsis(dl, Font::Regular, size::Small, ImVec2(pa.x + ip, y), pb.x - ip, p.ink2, sub.c_str());
        }
        // a song folder with several cameras (e.g. a plain MMD one and one made for a plugin): which one plays
        if (song && song->cameraVmds.size() >= 2) {
            y += Dp(26.0f);
            const SongAsset chosen = SongAsChosen(*song);
            const std::string current = PathToUtf8(chosen.cameraVmd.stem());
            const ImVec2 ca(pa.x + ip, y), cb(pb.x - ip, y + Dp(28.0f));
            bool hovered = false;
            if (CardItem("##songcamera", ca, cb, &hovered, Tr("카메라"))) ImGui::OpenPopup("##songcamerapop");
            dl->AddRectFilled(ca, cb, hovered ? Mix(p.sunken, p.surface, 0.3f) : p.sunken, Dp(8.0f));
            Icon(dl, icon::VideoCamera, 14.0f, ImVec2(ca.x + Dp(14.0f), (ca.y + cb.y) * 0.5f), p.ink2);
            const char* camLabel = Tr("카메라");
            Text(dl, Font::Semibold, size::Caption, ImVec2(ca.x + Dp(28.0f), ca.y + Dp(7.0f)), p.ink2, camLabel);
            const float lx = ca.x + Dp(32.0f) + TextSize(Font::Semibold, size::Caption, camLabel).x;
            TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(lx, ca.y + Dp(7.0f)), cb.x - Dp(28.0f), p.ink, current.c_str());
            Icon(dl, icon::CaretDown, 12.0f, ImVec2(cb.x - Dp(14.0f), (ca.y + cb.y) * 0.5f), p.ink2);
            Tooltip(Tr("이 곡 폴더에 카메라가 여러 개 있습니다. 플러그인용 카메라(FOVMOD 등)는 MMDX12에서 화각이 어긋날 수 있어요."));
            ImGui::SetNextWindowPos(ImVec2(ca.x, cb.y + Dp(4.0f)));
            ImGui::SetNextWindowSize(ImVec2(cb.x - ca.x, 0.0f));
            if (ImGui::BeginPopup("##songcamerapop")) {
                for (size_t ci = 0; ci < song->cameraVmds.size(); ++ci) {
                    const std::filesystem::path& c = song->cameraVmds[ci];
                    std::string label = PathToUtf8(c.stem());
                    if (ci == 0) label += std::string("  ·  ") + Tr("기본");
                    label += "##cam" + std::to_string(ci);
                    if (ImGui::Selectable(label.c_str(), c == chosen.cameraVmd)) {
                        if (ci == 0) settings_.songCameras.erase(song->id);
                        else settings_.songCameras[song->id] = PathToUtf8(c.filename());
                        settings_.Save(settingsPath_);
                    }
                }
                ImGui::EndPopup();
            }
            y += Dp(8.0f);
        }
        // M8a: a song folder that bundles a stage (an MV package): a small label + a choice, bundled by default.
        if (song && !song->bundledStageId.empty()) {
            const StageAsset* bundled = nullptr;
            for (const auto& sts : library_.stages)
                if (sts.id == song->bundledStageId) { bundled = &sts; break; }
            if (bundled) {
                y += Dp(26.0f);
                const auto sit = settings_.songStages.find(song->id);
                const bool explicitChoice = sit != settings_.songStages.end();
                const std::string chosenId = explicitChoice ? sit->second : bundled->id;
                auto stageName = [&](const std::string& id) -> std::string {
                    // "-" = no stage model = the studio floor (see App::ResolveSongStage).
                    if (id == "-") return Tr("스튜디오");
                    for (const auto& sts : library_.stages)
                        if (sts.id == id) return sts.displayName;
                    return id;
                };
                const std::string current = stageName(chosenId);
                const ImVec2 ca(pa.x + ip, y), cb(pb.x - ip, y + Dp(28.0f));
                bool hovered = false;
                if (CardItem("##songstage", ca, cb, &hovered, Tr("곡 전용 스테이지"))) ImGui::OpenPopup("##songstagepop");
                dl->AddRectFilled(ca, cb, hovered ? Mix(p.sunken, p.surface, 0.3f) : p.sunken, Dp(8.0f));
                Icon(dl, icon::Play, 14.0f, ImVec2(ca.x + Dp(14.0f), (ca.y + cb.y) * 0.5f), p.ink2);
                const char* stageLabel = Tr("곡 전용 스테이지");
                Text(dl, Font::Semibold, size::Caption, ImVec2(ca.x + Dp(28.0f), ca.y + Dp(7.0f)), p.ink2, stageLabel);
                const float stx = ca.x + Dp(32.0f) + TextSize(Font::Semibold, size::Caption, stageLabel).x;
                TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(stx, ca.y + Dp(7.0f)), cb.x - Dp(28.0f), p.ink, current.c_str());
                Icon(dl, icon::CaretDown, 12.0f, ImVec2(cb.x - Dp(14.0f), (ca.y + cb.y) * 0.5f), p.ink2);
                Tooltip(Tr("이 곡 폴더에 전용 스테이지가 들어 있습니다. 기본으로 재생돼요."));
                ImGui::SetNextWindowPos(ImVec2(ca.x, cb.y + Dp(4.0f)));
                ImGui::SetNextWindowSize(ImVec2(cb.x - ca.x, 0.0f));
                if (ImGui::BeginPopup("##songstagepop")) {
                    if (ImGui::Selectable((std::string(Tr("곡 전용: ")) + bundled->displayName).c_str(),
                                          !explicitChoice || sit->second == bundled->id)) {
                        settings_.songStages.erase(song->id);
                        settings_.Save(settingsPath_);
                    }
                    if (ImGui::Selectable(Tr("스튜디오 (스테이지 없음)"), explicitChoice && sit->second == "-")) {
                        settings_.songStages[song->id] = "-";
                        settings_.Save(settingsPath_);
                    }
                    // Entry 3: the stage card the user picked in the stage list. Without a card there is nothing
                    // to pick (entry 2 already is the studio floor), so the entry is hidden. The studio floor is
                    // stored as "-", never erased: an erased choice falls back to the bundled stage.
                    if (st) {
                        if (ImGui::Selectable((std::string(Tr("현재 선택: ")) + st->displayName).c_str(),
                                              explicitChoice && sit->second != "-" && sit->second != bundled->id)) {
                            settings_.songStages[song->id] = st->id;
                            settings_.Save(settingsPath_);
                        }
                    }
                    ImGui::EndPopup();
                }
                y += Dp(8.0f);
            }
        }
        // M8a: a song folder with several audio files of the same length (versions of one song): a choice like cameras.
        if (song && song->audioPaths.size() >= 2) {
            y += Dp(26.0f);
            const SongAsset chosenAudio = SongAsChosen(*song);
            const std::string current = PathToUtf8(chosenAudio.audioPath.stem());
            const ImVec2 ca(pa.x + ip, y), cb(pb.x - ip, y + Dp(28.0f));
            bool hovered = false;
            if (CardItem("##songaudio", ca, cb, &hovered, Tr("음원"))) ImGui::OpenPopup("##songaudiopop");
            dl->AddRectFilled(ca, cb, hovered ? Mix(p.sunken, p.surface, 0.3f) : p.sunken, Dp(8.0f));
            Icon(dl, icon::Music, 14.0f, ImVec2(ca.x + Dp(14.0f), (ca.y + cb.y) * 0.5f), p.ink2);
            const char* audioLabel = Tr("음원");
            Text(dl, Font::Semibold, size::Caption, ImVec2(ca.x + Dp(28.0f), ca.y + Dp(7.0f)), p.ink2, audioLabel);
            const float ax = ca.x + Dp(32.0f) + TextSize(Font::Semibold, size::Caption, audioLabel).x;
            TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(ax, ca.y + Dp(7.0f)), cb.x - Dp(28.0f), p.ink, current.c_str());
            Icon(dl, icon::CaretDown, 12.0f, ImVec2(cb.x - Dp(14.0f), (ca.y + cb.y) * 0.5f), p.ink2);
            Tooltip(Tr("이 곡 폴더에 길이가 같은 음원이 여러 개 있습니다(버전)."));
            ImGui::SetNextWindowPos(ImVec2(ca.x, cb.y + Dp(4.0f)));
            ImGui::SetNextWindowSize(ImVec2(cb.x - ca.x, 0.0f));
            if (ImGui::BeginPopup("##songaudiopop")) {
                for (size_t ai = 0; ai < song->audioPaths.size(); ++ai) {
                    const std::filesystem::path& a = song->audioPaths[ai];
                    std::string label = PathToUtf8(a.stem());
                    if (a == song->audioPath) label += std::string("  ·  ") + Tr("기본");
                    label += "##audio" + std::to_string(ai);
                    if (ImGui::Selectable(label.c_str(), a == chosenAudio.audioPath)) {
                        if (a == song->audioPath) settings_.songAudios.erase(song->id);
                        else settings_.songAudios[song->id] = PathToUtf8(a.filename());
                        settings_.Save(settingsPath_);
                    }
                }
                ImGui::EndPopup();
            }
            y += Dp(8.0f);
        }
        // M8b: a song folder with videos: one line saying what will play (background loop / overlay).
        if (song) {
            const std::vector<VideoLayerDesc> videos = SongVideosForDisplay(*song);
            if (!videos.empty()) {
                std::string line = std::string(Tr("영상")) + ": ";
                bool first = true;
                for (const VideoLayerDesc& v : videos) {
                    if (!first) line += "  ·  ";
                    first = false;
                    line += v.kind == VideoLayerKind::Background ? Tr("배경") : Tr("오버레이");
                    line += " ";
                    line += PathToUtf8(v.path.filename());
                }
                y += Dp(26.0f);
                TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(pa.x + ip, y), pb.x - ip, p.ink2, line.c_str());
                y += Dp(8.0f);
            }
        }
        y += Dp(34.0f);
        dl->AddLine(ImVec2(pa.x + ip, y), ImVec2(pb.x - ip, y), p.line);
        y += Dp(16.0f);

        // settings column (scrolls when the detailed settings are open)
        const float playH = Dp(52.0f);
        const float studioH = Dp(40.0f + 10.0f);  // the studio row under play / video
        const float bottomBlock = playH + studioH + Dp(20.0f) + (ch && song ? 0.0f : Dp(26.0f));
        ImGui::SetCursorScreenPos(ImVec2(pa.x + ip, y));
        ImGui::BeginChild("##settings", ImVec2(innerW + Dp(8.0f), pb.y - y - bottomBlock - Dp(8.0f)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground);
        ImGui::PushItemWidth(innerW);
        {
            ImGuiWindow* win = ImGui::GetCurrentWindow();
            win->DC.CursorPos.x = win->Pos.x;
            const float colW = innerW;
            const float chipW = (colW / Dpi() - 8.0f) * 0.5f;
            ImGui::BeginGroup();
            ImGui::PushClipRect(win->Pos, ImVec2(win->Pos.x + colW + Dp(4.0f), win->Pos.y + win->Size.y), true);
            {
                const char* tabLabels[] = {Tr("화면"), Tr("셰이더"), Tr("세부")};
                Segmented("##lobbytab", tabLabels, 3, &lobbyTab_, colW / Dpi(), 36.0f);
                Gap(14.0f);
            }
            if (lobbyTab_ == 1) {
            // shader pack of the selected character (saved per character; play, stills and videos use it)
            SectionLabel(Tr("표면 셰이더"));
            if (ch) {
                ShaderChoice choice = settings_.CharacterShader(ch->id);
                bool shaderChanged = DrawShaderSelector("##lobbyshader", choice, colW);
                const ShaderPack* pack = choice.pack.empty() ? nullptr : ShaderPacks().Find(choice.pack);
                if (pack && PackUsable(pack) && !pack->params.empty()) {
                    Gap(4.0f);
                    ImGuiWindow* w = ImGui::GetCurrentWindow();
                    const ImVec2 da = w->DC.CursorPos;
                    bool hovered = false;
                    if (CardItem("##shaderparams", da, ImVec2(da.x + colW, da.y + Dp(30.0f)), &hovered))
                        shaderParamsOpen_ = !shaderParamsOpen_;
                    const std::string label = std::string(Tr("팩 설정")) + (choice.params.empty() ? "" : Tr("  ·  변경됨"));
                    Text(w->DrawList, Font::Semibold, size::Small, ImVec2(da.x, da.y + Dp(6.0f)), hovered ? p.ink : p.ink2,
                         label.c_str());
                    Icon(w->DrawList, shaderParamsOpen_ ? icon::CaretDown : icon::CaretRight, 14.0f,
                         ImVec2(da.x + colW - Dp(10.0f), da.y + Dp(15.0f)), p.ink2);
                    if (shaderParamsOpen_) shaderChanged |= DrawShaderPackParams(choice);
                }
                if (pack && PackUsable(pack)) {
                    // per-material classes: folded; opening it reads the model (no textures) in the background
                    Gap(4.0f);
                    ImGuiWindow* w = ImGui::GetCurrentWindow();
                    const ImVec2 da = w->DC.CursorPos;
                    bool hovered = false;
                    if (CardItem("##shadermats", da, ImVec2(da.x + colW, da.y + Dp(30.0f)), &hovered))
                        lobbyMaterialsOpen_ = !lobbyMaterialsOpen_;
                    const int n = MaterialOverrideCount(choice);
                    const std::string label = std::string(Tr("재질별 셰이딩")) +
                                              (n ? "  ·  " + std::to_string(n) + Tr("개 지정") : std::string());
                    Text(w->DrawList, Font::Semibold, size::Small, ImVec2(da.x, da.y + Dp(6.0f)), hovered ? p.ink : p.ink2,
                         label.c_str());
                    Icon(w->DrawList, lobbyMaterialsOpen_ ? icon::CaretDown : icon::CaretRight, 14.0f,
                         ImVec2(da.x + colW - Dp(10.0f), da.y + Dp(15.0f)), p.ink2);
                    if (lobbyMaterialsOpen_) {
                        if (lobbyMatId_ != ch->id) {
                            lobbyMatId_ = ch->id;
                            lobbyMatPmx_.reset();
                            lobbyMatFuture_ = std::async(std::launch::async, LoadCharacterModelOnly, ch->modelPath);
                        }
                        if (lobbyMatFuture_.valid() &&
                            lobbyMatFuture_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                            lobbyMatPmx_ = lobbyMatFuture_.get();
                        if (lobbyMatPmx_) {
                            shaderChanged |= DrawMaterialShaderList("##lobbymats", choice, *lobbyMatPmx_, colW, Dp(300.0f));
                        } else if (lobbyMatFuture_.valid()) {
                            Skeleton(w->DrawList, w->DC.CursorPos, ImVec2(w->DC.CursorPos.x + colW, w->DC.CursorPos.y + Dp(28.0f)), Dp(8.0f));
                            ImGui::Dummy(ImVec2(colW, Dp(32.0f)));
                        } else {
                            PushFont(Font::Regular, size::Caption);
                            ImGui::TextDisabled("%s", Tr("모델을 읽지 못했어요"));
                            PopFont();
                        }
                    }
                }
                if (pack) {
                    PushFont(Font::Regular, size::Caption);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(P().ink3));
                    ImGui::TextWrapped("%s", pack->hasPtSurface ? Tr("래스터 · 레이 트레이싱 · 패스 트레이싱 · 오프라인 GI에 모두 적용") : Tr("래스터 · 레이 트레이싱에 적용 (이 팩은 패스 트레이싱 · 오프라인 GI용 셰이더가 없어 기본 셰이딩)"));
                    ImGui::PopStyleColor();
                    PopFont();
                }
                if (shaderChanged) {
                    settings_.SetCharacterShader(ch->id, choice);
                    settings_.Save(settingsPath_);
                }

                // P5: PBR material source (Default / Ray-MMD) of the selected character. Saved here; applied at the
                // next play / studio load (the lobby holds no scene).
                MaterialChoice lobbyMaterial = settings_.CharacterMaterial(ch->id);
                if (HasMaterialOptions(ch->id, ch->modelPath, (int)ch->materialCount, lobbyMaterial)) {
                    Gap(14.0f);
                    SectionLabel(Tr("재질 데이터"));
                    if (options_.materialSourceSet) {
                        PushFont(Font::Regular, size::Caption);
                        ImGui::TextDisabled("%s", Tr("--material-source 가 이번 실행 동안 우선합니다"));
                        PopFont();
                    }
                    if (DrawMaterialSelector("##lobbyMat", lobbyMaterial, ch->id, ch->modelPath, (int)ch->materialCount, colW)) {
                        settings_.SetCharacterMaterial(ch->id, lobbyMaterial);
                        settings_.Save(settingsPath_);
                    }
                }

                // P5: PBR material source (Default / Ray-MMD) of the selected stage. A stage's key is its library id.
                // Imported stages (glTF/GLB/FBX) show "기본 / PBR".
                if (st && !st->parts.empty()) {
                    MaterialChoice lobbyStageMaterial = settings_.CharacterMaterial(st->id);
                    const int stageMaterialCount = ModelMaterialCount(st->id, st->parts[0]);
                    if (HasMaterialOptions(st->id, st->parts[0], stageMaterialCount, lobbyStageMaterial)) {
                        Gap(14.0f);
                        SectionLabel(Tr("스테이지 재질 데이터"));
                        if (options_.materialSourceSet) {
                            PushFont(Font::Regular, size::Caption);
                            ImGui::TextDisabled("%s", Tr("--material-source 가 이번 실행 동안 우선합니다"));
                            PopFont();
                        }
                        if (DrawMaterialSelector("##lobbyStageMat", lobbyStageMaterial, st->id, st->parts[0],
                                                 stageMaterialCount, colW)) {
                            settings_.SetCharacterMaterial(st->id, lobbyStageMaterial);
                            settings_.Save(settingsPath_);
                        }
                    }
                }
                // S1b: an MMDX stage's variants (the per-asset render option deck). Saved per stage as
                // "stageVariant=<variant id>|<stage id>"; --stage-variant wins for one run.
                if (st && !st->manifestPath.empty()) {
                    if (lobbyStageManifestId_ != st->id) {
                        lobbyStageManifestId_ = st->id;
                        lobbyStageManifest_.reset();
                        auto manifest = std::make_shared<StageManifest>();
                        std::string err;
                        if (LoadStageManifest(st->manifestPath, *manifest, err)) lobbyStageManifest_ = manifest;
                        else LOG_WARN("lobby: MMDX stage manifest failed: %s: %s",
                                      PathToUtf8(st->manifestPath).c_str(), err.c_str());
                    }
                    const StageManifest* manifest = lobbyStageManifest_.get();
                    if (manifest && manifest->variants.size() >= 2) {
                        Gap(14.0f);
                        SectionLabel(Tr("스테이지 배리언트"));
                        std::string current = settings_.StageVariant(st->id);
                        if (current.empty()) current = manifest->DefaultVariant() ? manifest->DefaultVariant()->id : "";
                        int selected = -1;
                        for (size_t i = 0; i < manifest->variants.size(); ++i)
                            if (manifest->variants[i].id == current) selected = (int)i;
                        if (selected < 0) selected = 0;
                        std::string currentLabel = manifest->variants[(size_t)selected].label.Get(StageLanguage());
                        if (currentLabel.empty()) currentLabel = manifest->variants[(size_t)selected].id;
                        if (ImGui::BeginCombo("##stagevariant", currentLabel.c_str())) {
                            for (size_t i = 0; i < manifest->variants.size(); ++i) {
                                const StageVariant& v = manifest->variants[i];
                                std::string label = v.label.Get(StageLanguage());
                                if (label.empty()) label = v.id;
                                if (ImGui::Selectable(label.c_str(), (int)i == selected)) {
                                    settings_.SetStageVariant(st->id, v.id);
                                    settings_.Save(settingsPath_);
                                }
                            }
                            ImGui::EndCombo();
                        }
                        PushFont(Font::Regular, size::Caption);
                        ImGui::TextDisabled("%s", options_.stageVariant.empty()
                                                      ? Tr("플레이 · 스튜디오에 적용됩니다")
                                                      : Tr("--stage-variant 가 이번 실행 동안 우선합니다"));
                        PopFont();
                    }
                }

                // M6b: the character's MME object effect choice (없음 / 모델 동봉 효과 / 파일 선택…), saved as
                // characterMme=. Applied at the next play / studio load.
                {
                    Gap(14.0f);
                    SectionLabel(Tr("MME"));
                    MmeChoice lobbyMme = settings_.CharacterMme(ch->id);
                    SuggestMme(ch->id, ch->modelPath);   // one-time "this model ships MME materials" toast
                    if (DrawMmeRow("##lobbyMme", lobbyMme, ch->id, ch->modelPath, colW)) {
                        settings_.SetCharacterMme(ch->id, lobbyMme);
                        settings_.Save(settingsPath_);
                    }
                }
            }
            {
                Gap(4.0f);
                ImGuiWindow* w = ImGui::GetCurrentWindow();
                const ImVec2 da = w->DC.CursorPos;
                bool hovered = false;
                if (CardItem("##effectstack", da, ImVec2(da.x + colW, da.y + Dp(30.0f)), &hovered))
                    effectStackOpen_ = !effectStackOpen_;
                const std::string label = std::string(Tr("화면 효과")) +
                    (settings_.effectStack.empty() ? "" : std::string("  ·  ") + std::to_string(settings_.effectStack.size()) + Tr("개"));
                Text(w->DrawList, Font::Semibold, size::Small, ImVec2(da.x, da.y + Dp(6.0f)), hovered ? p.ink : p.ink2,
                     label.c_str());
                Icon(w->DrawList, effectStackOpen_ ? icon::CaretDown : icon::CaretRight, 14.0f,
                     ImVec2(da.x + colW - Dp(10.0f), da.y + Dp(15.0f)), p.ink2);
                if (effectStackOpen_) {
                    if (DrawEffectStackEditor(settings_.effectStack, false)) {
                        settings_.Save(settingsPath_);
                        ApplyRenderSettings();
                    }
                    Gap(10.0f);
                    if (DrawMmePostStackEditor(settings_.mmeEffects)) {
                        settings_.Save(settingsPath_);
                        ApplyRenderSettings();
                    }
                }
            }
            }
            if (lobbyTab_ == 0) {
            SectionLabel(Tr("그래픽 품질"));
            const char* q[] = {Tr("낮음"), Tr("보통"), Tr("높음"), Tr("최고")};
            int preset = settings_.graphicsPreset;
            if (Segmented("##quality", q, 4, &preset, colW / Dpi(), 36.0f)) {
                ApplyGraphicsPreset(preset);
                ApplyRenderSettings();
                settings_.Save(settingsPath_);
            }
            Gap(18.0f);
            SectionLabel(Tr("렌더링"));
            const char* paths[] = {Tr("래스터"), Tr("레이 트레이싱"), Tr("패스 트레이싱")};
            int path = settings_.renderPath;
            if (Segmented("##renderpath", paths, 3, &path, colW / Dpi(), 36.0f)) {
                if (path != 0 && !renderer_.RayTracingSupported()) path = 0;
                settings_.renderPath = path;
                ApplyRenderSettings();
                settings_.Save(settingsPath_);
            }
            if (!renderer_.RayTracingSupported()) {
                PushFont(Font::Regular, size::Caption);
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(P().ink3));
                ImGui::TextUnformatted(Tr("이 GPU는 DXR 1.1 레이 트레이싱을 지원하지 않습니다"));
                ImGui::PopStyleColor();
                PopFont();
            }
            Gap(14.0f);
            SectionLabel(Tr("업스케일러"));
            const char* ups[] = {Tr("끔"), "DLSS", "FSR", "XeSS"};
            int up = settings_.upscaler;
            if (Segmented("##upscaler", ups, 4, &up, colW / Dpi(), 36.0f)) {
                if (up != 0 && !renderer_.UpscalerAvailable((UpscalerKind)up)) up = 0;
                settings_.upscaler = up;
                ApplyRenderSettings();
                settings_.Save(settingsPath_);
            }
            {
                std::string unavail;
                for (int k = 1; k <= 3; ++k) {
                    if (!renderer_.UpscalerAvailable((UpscalerKind)k)) {
                        if (!unavail.empty()) unavail += ", ";
                        unavail += ups[k];
                    }
                }
                if (!unavail.empty()) {
                    const std::string cap = Tr("사용할 수 없음: ") + unavail;
                    PushFont(Font::Regular, size::Caption);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(P().ink3));
                    ImGui::TextUnformatted(cap.c_str());
                    ImGui::PopStyleColor();
                    PopFont();
                }
                // Offer the runtime DLL when the upscaler's GPU is present but its file (an optional
                // component, Components.h) is not: the missing DLL is the only reason it is unavailable.
                for (int k = 1; k <= 3; ++k)
                    if (!renderer_.UpscalerAvailable((UpscalerKind)k)) DrawUpscalerComponentRow((UpscalerKind)k, colW);
            }
            if (settings_.upscaler != 0) {
                Gap(10.0f);
                const char* qs[] = {Tr("네이티브"), Tr("품질"), Tr("균형"), Tr("성능"), Tr("울트라")};
                int q = settings_.upscalerQuality;
                if (Segmented("##upq", qs, 5, &q, colW / Dpi(), 34.0f)) {
                    settings_.upscalerQuality = q;
                    ApplyRenderSettings();
                    settings_.Save(settingsPath_);
                }
                if (settings_.upscaler == (int)UpscalerKind::DLSS) {
                    Gap(10.0f);
                    SectionLabel(Tr("DLSS 모델"));
                    const char* dm[] = {Tr("자동"), "CNN", Tr("트랜스포머"), Tr("트랜스포머 2세대")};
                    int model = settings_.dlssModel;
                    if (Segmented("##dlssmodel", dm, 4, &model, colW / Dpi(), 34.0f)) {
                        settings_.dlssModel = std::clamp(model, 0, 3);
                        ApplyRenderSettings();
                        settings_.Save(settingsPath_);
                    }
                    Gap(6.0f);
                    const bool rrOk = renderer_.RayReconstructionAvailable();
                    const bool tracedPath = settings_.renderPath == 1 || settings_.renderPath == 2;
                    const bool rrDisabled = !rrOk || !tracedPath;
                    if (rrDisabled) ImGui::BeginDisabled();
                    if (Switch("##dlssrr", Tr("레이 재구성"), &settings_.dlssRayReconstruction)) {
                        ApplyRenderSettings();
                        settings_.Save(settingsPath_);
                    }
                    if (rrDisabled) ImGui::EndDisabled();
                    if (rrDisabled) {   // the reason, like the unavailable-upscaler caption above
                        PushFont(Font::Regular, size::Caption);
                        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(P().ink3));
                        ImGui::TextUnformatted(!rrOk ? Tr("nvngx_dlssd.dll이 없거나 이 GPU가 DLSS 레이 재구성을 지원하지 않습니다")
                                                     : Tr("DLSS 레이 재구성은 레이 트레이싱 또는 패스 트레이싱에서만 사용할 수 있습니다"));
                        ImGui::PopStyleColor();
                        PopFont();
                    }
                }
            }
            Gap(14.0f);
            SectionLabel(Tr("프레임 생성"));
            {
                const bool fgOk = renderer_.FrameGenAvailable();
                const int fgMax = std::max(2, renderer_.FrameGenMaxMultiplier());
                const char* fgLabels[] = {Tr("끔"), "2x", "3x", "4x"};
                // 3x / 4x need the GPU's multi-frame support (RTX 50).
                bool fgDisabled[4] = {false, !fgOk, !fgOk || fgMax < 3, !fgOk || fgMax < 4};
                const char* fgTips[4] = {nullptr, nullptr, nullptr, nullptr};
                const char* cap = fgOk ? Tr("이 GPU는 프레임 생성을 2x까지만 지원합니다") : Tr(renderer_.FrameGenReason());
                if (fgOk && fgMax < 3) fgTips[2] = cap;
                if (fgOk && fgMax < 4) fgTips[3] = cap;
                if (!fgOk) fgTips[1] = cap;
                int fg = settings_.dlssFrameGen >= 2 && fgOk ? std::clamp(settings_.dlssFrameGen - 1, 1, fgMax - 1) : 0;
                if (Segmented("##framegen", fgLabels, 4, &fg, colW / Dpi(), 36.0f, nullptr, fgDisabled, fgTips)) {
                    settings_.dlssFrameGen = fg == 0 ? 0 : fg + 1;
                    ApplyRenderSettings();
                    settings_.Save(settingsPath_);
                }
                if (!fgOk) {
                    PushFont(Font::Regular, size::Caption);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(P().ink3));
                    ImGui::TextUnformatted(cap);
                    ImGui::PopStyleColor();
                    PopFont();
                }
            }
            Gap(18.0f);
            SectionLabel(Tr("조명"));
            const char* lightIcons[] = {icon::Sun, icon::CircleHalf, icon::Sparkle, icon::Moon, icon::Lightbulb};
            // S1b: "스테이지 조명" only shows for a selected MMDX stage (its rig is what the entry renders).
            const bool stageRig = st && !st->manifestPath.empty();
            const int lightCount = stageRig ? kLightingChoiceCount : kLightingPresetCount;
            const int shownLighting = std::clamp(settings_.lighting, 0, lightCount - 1);
            for (int i = 0; i < lightCount; ++i) {
                if (i % 2) ImGui::SameLine(0, Dp(8.0f));
                ImGui::PushID(i);
                if (Chip("##light", LightingPresetName((LightingPreset)i), lightIcons[i], shownLighting == i, chipW)) {
                    settings_.lighting = i;
                    settings_.Save(settingsPath_);
                }
                ImGui::PopID();
            }
            }
            if (lobbyTab_ == 2) {
                bool changed = false;
                changed |= Switch("##shadows", Tr("그림자"), &settings_.shadows);
                changed |= Switch("##ssao", Tr("앰비언트 오클루전"), &settings_.ssao);
                changed |= Switch("##ssr", Tr("화면 공간 반사"), &settings_.ssr);
                // 블룸 / 오토루미너스 are drawn by the shared effect block below (DrawScreenEffectControls).
                changed |= Switch("##taa", "TAA", &settings_.taa, Tr("시간 누적 안티에일리어싱"));
                changed |= Switch("##edges", Tr("외곽선"), &settings_.drawEdges);
                changed |= Switch("##motionlight", Tr("모션 조명·그림자"), &settings_.motionLighting,
                                  Tr("카메라 VMD의 조명과 셀프 섀도 키를 따릅니다"));
                changed |= Switch("##vsync", Tr("수직 동기화"), &settings_.vsync);
                Gap(6.0f);
                SectionLabel("MSAA");
                const char* m[] = {Tr("끔"), "2x", "4x", "8x"};
                int mi = settings_.msaa == 1 ? 0 : settings_.msaa == 2 ? 1 : settings_.msaa == 4 ? 2 : 3;
                if (Segmented("##msaa", m, 4, &mi, colW / Dpi(), 34.0f)) {
                    settings_.msaa = mi == 0 ? 1 : mi == 1 ? 2 : mi == 2 ? 4 : 8;
                    changed = true;
                }
                if (settings_.renderPath == 1 && settings_.rtgi == 0) {   // the traced GI carries its own occlusion
                    Gap(14.0f);
                    SectionLabel(Tr("RTAO 광선 수"));
                    const char* rays[] = {"4", "8", "16"};
                    int ri = settings_.rtaoRays == 4 ? 0 : settings_.rtaoRays == 8 ? 1 : 2;
                    if (Segmented("##rtaorays", rays, 3, &ri, colW / Dpi(), 34.0f)) {
                        settings_.rtaoRays = ri == 0 ? 4 : ri == 1 ? 8 : 16;
                        ApplyRenderSettings();
                        settings_.Save(settingsPath_);
                    }
                }
                if (settings_.renderPath == 2) {
                    Gap(14.0f);
                    SectionLabel(Tr("패스 트레이싱 샘플"));
                    const char* s[] = {"1", "2", "4"};
                    int si = settings_.ptSamples == 1 ? 0 : settings_.ptSamples == 2 ? 1 : 2;
                    if (Segmented("##ptsamples", s, 3, &si, colW / Dpi(), 34.0f)) {
                        settings_.ptSamples = si == 0 ? 1 : si == 1 ? 2 : 4;
                        ApplyRenderSettings();
                        settings_.Save(settingsPath_);
                    }
                    SectionLabel(Tr("반사 횟수"));
                    const char* bn[] = {"2", "3", "4", "6"};
                    int bi = settings_.ptBounces == 2 ? 0 : settings_.ptBounces == 3 ? 1 : settings_.ptBounces == 4 ? 2 : 3;
                    if (Segmented("##ptbounces", bn, 4, &bi, colW / Dpi(), 34.0f)) {
                        settings_.ptBounces = bi == 0 ? 2 : bi == 1 ? 3 : bi == 2 ? 4 : 6;
                        ApplyRenderSettings();
                        settings_.Save(settingsPath_);
                    }
                }
                Gap(14.0f);
                changed |= SliderRow("##scale", Tr("렌더 스케일"), &settings_.renderScale, 0.5f, 2.0f, "%.2fx");
                Gap(10.0f);
                changed |= SliderRow("##exposure", Tr("노출"), &settings_.exposure, 0.5f, 2.0f, "%.2f");
                Gap(10.0f);
                if (Switch("##physics", Tr("물리 연산"), &settings_.physics, Tr("머리카락과 옷의 흔들림"))) settings_.Save(settingsPath_);
                if (Switch("##mcp", Tr("MCP 제어"), &settings_.mcpEnabled,
                           Tr("AI 에이전트/외부 도구가 MMDX12를 제어할 수 있도록 MCP 파이프를 엽니다."))) {
                    settings_.Save(settingsPath_);
                    if (settings_.mcpEnabled) StartMcpServer();
                    else ShutdownMcp();
                }
                Gap(14.0f);
                // The effect block is shared with the play panel's 효과 tab (App::DrawScreenEffectControls): it
                // draws, applies and saves, and leaves the named presets like the toggles below.
                DrawScreenEffectControls(colW);
                if (changed) {
                    // touching an effect toggle leaves the named presets
                    settings_.graphicsPreset = 4;
                    ApplyRenderSettings();
                    settings_.Save(settingsPath_);
                }
                // Japanese / Chinese UI without the bundled Noto CJK fonts: offer them here.
                DrawFontComponentRow(colW);
            }
            ImGui::PopClipRect();
            ImGui::EndGroup();
        }
        ImGui::PopItemWidth();
        ImGui::EndChild();

        // play
        const bool canPlay = ch && song;
        float by = pb.y - ip - studioH - playH;
        if (!canPlay) {
            const char* hint = !ch ? Tr("캐릭터와 곡을 고르면 시작할 수 있어요") : Tr("곡을 고르면 시작할 수 있어요");
            const ImVec2 hs = TextSize(Font::Regular, size::Caption, hint);
            Text(dl, Font::Regular, size::Caption, ImVec2(pa.x + ip + (innerW - hs.x) * 0.5f, by - Dp(24.0f)), p.ink3, hint);
        }
        ImGui::SetCursorScreenPos(ImVec2(pa.x + ip, by));
        ImGui::BeginDisabled(!canPlay);
        const float videoW = 138.0f;  // dp
        if (Button("##play", Tr("플레이"), icon::Play, ButtonKind::Primary, ImVec2(innerW / Dpi() - videoW - 10.0f, 52.0f))) {
            settings_.Save(settingsPath_);
            StartLobbyLoad(LoadTarget::Play);
        }
        ImGui::SameLine(0.0f, Dp(10.0f));
        if (Button("##video", Tr("영상 렌더"), icon::FilmStrip, ButtonKind::Secondary, ImVec2(videoW, 52.0f))) {
            settings_.Save(settingsPath_);
            videoDialogOpen_ = true;
            ResetVideoRange();
        }
        ImGui::EndDisabled();
        // Studio: the selected scene as a starting point, or an empty project when no character is picked; the
        // menu next to it starts empty, opens a project file or a recent one.
        ImGui::SetCursorScreenPos(ImVec2(pa.x + ip, by + playH + Dp(10.0f)));
        const float menuW = 40.0f;  // dp
        const bool studioClicked = Button("##studio", ch ? Tr("스튜디오에서 편집") : Tr("새 스튜디오 프로젝트"),
                                          ch ? icon::Sliders : icon::FilePlus, ButtonKind::Ghost,
                                          ImVec2(innerW / Dpi() - menuW - 8.0f, 40.0f));
        Tooltip(ch ? Tr("고른 캐릭터·스테이지·곡으로 스튜디오를 엽니다") : Tr("아무것도 고르지 않은 빈 프로젝트로 시작합니다"));
        ImGui::SameLine(0.0f, Dp(8.0f));
        const ImVec2 menuAt = ImGui::GetCursorScreenPos();
        if (IconButton("##studiomenu", icon::DotsThree, Tr("스튜디오: 새 프로젝트, 열기, 최근 프로젝트"), false, menuW))
            ImGui::OpenPopup("##studioentry");
        if (studioClicked) {
            settings_.Save(settingsPath_);
            if (ch) StartStudioLoad(ch, st, song);
            else StartStudioEmpty();
        }
        ImGui::SetNextWindowPos(ImVec2(menuAt.x + Dp(menuW), menuAt.y - Dp(6.0f)), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        ImGui::SetNextWindowSize(ImVec2(Dp(300.0f), 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Dp(12.0f), Dp(12.0f)));
        if (ImGui::BeginPopup("##studioentry")) {
            std::filesystem::path open;
            bool empty = false;
            if (MenuItem("##entrynew", Tr("빈 프로젝트로 시작"), icon::FilePlus)) empty = true;
            if (MenuItem("##entryopen", Tr("프로젝트 열기…"), icon::FolderOpen)) {
                ImGui::CloseCurrentPopup();
                open = studio::OpenFileDialog(hwnd_, {{L"MMDX12 Studio", L"*.mmdxproj"}});
            }
            if (!settings_.recentProjects.empty()) {
                Gap(8.0f);
                SectionLabel(Tr("최근 프로젝트"));
                for (size_t i = 0; i < settings_.recentProjects.size(); ++i) {
                    const std::filesystem::path rp = Utf8ToPath(settings_.recentProjects[i]);
                    ImGui::PushID((int)i);
                    if (MenuItem("##recent", PathToUtf8(rp.stem()).c_str(), icon::FolderSimple)) open = rp;
                    Tooltip(settings_.recentProjects[i].c_str());
                    ImGui::PopID();
                }
            }
            if (empty || !open.empty()) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            if (empty) {
                settings_.Save(settingsPath_);
                StartStudioEmpty();
            } else if (!open.empty()) {
                std::error_code ec;
                if (std::filesystem::exists(open, ec)) {
                    StartStudioProjectLoad(open, false);
                } else {
                    settings_.RemoveRecentProject(PathToUtf8(open));
                    settings_.Save(settingsPath_);
                    toast_ = {Tr("프로젝트 파일이 없습니다"), PathToUtf8(open), {}, true, timeSeconds_ + 5.0};
                }
            }
        }
        ImGui::PopStyleVar();
    }

    // keyboard: Enter starts playback
    if (selCharacter_ >= 0 && selSong_ >= 0 && !videoDialogOpen_ && !formationModal_.open && !ImGui::GetIO().WantTextInput &&
        ImGui::IsKeyPressed(ImGuiKey_Enter, false))
        StartLobbyLoad(LoadTarget::Play);
    EndScreen();
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

void App::DrawLoading() {
    BeginScreen("##loading");
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const ImVec2 c = ImGui::GetMainViewport()->GetCenter();
    const float w = Dp(520.0f), prevH = w * 9.0f / 16.0f;
    const float h = prevH + Dp(150.0f);
    const ImVec2 a(c.x - w * 0.5f, c.y - h * 0.5f), b(c.x + w * 0.5f, c.y + h * 0.5f);
    Panel(dl, a, b, Dp(18.0f), 1.2f);

    const bool sceneLoad = loadTarget_ == LoadTarget::Play || loadTarget_ == LoadTarget::OfflineVideo ||
                           loadTarget_ == LoadTarget::Studio;
    // a studio project shows its own name over the plain studio backdrop, not the library selection
    const bool project = loadTarget_ == LoadTarget::Studio && !studioLoadTitle_.empty();
    const CharacterAsset* ch = selCharacter_ >= 0 && sceneLoad && !project ? &library_.characters[(size_t)selCharacter_] : nullptr;
    const StageAsset* st = selStage_ >= 0 && sceneLoad && !project ? &library_.stages[(size_t)selStage_] : nullptr;
    const SongAsset* song = selSong_ >= 0 && sceneLoad && !project ? &library_.songs[(size_t)selSong_] : nullptr;
    const float ip = Dp(14.0f);
    if (loadTarget_ == LoadTarget::RenderBench)
        DrawRenderBenchPreview(a.x + ip, a.y + ip, b.x - ip, a.y + ip + prevH - ip, Dp(12.0f));
    else
        DrawScenePreview(ch, st, a.x + ip, a.y + ip, b.x - ip, a.y + ip + prevH - ip, Dp(12.0f));

    float y = a.y + prevH + Dp(16.0f);
    const char* title = loadTarget_ == LoadTarget::Benchmark     ? Tr("벤치마크 준비 중")
                        : loadTarget_ == LoadTarget::RenderBench ? Tr("GI 렌더 벤치마크 준비 중")
                        : project                                ? studioLoadTitle_.c_str()
                                                                 : (song ? song->displayName.c_str() : Tr("불러오는 중"));
    TextEllipsis(dl, Font::Bold, size::Title + 2.0f, ImVec2(a.x + Dp(24.0f), y), b.x - Dp(24.0f), p.ink, title);
    y += Dp(34.0f);
    const bool failed = !loadError_.empty() && !loadFuture_.valid();
    if (failed) {
        ImVec2 bs;
        Badge(dl, ImVec2(a.x + Dp(24.0f), y), Tr("불러오지 못했습니다"), p.dangerSoft, p.danger, &bs);
        TextEllipsis(dl, Font::Regular, size::Small, ImVec2(a.x + Dp(24.0f), y + bs.y + Dp(8.0f)), b.x - Dp(24.0f), p.ink2,
                     loadError_.c_str());
        ImGui::SetCursorScreenPos(ImVec2(b.x - Dp(24.0f) - Dp(120.0f), b.y - Dp(24.0f) - Dp(40.0f)));
        if (Button("##back", Tr("돌아가기"), icon::ArrowLeft, ButtonKind::Secondary, ImVec2(120.0f, 40.0f)))
            screen_ = sceneLoad ? Screen::Select : Screen::BenchLobby;
    } else {
        const std::string status = loadProgress_.Status();
        TextEllipsis(dl, Font::Regular, size::Small, ImVec2(a.x + Dp(24.0f), y), b.x - Dp(24.0f), p.ink2,
                     status.empty() ? Tr("준비 중") : status.c_str());
        y += Dp(30.0f);
        ProgressBar(dl, ImVec2(a.x + Dp(24.0f), y), ImVec2(b.x - Dp(24.0f), y + Dp(6.0f)),
                    loadProgress_.fraction.load(std::memory_order_relaxed));
    }
    EndScreen();
}

} // namespace mmdx
