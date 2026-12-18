// logview: open huge log files instantly, filter them, follow them as they grow.
// The file is mapped, not read; a worker thread indexes lines and filters (logdoc.hpp). The GUI only
// draws the rows on screen, so a multi-GB file costs the same per frame as a small one.
#include <algorithm>
#include <cstdio>
#include <string>

#include <GLFW/glfw3.h>

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "logdoc.hpp"

namespace {

std::string human(std::uint64_t b) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(b);
    int u = 0;
    while (v >= 1024 && u < 4) v /= 1024, ++u;
    char s[32];
    std::snprintf(s, sizeof s, u ? "%.1f %s" : "%.0f %s", v, units[u]);
    return s;
}

// Red for errors, yellow for warnings: a quick look at the start of the line is enough for most logs.
ImU32 level_color(std::string_view line) {
    const auto head = line.substr(0, 200);
    if (head.find("ERROR") != head.npos || head.find("FATAL") != head.npos || head.find("CRIT") != head.npos)
        return IM_COL32(255, 110, 100, 255);
    if (head.find("WARN") != head.npos) return IM_COL32(240, 200, 90, 255);
    return ImGui::GetColorU32(ImGuiCol_Text);
}

struct Ui {
    char filter[512] = "";
    bool regex = false, icase = false, follow = true;
    std::size_t last_rows = 0;
};

void draw(LogDoc& doc, Ui& ui, const std::string& path) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("logview", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-380);
    bool changed = ImGui::InputTextWithHint("##filter", "filter (Ctrl+F)", ui.filter, sizeof ui.filter);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Regex", &ui.regex);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Ignore case", &ui.icase);
    ImGui::SameLine();
    ImGui::Checkbox("Follow (End)", &ui.follow);
    if (changed) doc.set_filter({ui.filter, ui.regex, ui.icase});
    if (ImGui::IsKeyPressed(ImGuiKey_End) && !ImGui::GetIO().WantTextInput) ui.follow = true;

    auto lock = doc.lock();
    const std::size_t lines = doc.line_count();
    const bool filtering = doc.filtering();
    const std::size_t rows = filtering ? doc.match_count() : lines;

    std::string status = path + "  |  " + human(doc.file_bytes()) + "  |  " + std::to_string(lines) + " lines";
    if (doc.indexed_bytes() < doc.file_bytes())
        status += "  |  indexing " + std::to_string(doc.indexed_bytes() * 100 / doc.file_bytes()) + "%";
    if (filtering) {
        status += "  |  " + std::to_string(rows) + " matches";
        if (doc.filtered_lines() + 1 < lines) status += " (searching " + std::to_string(doc.filtered_lines() * 100 / std::max<std::size_t>(lines, 1)) + "%)";
    }
    ImGui::TextDisabled("%s", status.c_str());
    if (!doc.filter_error().empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "regex: %s", doc.filter_error().c_str());
    }

    ImGui::BeginChild("lines", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    if (ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel > 0) ui.follow = false;  // scrolling up stops following
    char num[24];
    std::snprintf(num, sizeof num, "%zu", std::max<std::size_t>(lines, 1));
    const float gutter = ImGui::CalcTextSize(num).x + ImGui::GetFontSize();
    ImGuiListClipper clip;
    // shortcut: ImGui counts rows in int, so past 2^31 lines the end is unreachable; page the view if ever needed.
    clip.Begin(static_cast<int>(std::min<std::size_t>(rows, INT32_MAX)));
    while (clip.Step()) {
        for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
            const std::size_t li = filtering ? doc.match(r) : r;
            const std::string_view s = doc.line(li);
            ImGui::TextDisabled("%zu", li + 1);
            ImGui::SameLine(gutter);
            // shortcut: draws the first 4 KiB of a line; huge single-line JSON shows truncated.
            const std::string_view shown = s.substr(0, 4096);
            ImGui::PushStyleColor(ImGuiCol_Text, level_color(s));
            ImGui::TextUnformatted(shown.data(), shown.data() + shown.size());
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                ImGui::SetClipboardText(std::string(s).c_str());
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("double-click to copy");
        }
    }
    if (ui.follow && rows != ui.last_rows) ImGui::SetScrollHereY(1.0f);
    ui.last_rows = rows;
    ImGui::EndChild();
    ImGui::End();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2 || argv[1][0] == '-') {
        std::fprintf(stderr, "usage: logview FILE\n");
        return 2;
    }
    const std::string path = argv[1];

    glfwSetErrorCallback([](int code, const char* msg) { std::fprintf(stderr, "logview: GLFW %d: %s\n", code, msg); });
    if (!glfwInit()) {
        std::fprintf(stderr, "logview: could not start the window system\n");
        return 1;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "logview");
    const std::string title = "logview - " + path;
    GLFWwindow* win = glfwCreateWindow(1100, 750, title.c_str(), nullptr, nullptr);
    if (!win) {
        std::fprintf(stderr, "logview: could not create a window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGui_ImplGlfw_InitForOpenGL(win, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    int rc = 0;
    {
        LogDoc doc([] { glfwPostEmptyEvent(); });  // wake the GUI when lines or matches arrive
        if (const std::string err = doc.open(path); !err.empty()) {
            std::fprintf(stderr, "logview: %s\n", err.c_str());
            rc = 1;
        } else {
            Ui ui;
            while (!glfwWindowShouldClose(win)) {
                glfwWaitEventsTimeout(0.5);  // redraw on input or new data, not at vsync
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
