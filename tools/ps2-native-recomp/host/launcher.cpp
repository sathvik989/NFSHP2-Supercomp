// THE START WINDOW (the lead, 2026-12-26: "we need a way for them to turn on flight recorder so I think its time we work on that launcher";
// "flight recorder in all ways possible"; BUG_REPORTER_LAUNCHER_PLAN.md A). The installed game's program opens it first (host/main.cpp:
// only for the installed game - a program with no game folder beside it, our build folders, never shows it): Play, Diagnostics (the
// problem report at close / crash and every recorder and log the release allows, host/safe_report.hpp), the reports folder. Play keeps
// the choices (<Saves>/diagnostics.ini), puts their switches into the environment and starts the program again (PS2_LAUNCHED=1: no
// window then) - many switches are read once while a program starts up, before any window could exist.
// Drawn with Dear ImGui (third_party/imgui, MIT) on SDL2's own renderer: no Vulkan, so it opens where the game's renderer would not.
// Its size follows the screen's scaling and its buttons sit at the bottom outside the scrolling part (GitHub issue #1: a page taller
// than a 4K screen at 250 % hid the installer's button).

#include "launcher.hpp"

#include "installed.hpp"
#include "safe_report.hpp"

#include <SDL.h>

#include "../third_party/imgui/backends/imgui_impl_sdl2.h"
#include "../third_party/imgui/backends/imgui_impl_sdlrenderer2.h"
#include "../third_party/imgui/imgui.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#ifndef PS2_SOURCE_COMMIT
#define PS2_SOURCE_COMMIT "unknown"
#endif

namespace launcher {
namespace {

void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    ::setenv(name, value, 1);
#endif
}

// the program again, with the environment as it is now and the same command line
[[noreturn]] void start_again(int argc, char **argv) {
    std::fflush(nullptr);
#ifdef _WIN32
    (void)argc, (void)argv;
    std::wstring cmd = GetCommandLineW();
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        std::fprintf(stderr, "[launcher] the game could not be started again (error %lu)\n", GetLastError());
    }
    std::exit(0);
#else
    std::vector<char *> args(argv, argv + argc);
    args.push_back(nullptr);
    const std::string self = installed::program_file().string();
    ::execv(self.c_str(), args.data());
    std::fprintf(stderr, "[launcher] the game could not be started again\n");
    std::exit(1);
#endif
}

struct Row {
    bool safe_report::Choices::*flag;
    const char *name, *help;
};
const Row kRows[] = {
    {&safe_report::Choices::flight, "Flight recorder", "Records what every part of the game was doing when a frame came late (stutter, freezes)."},
    {&safe_report::Choices::frames, "Frame times", "A line for every frame: how long it took and where the time went."},
    {&safe_report::Choices::late, "Late frames", "Each frame that came late, and why."},
    {&safe_report::Choices::hitches, "Hitches", "Loading and disc reads that held the game up."},
    {&safe_report::Choices::stutter, "Stutter summary", "A summary of slow frames when the game closes."},
    {&safe_report::Choices::present, "Presentation", "How each picture reaches the screen (screen and V-Sync problems)."},
    {&safe_report::Choices::shown, "Shown pictures", "Which pictures were shown, repeated or skipped."},
    {&safe_report::Choices::pictures, "Graphics card time", "How long the graphics card took for each picture."},
};

}  // namespace

bool wanted(bool installed_game) {
    if (const char *v = std::getenv("PS2_LAUNCHED"); v && *v == '1') return false;
    if (const char *v = std::getenv("PS2_NO_LAUNCHER"); v && *v == '1') return false;
    if (const char *v = std::getenv("PS2_LAUNCHER"); v && *v == '1') return true;  // (tests: our build folders too)
    return installed_game;
}

int run(int argc, char **argv, const std::filesystem::path &saves) {
    // a run before that did not end (a crash, or killed) with Diagnostics on: its report now, from its files
    std::string crash_note;
    if (std::filesystem::path log; safe_report::crashed_before(saves, &log)) {
        const std::string zip = safe_report::make(saves, log, "crash");
        safe_report::forget_crash(saves);
        crash_note = "The last time, the game did not close normally. A problem report was saved: " +
                     std::filesystem::path(zip).filename().string() + " (in the reports folder).";
    }
    safe_report::Choices c = safe_report::load(saves);

#ifdef _WIN32
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
#endif
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "[launcher] no window (%s): the game starts as it is\n", SDL_GetError());
        return 1;
    }
    float scale = ImGui_ImplSDL2_GetContentScaleForDisplay(0);
    if (scale < 1.0f) scale = 1.0f;
    SDL_Rect usable{0, 0, 1280, 720};
    SDL_GetDisplayUsableBounds(0, &usable);
    int w = static_cast<int>(560 * scale), h = static_cast<int>(560 * scale);
    if (w > usable.w * 9 / 10) w = usable.w * 9 / 10;
    if (h > usable.h * 9 / 10) h = usable.h * 9 / 10;
    SDL_Window *win = SDL_CreateWindow("NFSHP2 Supercomp", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
#if defined(__linux__)
    // (2026-12-27) Linux: drawn without the graphics chip. The installed game's SDL has no desktop OpenGL, so its renderer took GLES
    // through EGL, and Mesa took the X11 display for a Wayland one and crashed before the window showed (every installed Linux game;
    // the dev build's system SDL uses GLX). A menu needs no GPU, and the game's own window is Vulkan as before
    SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    SDL_Renderer *ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE) : nullptr;
#else
    SDL_Renderer *ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_PRESENTVSYNC | SDL_RENDERER_ACCELERATED) : nullptr;
#endif
    if (!ren && win) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!win || !ren) {
        std::fprintf(stderr, "[launcher] no window (%s): the game starts as it is\n", SDL_GetError());
        if (win) SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;  // (no imgui.ini beside the game)
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    style.WindowRounding = 0, style.FrameRounding = 4 * scale;
    ImGui_ImplSDL2_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer2_Init(ren);

    int result = 0;  // 0 quit, 1 play
    bool running = true;
    // (tests) PS2_LAUNCHER_AUTO=play|quit chooses after a few pictures; PS2_LAUNCHER_SHOT=<file.bmp> keeps the window's picture then
    const char *auto_choice = std::getenv("PS2_LAUNCHER_AUTO");
    const char *shot = std::getenv("PS2_LAUNCHER_SHOT");
    int pictures = 0;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            if (e.type == SDL_QUIT || (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_CLOSE)) running = false;
        }
        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("start", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                           ImGuiWindowFlags_NoSavedSettings);
        const float bar = ImGui::GetFrameHeightWithSpacing() * 1.6f + style.WindowPadding.y;
        ImGui::BeginChild("page", ImVec2(0, -bar));
        ImGui::PushFont(nullptr, style.FontSizeBase * 1.6f);
        ImGui::TextUnformatted("NFSHP2 Supercomp");
        ImGui::PopFont();
        ImGui::TextDisabled("%s", PS2_SOURCE_COMMIT);  // (the setup's version, -DPS2_COMMIT; it said ALPHA-v0.1 up to v0.1.4)
        ImGui::Separator();
        if (!crash_note.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.8f, 0.4f, 1.0f));
            ImGui::TextWrapped("%s", crash_note.c_str());
            ImGui::PopStyleColor();
            ImGui::Separator();
        }
        ImGui::Checkbox("Diagnostics", &c.diagnostics);
        ImGui::TextWrapped("When the game closes or crashes, it saves a problem report (a zip in the reports folder) to attach to an issue on "
                           "GitHub. It holds your system details, the game's settings and log, the recorders below and your controller presses "
                           "- nothing personal: folder paths, your account and computer names are removed.");
        ImGui::Spacing();
        ImGui::BeginDisabled(!c.diagnostics);
        for (const Row &r : kRows) {
            ImGui::Checkbox(r.name, &(c.*r.flag));
            ImGui::SameLine();
            ImGui::TextDisabled("(?)");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.help);
        }
        if (ImGui::Button("Everything on"))
            for (const Row &r : kRows) c.*r.flag = true;
        ImGui::SameLine();
        if (ImGui::Button("Everything off"))
            for (const Row &r : kRows) c.*r.flag = false;
        ImGui::EndDisabled();
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("The recorders can make the game a little slower. Leave Diagnostics off unless you are reporting a problem.");
        ImGui::PopStyleColor();
        ImGui::EndChild();
        ImGui::Separator();
        const float button_h = ImGui::GetFrameHeight() * 1.4f;
        if (ImGui::Button("Play", ImVec2(160 * scale, button_h))) result = 1, running = false;
        ImGui::SameLine();
        if (ImGui::Button("Open the reports folder", ImVec2(0, button_h))) {
            std::error_code ec;
            std::filesystem::create_directories(saves / "reports", ec);
            std::string url = "file://" + std::filesystem::absolute(saves / "reports", ec).generic_string();
#ifdef _WIN32
            if (url.size() > 7 && url[7] != '/') url.insert(7, "/");  // (file:///C:/...)
#endif
            SDL_OpenURL(url.c_str());
        }
        ImGui::SameLine(ImGui::GetWindowWidth() - 100 * scale - style.WindowPadding.x);
        if (ImGui::Button("Quit", ImVec2(100 * scale, button_h))) result = 0, running = false;
        ImGui::End();
        ImGui::Render();
        SDL_RenderSetScale(ren, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(ren, 20, 20, 24, 255);
        SDL_RenderClear(ren);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), ren);
        if (auto_choice && ++pictures == 30) {
            if (shot && *shot) {
                int ow = 0, oh = 0;
                SDL_GetRendererOutputSize(ren, &ow, &oh);
                if (SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, ow, oh, 32, SDL_PIXELFORMAT_ARGB8888)) {
                    SDL_RenderReadPixels(ren, nullptr, SDL_PIXELFORMAT_ARGB8888, surf->pixels, surf->pitch);
                    SDL_SaveBMP(surf, shot);
                    SDL_FreeSurface(surf);
                }
            }
            result = std::string(auto_choice) == "play" ? 1 : 0, running = false;
        }
        SDL_RenderPresent(ren);
#if defined(__linux__)
        SDL_Delay(16);  // (the software renderer: no vsync to pace the loop - about 60 a second, not a busy core)
#endif
    }
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    safe_report::save(saves, c);
    if (result != 1) return 0;
    safe_report::apply(saves, c);
    set_env("PS2_LAUNCHED", "1");
    std::fprintf(stderr, "[launcher] Play: Diagnostics %s\n", c.diagnostics ? "on" : "off");
    start_again(argc, argv);
}

}  // namespace launcher
