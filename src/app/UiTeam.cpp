// Team Render screens: the coordinator dialog (opened from the video render dialog) and the worker join dialog
// (lobby top bar). The work itself runs in TeamCoordinator.cpp / TeamWorker.cpp; these screens only read the status
// snapshots in app/TeamSession.h and call the App::Team* entry points. Copy rules: docs/dev/ui-copy.md.
#include "app/App.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "app/Icons.h"
#include "app/TeamSession.h"
#include "app/UiHelpers.h"
#include "app/UiKit.h"
#include "core/I18n.h"
#include "core/TextUtil.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <windows.h>
#include <shellapi.h>

namespace mmdx {

namespace {

using namespace ui;

// Wrapped paragraph at the cursor, `width` wide.
void Paragraph(const char* text, float width, ImU32 col, float sizePx = size::Small, Font font = Font::Regular) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    PushFont(font, sizePx);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::PushTextWrapPos(pos.x + width);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    PopFont();
}

// The host of a server URL ("https://host/path" -> "host"): the notice names where the data goes.
std::string ServerHost(const std::string& url) {
    size_t b = url.find("://");
    b = b == std::string::npos ? 0 : b + 3;
    const size_t e = url.find_first_of("/:", b);
    return url.substr(b, e == std::string::npos ? std::string::npos : e - b);
}

std::string Gigabytes(uint64_t bytes) {
    char buf[32];
    if (bytes >= (1ull << 30))
        std::snprintf(buf, sizeof(buf), "%.1f GB", (double)bytes / (double)(1ull << 30));
    else
        std::snprintf(buf, sizeof(buf), "%.0f MB", (double)bytes / (double)(1ull << 20));
    return buf;
}

// "XXXXXXXXXXXX" -> "XXXX-XXXX-XXXX" (a code stored with dashes is shown as is).
std::string FormatJoinCode(const std::string& code) {
    if (code.size() != 12) return code;
    return code.substr(0, 4) + "-" + code.substr(4, 4) + "-" + code.substr(8, 4);
}

// Centered dialog frame on a dimmed full-window host. Returns the panel's top-left / bottom-right.
void BeginDialogHost(const char* id, float wPx, float hPx, ImVec2& a, ImVec2& b) {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::SetNextWindowFocus();
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(16, 24, 32, 120));
    ImGui::Begin(id, nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    const ImVec2 ds = io.DisplaySize;
    const float w = std::min(ds.x - Dp(40.0f), Dp(wPx));
    const float h = std::min(ds.y - Dp(24.0f), Dp(hPx));
    a = ImVec2(std::floor((ds.x - w) * 0.5f), std::floor((ds.y - h) * 0.5f));
    b = ImVec2(a.x + w, a.y + h);
    Panel(ImGui::GetWindowDrawList(), a, b, Dp(20.0f));
}

// The data notice (shown once per notice version, before a PC sends or receives anything).
// Returns 1 when accepted, -1 when declined, 0 otherwise.
int DrawNotice(const char* idPrefix, ImVec2 a, ImVec2 b, const std::string& server) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const float pad = Dp(28.0f);
    const float x0 = a.x + pad, x1 = b.x - pad;
    Text(dl, Font::Bold, size::Heading, ImVec2(x0, a.y + Dp(22.0f)), p.ink, Tr("데이터 전송 안내"));

    char sendLine[512];
    std::snprintf(sendLine, sizeof(sendLine),
                  Tr("팀 렌더는 장면에 쓰인 파일(모델, 모션, 스테이지, 음악, 텍스처, 셰이더 팩)과 물리 계산 결과, 렌더 "
                     "설정을 팀 렌더 서버(%s)로 보냅니다."),
                  ServerHost(server).c_str());
    const char* lines[] = {
        sendLine,
        Tr("보낸 파일은 같은 팀 코드로 참여한 PC만 받을 수 있습니다."),
        Tr("서버에 이미 있는 파일은 다시 보내지 않습니다. 파일은 마지막으로 쓴 날부터 30일 뒤에 지웁니다."),
        Tr("워커로 참여하면 다른 PC가 보낸 파일을 받아 이 PC에서 렌더합니다."),
        Tr("모델, 모션, 음악을 다른 PC로 보내도 되는지는 각 파일의 이용 조건을 확인해야 합니다."),
    };
    float y = a.y + Dp(72.0f);
    const float bulletX = x0 + Dp(14.0f);
    for (const char* line : lines) {
        dl->AddCircleFilled(ImVec2(x0 + Dp(4.0f), y + Dp(9.5f)), Dp(2.0f), p.ink3);
        ImGui::SetCursorScreenPos(ImVec2(bulletX, y));
        Paragraph(line, x1 - bulletX, p.ink2, size::Body);
        y = ImGui::GetCursorScreenPos().y + Dp(10.0f);
    }

    const float by = b.y - pad - Dp(40.0f);
    const float acceptW = Dp(156.0f), cancelW = Dp(96.0f);
    ImGui::SetCursorScreenPos(ImVec2(x1 - acceptW - Dp(10.0f) - cancelW, by));
    const std::string cancelId = std::string(idPrefix) + "noticecancel";
    const std::string acceptId = std::string(idPrefix) + "noticeaccept";
    const bool cancel = Button(cancelId.c_str(), Tr("취소"), nullptr, ButtonKind::Secondary, ImVec2(96, 40));
    ImGui::SameLine(0.0f, Dp(10.0f));
    const bool accept = Button(acceptId.c_str(), Tr("동의하고 계속"), nullptr, ButtonKind::Primary, ImVec2(156, 40));
    if (accept) return 1;
    if (cancel || ImGui::IsKeyPressed(ImGuiKey_Escape)) return -1;
    return 0;
}

const char* PhaseLabel(TeamRenderPhase ph) {
    switch (ph) {
    case TeamRenderPhase::Preparing: return Tr("장면을 준비하고 있습니다");
    case TeamRenderPhase::Baking: return Tr("물리를 굽고 있습니다");
    case TeamRenderPhase::Hashing: return Tr("보낼 파일을 확인하고 있습니다");
    case TeamRenderPhase::Verifying: return Tr("이 PC에서 작업을 먼저 렌더해 보고 있습니다");
    case TeamRenderPhase::Uploading: return Tr("파일을 올리고 있습니다");
    case TeamRenderPhase::Rendering: return Tr("구간을 렌더하고 있습니다");
    case TeamRenderPhase::Merging: return Tr("영상을 합치고 있습니다");
    default: return "";
    }
}

bool PhaseRunning(TeamRenderPhase ph) {
    return ph != TeamRenderPhase::Idle && ph != TeamRenderPhase::Done && ph != TeamRenderPhase::Failed &&
           ph != TeamRenderPhase::Cancelled;
}

// One worker row: tower icon, name, GPU, state on the right. Returns the row height.
float WorkerRow(ImDrawList* dl, float x0, float x1, float y, const TeamWorkerInfo& wk, const char* stateOverride) {
    const Palette& p = P();
    const bool dim = !wk.online || !wk.compatible;
    const ImU32 ink = dim ? p.ink3 : p.ink;
    Icon(dl, icon::DesktopTower, 18.0f, ImVec2(x0 + Dp(10.0f), y + Dp(18.0f)), dim ? p.ink3 : p.ink2);
    const char* state = stateOverride       ? stateOverride
                        : !wk.compatible ? Tr("버전이 다릅니다")
                        : !wk.online     ? Tr("꺼짐")
                        : wk.busy        ? Tr("렌더 중")
                                         : Tr("대기");
    const ImU32 stateCol = !wk.compatible ? p.warn : (wk.online && wk.busy) ? p.accentInk : p.ink3;
    const ImVec2 ss = TextSize(Font::Regular, size::Small, state);
    Text(dl, Font::Regular, size::Small, ImVec2(x1 - ss.x, y + Dp(10.0f)), stateCol, state);
    const float textMax = x1 - ss.x - Dp(16.0f);
    TextEllipsis(dl, Font::Semibold, size::Body, ImVec2(x0 + Dp(30.0f), y + Dp(2.0f)), textMax, ink, wk.name.c_str());
    TextEllipsis(dl, Font::Regular, size::Caption, ImVec2(x0 + Dp(30.0f), y + Dp(21.0f)), textMax, p.ink3,
                 wk.gpu.c_str());
    return Dp(42.0f);
}

}  // namespace

void App::OpenTeamDialog(double startSeconds, double endSeconds) {
    teamRange_[0] = startSeconds;
    teamRange_[1] = endSeconds;
    teamDialogOpen_ = true;
    if (TeamNoticeAccepted()) TeamEnsureTeam();
}

void App::DrawTeamDialogs() {
    if (teamDialogOpen_) DrawTeamDialog();
    if (teamJoinDialogOpen_ && !teamDialogOpen_) DrawTeamJoinDialog();
}

void App::DrawTeamDialog() {
    ImVec2 a, b;
    BeginDialogHost("##teamdialog", 520.0f, 640.0f, a, b);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const TeamConfig& tc = TeamSettings();

    if (!TeamNoticeAccepted()) {
        const int r = DrawNotice("##team", a, b, tc.server);
        ImGui::End();
        if (r > 0) {
            TeamAcceptNotice();
            TeamEnsureTeam();
        } else if (r < 0) {
            teamDialogOpen_ = false;
        }
        return;
    }

    const TeamRenderStatus& st = TeamRenderState();
    const float pad = Dp(28.0f);
    const float x0 = a.x + pad, x1 = b.x - pad;
    const float footerY = b.y - pad - Dp(40.0f);
    Text(dl, Font::Bold, size::Heading, ImVec2(x0, a.y + Dp(22.0f)), p.ink, Tr("팀 렌더"));
    {
        char sub[96];
        std::snprintf(sub, sizeof(sub), "%s – %s", MinSec(teamRange_[0]).c_str(), MinSec(teamRange_[1]).c_str());
        TextEllipsis(dl, Font::Regular, size::Small, ImVec2(x0, a.y + Dp(54.0f)), x1, p.ink2, sub);
    }

    float y = a.y + Dp(92.0f);
    bool close = false;

    if (st.phase == TeamRenderPhase::Idle) {
        // Team code: what other PCs type to join.
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        SectionLabel(Tr("팀 코드"));
        y = ImGui::GetCursorScreenPos().y + Dp(2.0f);
        if (tc.joinCode.empty()) {
            Skeleton(dl, ImVec2(x0, y + Dp(4.0f)), ImVec2(x0 + Dp(240.0f), y + Dp(34.0f)), Dp(8.0f));
        } else {
            const std::string code = FormatJoinCode(tc.joinCode);
            Text(dl, Font::Bold, 28.0f, ImVec2(x0, y), p.ink, code.c_str());
            const float codeW = TextSize(Font::Bold, 28.0f, code.c_str()).x;
            ImGui::SetCursorScreenPos(ImVec2(x0 + codeW + Dp(12.0f), y + Dp(1.0f)));
            if (IconButton("##teamcopy", icon::Copy, Tr("복사"))) ImGui::SetClipboardText(code.c_str());
            ImGui::SameLine(0.0f, Dp(4.0f));
            if (IconButton("##teamrotate", icon::Refresh, Tr("새 코드 만들기"))) TeamRotateCode();
        }
        y += Dp(52.0f);

        // Workers.
        int ready = 0;
        for (const TeamWorkerInfo& wk : st.workers) ready += wk.online && wk.compatible;
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        SectionLabel(Tr("워커"));
        y = ImGui::GetCursorScreenPos().y + Dp(2.0f);
        const float listBottom = footerY - Dp(64.0f);
        if (st.workers.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(x0, y + Dp(4.0f)));
            Paragraph(Tr("다른 PC에서 팀 코드로 참여하면 여기에 나타납니다."), x1 - x0, p.ink3);
        } else {
            for (const TeamWorkerInfo& wk : st.workers) {
                if (y + Dp(42.0f) > listBottom) break;
                y += WorkerRow(dl, x0, x1, y, wk, nullptr);
            }
        }

        ImGui::SetCursorScreenPos(ImVec2(x0, footerY - Dp(52.0f)));
        // Switch spans the content region: a child as wide as the panel keeps it inside (the host covers the window)
        ImGui::BeginChild("##teamherebox", ImVec2(x1 - x0, Dp(34.0f)), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        bool here = tc.renderHere;
        if (Switch("##teamhere", Tr("이 PC에서도 렌더"), &here)) TeamSetRenderHere(here);
        ImGui::EndChild();

        // The other role: join someone else's team as a worker instead of hosting this one.
        ImGui::SetCursorScreenPos(ImVec2(x0 - Dp(12.0f), footerY));
        if (Button("##teamtojoin", Tr("다른 팀에 참여"), icon::UsersThree, ButtonKind::Ghost, ImVec2(0.0f, 40.0f))) {
            teamDialogOpen_ = false;
            OpenTeamJoinDialog();
        }

        const bool canStart = !tc.joinCode.empty() && (ready > 0 || tc.renderHere);
        const float startW = Dp(156.0f), cancelW = Dp(96.0f);
        ImGui::SetCursorScreenPos(ImVec2(x1 - startW - Dp(10.0f) - cancelW, footerY));
        close = Button("##teamcancel", Tr("취소"), nullptr, ButtonKind::Secondary, ImVec2(96, 40));
        ImGui::SameLine(0.0f, Dp(10.0f));
        ImGui::BeginDisabled(!canStart);
        if (Button("##teamstart", Tr("팀 렌더 시작"), icon::UsersThree, ButtonKind::Primary, ImVec2(156, 40)))
            TeamStartRender(teamRange_[0], teamRange_[1]);
        ImGui::EndDisabled();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) close = true;
    } else if (PhaseRunning(st.phase)) {
        Text(dl, Font::Semibold, size::Title, ImVec2(x0, y), p.ink, PhaseLabel(st.phase));
        y += Dp(32.0f);
        float frac = std::clamp(st.progress, 0.0f, 1.0f);
        std::string right;
        if (st.phase == TeamRenderPhase::Uploading || st.phase == TeamRenderPhase::Hashing) {
            if (st.bytesTotal > 0) {
                frac = (float)((double)st.bytesDone / (double)st.bytesTotal);
                right = Gigabytes(st.bytesDone) + " / " + Gigabytes(st.bytesTotal);
            }
        } else if (st.phase == TeamRenderPhase::Rendering && !st.segments.empty()) {
            int frames = 0;
            double done = 0.0;
            for (const TeamSegmentStatus& s : st.segments) {
                const int n = std::max(0, s.end - s.start);
                frames += n;
                done += n * (s.state == "done" ? 1.0 : std::clamp((double)s.progress, 0.0, 1.0));
            }
            frac = frames > 0 ? (float)(done / frames) : 0.0f;
        }
        if (right.empty()) {
            char pct[16];
            std::snprintf(pct, sizeof(pct), "%d%%", (int)std::floor(frac * 100.0f));
            right = pct;
        }
        const ImVec2 rs = TextSize(Font::Regular, size::Small, right.c_str());
        Text(dl, Font::Regular, size::Small, ImVec2(x1 - rs.x, y - Dp(3.0f)), p.ink2, right.c_str());
        ProgressBar(dl, ImVec2(x0, y + Dp(4.0f)), ImVec2(x1 - rs.x - Dp(12.0f), y + Dp(10.0f)), frac);
        y += Dp(30.0f);

        if (st.phase == TeamRenderPhase::Rendering && !st.segments.empty()) {
            // Segment strip: one block per segment, width by frames; filled by its progress.
            int total = 0;
            for (const TeamSegmentStatus& s : st.segments) total += std::max(1, s.end - s.start);
            float sx = x0;
            const float gap = Dp(3.0f), sh = Dp(14.0f);
            const float avail = (x1 - x0) - gap * (float)(st.segments.size() - 1);
            for (const TeamSegmentStatus& s : st.segments) {
                const float sw = avail * (float)std::max(1, s.end - s.start) / (float)total;
                const ImVec2 sa(sx, y), sb(sx + sw, y + sh);
                const bool failed = s.state == "failed";
                dl->AddRectFilled(sa, sb, failed ? p.dangerSoft : p.sunken, Dp(4.0f));
                const float f = s.state == "done" ? 1.0f : std::clamp(s.progress, 0.0f, 1.0f);
                if (f > 0.0f && !failed)
                    dl->AddRectFilled(sa, ImVec2(sa.x + sw * f, sb.y), s.state == "done" ? p.accent : p.accentSoft,
                                      Dp(4.0f));
                sx += sw + gap;
            }
            y += sh + Dp(22.0f);

            ImGui::SetCursorScreenPos(ImVec2(x0, y));
            SectionLabel(Tr("워커"));
            y = ImGui::GetCursorScreenPos().y + Dp(2.0f);
            for (const TeamWorkerInfo& wk : st.workers) {
                if (y + Dp(42.0f) > footerY - Dp(16.0f)) break;
                // the segment this worker holds: its progress replaces the generic state
                char seg[48] = {};
                for (const TeamSegmentStatus& s : st.segments) {
                    if (s.workerName == wk.name && (s.state == "leased" || s.state == "downloading")) {
                        std::snprintf(seg, sizeof(seg), "%d%%", (int)std::floor(s.progress * 100.0f));
                        break;
                    }
                }
                y += WorkerRow(dl, x0, x1, y, wk, seg[0] ? seg : nullptr);
            }
        }

        const std::string elapsed = MinSec(st.elapsedSeconds);
        Text(dl, Font::Regular, size::Caption, ImVec2(x0, footerY + Dp(12.0f)), p.ink3, elapsed.c_str());
        ImGui::SetCursorScreenPos(ImVec2(x1 - Dp(120.0f), footerY));
        if (Button("##teamabort", Tr("렌더 취소"), nullptr, ButtonKind::Danger, ImVec2(120, 40))) TeamCancelRender();
    } else {
        // Done / Failed / Cancelled.
        const bool done = st.phase == TeamRenderPhase::Done;
        const bool failed = st.phase == TeamRenderPhase::Failed;
        Icon(dl, done ? icon::Check : failed ? icon::Warning : icon::Info, 22.0f, ImVec2(x0 + Dp(11.0f), y + Dp(12.0f)),
             done ? p.accent : failed ? p.danger : p.ink3);
        Text(dl, Font::Semibold, size::Title, ImVec2(x0 + Dp(32.0f), y), p.ink,
             done ? Tr("영상을 저장했습니다") : failed ? Tr("팀 렌더에 실패했습니다") : Tr("팀 렌더를 취소했습니다"));
        y += Dp(36.0f);
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        if (done) {
            const std::string path = PathToUtf8(st.output);
            TextEllipsis(dl, Font::Regular, size::Small, ImVec2(x0, y), x1, p.ink2, path.c_str());
        } else if (failed && !st.error.empty()) {
            Paragraph(st.error.c_str(), x1 - x0, p.ink2);
        }

        const float mainW = Dp(132.0f);
        if (done) {
            ImGui::SetCursorScreenPos(ImVec2(x1 - mainW - Dp(10.0f) - Dp(96.0f), footerY));
            close = Button("##teamclose", Tr("닫기"), nullptr, ButtonKind::Secondary, ImVec2(96, 40));
            ImGui::SameLine(0.0f, Dp(10.0f));
            if (Button("##teamreveal", Tr("폴더 열기"), icon::FolderOpen, ButtonKind::Primary, ImVec2(132, 40))) {
                const std::wstring arg = L"/select,\"" + st.output.wstring() + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            }
        } else {
            ImGui::SetCursorScreenPos(ImVec2(x1 - Dp(96.0f), footerY));
            close = Button("##teamclose", Tr("닫기"), nullptr, ButtonKind::Primary, ImVec2(96, 40));
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) close = true;
        if (close) TeamDismissRender();
    }
    ImGui::End();
    if (close) teamDialogOpen_ = false;
}

void App::OpenTeamJoinDialog() {
    teamJoinDialogOpen_ = true;
    if (teamCodeBuf_[0] == '\0') {
        const std::string code = FormatJoinCode(TeamSettings().workerJoinCode);
        std::snprintf(teamCodeBuf_, sizeof(teamCodeBuf_), "%s", code.c_str());
    }
}

// The lobby app bar's entry for joining someone else's team: a labelled button (an icon alone went unnoticed),
// bordered and "참여 중" while this PC is a worker.
const char* App::TeamJoinButtonLabel() const {
    return TeamWorkerState().phase != TeamWorkerPhase::Off ? Tr("팀 렌더 참여 중") : Tr("팀 렌더 참여");
}

float App::TeamJoinButtonWidth() const {
    return Dp(32.0f + 18.0f + 8.0f) + TextSize(Font::Semibold, size::Body, TeamJoinButtonLabel()).x;
}

void App::DrawTeamJoinButton(ImVec2 pos) {
    ImGui::SetCursorScreenPos(pos);
    const bool active = TeamWorkerState().phase != TeamWorkerPhase::Off;
    if (Button("##teamjoin", TeamJoinButtonLabel(), icon::UsersThree, active ? ButtonKind::Secondary : ButtonKind::Ghost,
               ImVec2(TeamJoinButtonWidth() / Dpi(), 36.0f)))
        OpenTeamJoinDialog();
}

void App::DrawTeamJoinDialog() {
    ImVec2 a, b;
    BeginDialogHost("##teamjoindialog", TeamNoticeAccepted() ? 460.0f : 520.0f, TeamNoticeAccepted() ? 340.0f : 470.0f,
                    a, b);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& p = P();
    const TeamConfig& tc = TeamSettings();

    if (!TeamNoticeAccepted()) {
        const int r = DrawNotice("##teamjoin", a, b, tc.server);
        ImGui::End();
        if (r > 0) TeamAcceptNotice();
        else if (r < 0) teamJoinDialogOpen_ = false;
        return;
    }

    const TeamWorkerStatus& ws = TeamWorkerState();
    const float pad = Dp(28.0f);
    const float x0 = a.x + pad, x1 = b.x - pad;
    const float footerY = b.y - pad - Dp(40.0f);
    Text(dl, Font::Bold, size::Heading, ImVec2(x0, a.y + Dp(22.0f)), p.ink, Tr("팀 렌더 참여"));
    float y = a.y + Dp(76.0f);
    bool close = false;

    const bool joinFailed = ws.phase == TeamWorkerPhase::Error && tc.workerToken.empty();
    if (ws.phase == TeamWorkerPhase::Off || joinFailed) {
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        TextField("##teamcode", Tr("팀 코드"), teamCodeBuf_, sizeof(teamCodeBuf_), (x1 - x0) / Dpi(), "XXXX-XXXX-XXXX");
        y = ImGui::GetCursorScreenPos().y + Dp(10.0f);
        if (joinFailed && !ws.error.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(x0, y));
            Paragraph(ws.error.c_str(), x1 - x0, p.danger);
        }
        std::string code;
        for (const char* c = teamCodeBuf_; *c; ++c)
            if (*c != '-' && *c != ' ') code += *c;
        const bool canJoin = code.size() == 12;
        const float joinW = Dp(120.0f);
        ImGui::SetCursorScreenPos(ImVec2(x1 - joinW - Dp(10.0f) - Dp(96.0f), footerY));
        close = Button("##teamjoinclose", Tr("취소"), nullptr, ButtonKind::Secondary, ImVec2(96, 40));
        ImGui::SameLine(0.0f, Dp(10.0f));
        ImGui::BeginDisabled(!canJoin);
        if (Button("##teamjoinstart", Tr("참여"), icon::UsersThree, ButtonKind::Primary, ImVec2(120, 40)))
            TeamWorkerStart(code);
        ImGui::EndDisabled();
    } else {
        const char* label = "";
        switch (ws.phase) {
        case TeamWorkerPhase::Joining: label = Tr("팀에 참여하고 있습니다"); break;
        case TeamWorkerPhase::Waiting: label = Tr("구간을 기다리고 있습니다"); break;
        case TeamWorkerPhase::Downloading: label = Tr("파일을 받고 있습니다"); break;
        case TeamWorkerPhase::Rendering: label = Tr("구간을 렌더하고 있습니다"); break;
        case TeamWorkerPhase::Uploading: label = Tr("구간을 올리고 있습니다"); break;
        case TeamWorkerPhase::Error: label = Tr("서버에 연결할 수 없습니다. 잠시 후 다시 시도합니다."); break;
        default: break;
        }
        Text(dl, Font::Semibold, size::Title, ImVec2(x0, y), ws.phase == TeamWorkerPhase::Error ? p.warn : p.ink,
             label);
        y += Dp(34.0f);
        const bool showBar = ws.phase == TeamWorkerPhase::Downloading || ws.phase == TeamWorkerPhase::Rendering ||
                             ws.phase == TeamWorkerPhase::Uploading;
        if (showBar) {
            float frac = std::clamp(ws.progress, 0.0f, 1.0f);
            std::string right;
            if (ws.phase != TeamWorkerPhase::Rendering && ws.bytesTotal > 0) {
                frac = (float)((double)ws.bytesDone / (double)ws.bytesTotal);
                right = Gigabytes(ws.bytesDone) + " / " + Gigabytes(ws.bytesTotal);
            } else {
                char pct[16];
                std::snprintf(pct, sizeof(pct), "%d%%", (int)std::floor(frac * 100.0f));
                right = pct;
            }
            const ImVec2 rs = TextSize(Font::Regular, size::Small, right.c_str());
            Text(dl, Font::Regular, size::Small, ImVec2(x1 - rs.x, y - Dp(3.0f)), p.ink2, right.c_str());
            ProgressBar(dl, ImVec2(x0, y + Dp(4.0f)), ImVec2(x1 - rs.x - Dp(12.0f), y + Dp(10.0f)), frac);
            y += Dp(28.0f);
        }
        if (ws.phase == TeamWorkerPhase::Error && !ws.error.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(x0, y));
            Paragraph(ws.error.c_str(), x1 - x0, p.ink3);
            y = ImGui::GetCursorScreenPos().y + Dp(8.0f);
        }
        if (ws.segmentsDone > 0) {
            char done[64];
            std::snprintf(done, sizeof(done), Tr("완료한 구간 %d개"), ws.segmentsDone);
            Text(dl, Font::Regular, size::Small, ImVec2(x0, y), p.ink2, done);
        }

        const float stopW = Dp(120.0f);
        ImGui::SetCursorScreenPos(ImVec2(x1 - stopW - Dp(10.0f) - Dp(96.0f), footerY));
        close = Button("##teamjoinclose", Tr("닫기"), nullptr, ButtonKind::Secondary, ImVec2(96, 40));
        ImGui::SameLine(0.0f, Dp(10.0f));
        if (Button("##teamjoinstop", Tr("참여 중지"), nullptr, ButtonKind::Danger, ImVec2(120, 40))) TeamWorkerStop();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) close = true;
    ImGui::End();
    if (close) teamJoinDialogOpen_ = false;
}

}  // namespace mmdx
