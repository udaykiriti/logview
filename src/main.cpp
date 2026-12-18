// logview: open huge log files instantly, filter them, follow them as they grow.
// The file is mapped, not read; a worker thread indexes lines and filters (logdoc.hpp). The GUI only
// draws the rows on screen, so a multi-GB file costs the same per frame as a small one.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <optional>
#include <string>

#include <GLFW/glfw3.h>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "logdoc.hpp"

namespace {

std::string g_dropped;  // a file dropped on the window, opened by the main loop

std::string human(std::uint64_t b) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(b);
    int u = 0;
    while (v >= 1024 && u < 4) v /= 1024, ++u;
    char s[32];
    std::snprintf(s, sizeof s, u ? "%.1f %s" : "%.0f %s", v, units[u]);
    return s;
}

const ImU32 kError = IM_COL32(255, 110, 100, 255);
const ImU32 kWarn = IM_COL32(240, 200, 90, 255);
const ImU32 kMatch = IM_COL32(90, 170, 255, 255);

struct Ui {
    char filter[512] = "";
    bool regex = false, icase = false, follow = true;
    bool matches_only = true;          // with a filter: only matching lines, or all lines with matches marked
    std::size_t sel = SIZE_MAX;        // selected line
    std::optional<std::size_t> jump;   // row to scroll to on this frame
    bool redraw = false;               // a scroll was requested: draw another frame to apply it
    std::size_t first_line = 0, last_line = 0;  // lines on screen, for the minimap
    std::size_t last_rows = 0;
    char goto_buf[24] = "";
    char time_buf[40] = "";
    std::string time_error;            // "go to time" found nothing
    std::string notice;                // e.g. "log rotated", shown in the status line
    Matcher hl;                        // the filter again, with match positions, for highlighting
    std::string open_error;
};

bool showing_matches(LogDoc& doc, const Ui& ui) { return doc.filtering() && ui.matches_only; }

// Select a line and scroll to it. Leaves matches-only view when the line is not a match.
void jump_to_line(LogDoc& doc, Ui& ui, std::size_t line) {
    const std::size_t lines = doc.line_count();
    if (lines == 0) return;
    line = std::min(line, lines - 1);
    if (showing_matches(doc, ui) && !doc.is_match(line)) ui.matches_only = false;
    ui.sel = line;
    ui.jump = showing_matches(doc, ui) ? doc.match_row_from(line) : line;
    ui.follow = false;
}

// Next (dir 1) or previous (dir -1) line with an error, from the selection; uses the per-block counts
// to skip quiet stretches, so it is instant on huge files.
std::optional<std::size_t> find_error(LogDoc& doc, std::size_t from, int dir) {
    const auto& blocks = doc.blocks();
    const std::size_t complete = std::min(doc.line_count(), blocks.size() * LogDoc::kBlock);
    if (complete == 0) return {};
    std::size_t i = from == SIZE_MAX ? (dir > 0 ? 0 : complete) : from + dir;
    while (i < complete) {
        const std::size_t b = i / LogDoc::kBlock;
        if (blocks[b].errors == 0) {  // skip the block
            if (dir > 0) i = (b + 1) * LogDoc::kBlock;
            else if (b == 0) break;
            else i = b * LogDoc::kBlock - 1;
            continue;
        }
        if (line_level(doc.line(i)) == 2) return i;
        if (dir < 0 && i == 0) break;
        i += dir;
    }
    return {};
}

void draw_minimap(LogDoc& doc, Ui& ui, ImVec2 size) {
    ImGui::InvisibleButton("##minimap", size);
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, IM_COL32(25, 25, 30, 255));
    const auto& blocks = doc.blocks();
    const std::size_t lines = doc.line_count();
    const int h = static_cast<int>(size.y);
    if (blocks.empty() || h <= 0 || lines == 0) return;
    // Per pixel row: warnings, errors, matches. Brightness is density relative to the densest row,
    // so bursts stand out even when every row has a few.
    std::vector<std::array<std::uint64_t, 3>> rows(h);
    std::array<std::uint64_t, 3> peak{1, 1, 1};
    for (int y = 0; y < h; ++y) {
        const std::size_t b0 = blocks.size() * y / h, b1 = std::max(b0 + 1, blocks.size() * (y + 1) / h);
        for (std::size_t k = b0; k < b1 && k < blocks.size(); ++k)
            rows[y][0] += blocks[k].warnings, rows[y][1] += blocks[k].errors, rows[y][2] += blocks[k].matches;
        for (int c = 0; c < 3; ++c) peak[c] = std::max(peak[c], rows[y][c]);
    }
    const ImU32 colors[3] = {kWarn, kError, kMatch};
    const float col = size.x / 3;
    for (int y = 0; y < h; ++y)
        for (int c = 0; c < 3; ++c)
            if (rows[y][c]) {
                const float f = 0.15f + 0.85f * rows[y][c] / peak[c];
                const ImU32 rgb = colors[c] & 0x00FFFFFF, alpha = static_cast<ImU32>(f * 255) << IM_COL32_A_SHIFT;
                dl->AddRectFilled({a.x + c * col, a.y + y}, {a.x + (c + 1) * col, a.y + y + 1}, rgb | alpha);
            }
    // The part of the file on screen.
    const float t = a.y + size.y * ui.first_line / lines, u = a.y + size.y * (ui.last_line + 1) / lines;
    dl->AddRectFilled({a.x, t}, {b.x, std::max(u, t + 3)}, IM_COL32(255, 255, 255, 50));
    dl->AddRect({a.x, t}, {b.x, std::max(u, t + 3)}, IM_COL32(255, 255, 255, 120));
    if (ImGui::IsItemActive()) {  // click or drag: jump there, in the current view
        const float f = std::clamp((ImGui::GetIO().MousePos.y - a.y) / size.y, 0.f, 1.f);
        const std::size_t line = std::min(lines - 1, static_cast<std::size_t>(f * lines));
        ui.follow = false;
        ui.jump = showing_matches(doc, ui) ? std::min(doc.match_row_from(line), doc.match_count() - (doc.match_count() > 0)) : line;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("yellow: warnings   red: errors   blue: matches\nclick or drag to jump");
}

// One row: a selectable the width of the text, then the number, match highlights and the text on top.
void draw_row(LogDoc& doc, Ui& ui, std::size_t li, float gutter) {
    const std::string_view s = doc.line(li);
    // shortcut: draws the first 4 KiB of a line; huge single-line JSON shows truncated.
    const std::string_view shown = s.substr(0, 4096);
    const char* text = shown.data();
    const float tw = ImGui::CalcTextSize(text, text + shown.size()).x;
    const ImVec2 p = ImGui::GetCursorScreenPos();

    ImGui::PushID(static_cast<int>(li));
    if (ImGui::Selectable("##row", ui.sel == li, ImGuiSelectableFlags_AllowDoubleClick,
                          ImVec2(std::max(ImGui::GetContentRegionAvail().x, gutter + tw), 0))) {
        ui.sel = li;
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && showing_matches(doc, ui)) {
            ui.matches_only = false;  // show this match in context
            jump_to_line(doc, ui, li);
        }
    }
    ImGui::PopID();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    char num[24];
    std::snprintf(num, sizeof num, "%zu", li + 1);
    const bool mark = doc.filtering() && !ui.matches_only && doc.is_match(li);
    dl->AddText(p, mark ? kMatch : ImGui::GetColorU32(ImGuiCol_TextDisabled), num);
    const float x = p.x + gutter;
    const float lh = ImGui::GetTextLineHeight();
    std::size_t from = 0;
    for (int n = 0; n < 64; ++n) {  // shortcut: highlights the first 64 matches in a line
        const auto [pos, len] = ui.hl.find(shown, from);
        if (pos == std::string_view::npos) break;
        const float x0 = x + ImGui::CalcTextSize(text, text + pos).x;
        const float x1 = x + ImGui::CalcTextSize(text, text + pos + len).x;
        dl->AddRectFilled({x0, p.y}, {std::max(x1, x0 + 2), p.y + lh}, IM_COL32(90, 170, 255, 90), 2);
        from = pos + std::max<std::size_t>(len, 1);  // an empty regex match still moves on
    }
    const int level = line_level(s);
    dl->AddText({x, p.y}, level == 2 ? kError : level == 1 ? kWarn : ImGui::GetColorU32(ImGuiCol_Text), text, text + shown.size());
}

void draw(LogDoc& doc, Ui& ui, const std::string& path) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("logview", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGuiIO& io = ImGui::GetIO();

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-520);
    bool changed = ImGui::InputTextWithHint("##filter", "filter (Ctrl+F)", ui.filter, sizeof ui.filter);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Regex", &ui.regex);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Ignore case", &ui.icase);
    ImGui::SameLine();
    ImGui::Checkbox("Matches only", &ui.matches_only);
    ImGui::SameLine();
    ImGui::Checkbox("Follow (End)", &ui.follow);
    if (changed) {
        const FilterSpec spec{ui.filter, ui.regex, ui.icase};
        doc.set_filter(spec);
        ui.hl.set(spec, true);
    }

    auto lock = doc.lock();
    const std::size_t lines = doc.line_count();

    // Keys. Ctrl+G opens "go to line"; F3 / Shift+F3 next/previous match; Ctrl+E / Ctrl+Shift+E error.
    if (!io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_End)) ui.follow = true;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C) && ui.sel < lines)
            ImGui::SetClipboardText(std::string(doc.line(ui.sel)).c_str());
    }
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_G)) ImGui::OpenPopup("goto");
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_T)) {
        ui.time_error.clear();
        ImGui::OpenPopup("gototime");
    }
    if (doc.filtering() && doc.match_count() > 0 && ImGui::IsKeyPressed(ImGuiKey_F3)) {
        const std::size_t at = ui.sel == SIZE_MAX ? 0 : ui.sel;
        std::size_t r = io.KeyShift ? doc.match_row_from(at) : doc.match_row_from(ui.sel == SIZE_MAX ? 0 : at + 1);
        if (io.KeyShift) r = r == 0 ? doc.match_count() - 1 : r - 1;  // wrap around
        else if (r >= doc.match_count()) r = 0;
        jump_to_line(doc, ui, doc.match(r));
    }
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_E) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_E)) {
        if (const auto e = find_error(doc, ui.sel, io.KeyShift ? -1 : 1)) jump_to_line(doc, ui, *e);
    }
    if (ImGui::BeginPopup("goto")) {
        ImGui::TextUnformatted("Go to line");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (ImGui::InputText("##goto", ui.goto_buf, sizeof ui.goto_buf, ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue)) {
            if (const long long n = std::atoll(ui.goto_buf); n > 0) jump_to_line(doc, ui, static_cast<std::size_t>(n - 1));
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("gototime")) {
        ImGui::TextUnformatted("Go to time: HH:MM[:SS], or with a date: 2026-12-18 13:31");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(300);
        if (ImGui::InputText("##time", ui.time_buf, sizeof ui.time_buf, ImGuiInputTextFlags_EnterReturnsTrue)) {
            // A time alone means that time on the day being looked at.
            const std::size_t ref = ui.sel < lines ? ui.sel : ui.first_line;
            std::optional<Stamp> context;
            if (ref < lines)
                for (std::size_t k = ref; k < lines && k < ref + 1000 && !context; ++k) context = parse_stamp(doc.line(k));
            const auto target = parse_user_time(ui.time_buf, context);
            const auto line = target ? find_time(doc, *target) : std::nullopt;
            if (line) {
                jump_to_line(doc, ui, *line);
                ImGui::CloseCurrentPopup();
            } else {
                ui.time_error = target ? "no line at or after that time" : "type a time like 13:31 or 13:31:05";
            }
        }
        if (!ui.time_error.empty()) ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", ui.time_error.c_str());
        ImGui::EndPopup();
    }

    const bool only = showing_matches(doc, ui);
    const std::size_t rows = only ? doc.match_count() : lines;
    std::string status = path + "  |  " + human(doc.file_bytes()) + "  |  " + std::to_string(lines) + " lines";
    if (doc.indexed_bytes() < doc.file_bytes())
        status += "  |  indexing " + std::to_string(doc.indexed_bytes() * 100 / doc.file_bytes()) + "%";
    if (doc.filtering()) {
        status += "  |  " + std::to_string(doc.match_count()) + " matches";
        if (doc.filtered_lines() + 1 < lines) status += " (searching " + std::to_string(doc.filtered_lines() * 100 / lines) + "%)";
    }
    if (ui.sel < lines) status += "  |  line " + std::to_string(ui.sel + 1);
    ImGui::TextDisabled("%s", status.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Ctrl+F  filter\nF3 / Shift+F3  next / previous match\nCtrl+E / Ctrl+Shift+E  next / previous error\n"
                          "Ctrl+G  go to line\nCtrl+T  go to time\nCtrl+C  copy selected line\nDouble-click a match  show it in context\n"
                          "End  follow the end of the file\nDrop a file on the window to open it");
    if (!doc.filter_error().empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "regex: %s", doc.filter_error().c_str());
    }
    if (!ui.notice.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.55f, 0.75f, 1, 1), "%s", ui.notice.c_str());
    }
    if (!ui.open_error.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", ui.open_error.c_str());
    }

    const float map_w = 18;
    // No vertical padding: ImGui lets content draw into half the padding, so a part-scrolled top row
    // showed above the border.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ImGui::GetStyle().WindowPadding.x, 0));
    ImGui::BeginChild("lines", ImVec2(-map_w - ImGui::GetStyle().ItemSpacing.x, 0), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_HorizontalScrollbar);
    ImGui::PopStyleVar();
    if (ImGui::IsWindowHovered() && io.MouseWheel > 0) ui.follow = false;  // scrolling up stops following
    const float row_h = ImGui::GetTextLineHeightWithSpacing();
    if (ui.jump) {
        ImGui::SetScrollY(std::max(0.f, *ui.jump * row_h - ImGui::GetWindowHeight() / 2));
        ui.jump.reset();
        ui.redraw = true;
    }
    char num[24];
    std::snprintf(num, sizeof num, "%zu", std::max<std::size_t>(lines, 1));
    const float gutter = ImGui::CalcTextSize(num).x + ImGui::GetFontSize();
    ImGuiListClipper clip;
    // shortcut: ImGui counts rows in int, so past 2^31 lines the end is unreachable; page the view if ever needed.
    clip.Begin(static_cast<int>(std::min<std::size_t>(rows, INT32_MAX)), row_h);
    ui.first_line = SIZE_MAX;
    ui.last_line = 0;
    const float top = ImGui::GetScrollY(), bottom = top + ImGui::GetWindowHeight();
    while (clip.Step()) {
        for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
            const std::size_t li = only ? doc.match(r) : r;
            if (r * row_h + row_h > top && r * row_h < bottom) {  // really on screen, not the clipper's margin
                ui.first_line = std::min(ui.first_line, li);
                ui.last_line = std::max(ui.last_line, li);
            }
            draw_row(doc, ui, li, gutter);
        }
    }
    if (ui.first_line == SIZE_MAX) ui.first_line = 0;
    if (ui.follow && rows != ui.last_rows) {
        ImGui::SetScrollHereY(1.0f);
        ui.redraw = true;
    }
    ui.last_rows = rows;
    ImGui::EndChild();
    ImGui::SameLine();
    draw_minimap(doc, ui, ImVec2(map_w, ImGui::GetContentRegionAvail().y));
    ImGui::End();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3 || argv[1][0] == '-') {
        std::fprintf(stderr, "usage: logview FILE [FILTER]\n");
        return 2;
    }
    std::string path = argv[1];

    glfwSetErrorCallback([](int code, const char* msg) { std::fprintf(stderr, "logview: GLFW %d: %s\n", code, msg); });
    if (!glfwInit()) {
        std::fprintf(stderr, "logview: could not start the window system\n");
        return 1;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "logview");
    GLFWwindow* win = glfwCreateWindow(1200, 800, ("logview - " + path).c_str(), nullptr, nullptr);
    if (!win) {
        std::fprintf(stderr, "logview: could not create a window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1);
    glfwSetDropCallback(win, [](GLFWwindow*, int n, const char** paths) {
        if (n > 0) g_dropped = paths[0];
    });

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();
    // Subtle row hover/selection, so match highlights stay visible on them.
    ImGui::GetStyle().Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.06f);
    ImGui::GetStyle().Colors[ImGuiCol_Header] = ImVec4(0.35f, 0.55f, 0.9f, 0.25f);
    ImGui::GetStyle().Colors[ImGuiCol_HeaderActive] = ImVec4(0.35f, 0.55f, 0.9f, 0.35f);
    ImGui_ImplGlfw_InitForOpenGL(win, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    int rc = 0;
    {
        LogDoc doc([] { glfwPostEmptyEvent(); });  // wake the GUI when lines or matches arrive
        Ui ui;
        if (argc == 3) {
            std::snprintf(ui.filter, sizeof ui.filter, "%s", argv[2]);
            doc.set_filter({ui.filter});
            ui.hl.set({ui.filter}, true);
        }
        if (const std::string err = doc.open(path); !err.empty()) {
            std::fprintf(stderr, "logview: %s\n", err.c_str());
            rc = 1;
        } else {
            // For README screenshots: LOGVIEW_SCREENSHOT=out.ppm saves the window after 3 s and quits.
            const char* shot = std::getenv("LOGVIEW_SCREENSHOT");
            const double shot_at = glfwGetTime() + 3;
            while (!glfwWindowShouldClose(win)) {
                if (ui.redraw) glfwPostEmptyEvent();  // a scroll set last frame is applied on the next one
                ui.redraw = false;
                glfwWaitEventsTimeout(0.5);  // redraw on input or new data, not at vsync
                if (doc.rotated()) {  // the log was rotated by rename: follow the new file at the path
                    if (doc.open(path).empty()) {
                        ui.sel = SIZE_MAX;
                        ui.follow = true;
                        ui.notice = "log rotated: now showing the new file";
                    }
                }
                if (!g_dropped.empty()) {
                    if (const std::string err = doc.open(g_dropped); err.empty()) {
                        path = g_dropped;
                        glfwSetWindowTitle(win, ("logview - " + path).c_str());
                        // the filter carries over; reset the view
                        ui.sel = SIZE_MAX;
                        ui.follow = true;
                        ui.open_error.clear();
                        ui.notice.clear();
                    } else {
                        ui.open_error = err;
                        doc.open(path);  // keep showing the old file
                    }
                    g_dropped.clear();
                }
                ImGui_ImplOpenGL3_NewFrame();
                ImGui_ImplGlfw_NewFrame();
                ImGui::NewFrame();
                draw(doc, ui, path);
                ImGui::Render();
                int w, h;
                glfwGetFramebufferSize(win, &w, &h);
                glViewport(0, 0, w, h);
                glClearColor(0.08f, 0.08f, 0.1f, 1.f);
                glClear(GL_COLOR_BUFFER_BIT);
                ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
                if (shot && glfwGetTime() >= shot_at) {
                    std::vector<unsigned char> rgb(static_cast<std::size_t>(w) * h * 3);
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
                    std::FILE* f = std::fopen(shot, "wb");
                    bool ok = f && std::fprintf(f, "P6\n%d %d\n255\n", w, h) > 0;
                    for (int y = h - 1; ok && y >= 0; --y) ok = std::fwrite(&rgb[static_cast<std::size_t>(y) * w * 3], 1, w * 3, f) == static_cast<std::size_t>(w) * 3;
                    if (f && std::fclose(f) != 0) ok = false;
                    if (!ok) std::fprintf(stderr, "logview: could not write %s\n", shot), rc = 1;
                    break;
                }
                if (shot) glfwPostEmptyEvent();  // keep drawing until the shot
                glfwSwapBuffers(win);
            }
        }
    }  // the worker stops here, before GLFW goes away

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    return rc;
}
