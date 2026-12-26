#pragma once

// THE SAFE PROBLEM REPORT AND THE DIAGNOSTICS CHOICES (the lead, 2026-12-26: "a bug reporter, the one that does not include file paths
// or account names but still contains the same data we need"; "the game makes the zip file whenever the game is closed or crashed" -
// only "when they tick make diagnostics option in the launcher"; the flight recorder "in all ways possible"). BUG_REPORTER_LAUNCHER_PLAN.md.
//
// The start window (host/launcher.cpp) keeps the choices in <Saves>/diagnostics.ini and, on Play, starts the program again with them
// as the release's own switches (PS2_FLIGHT and the logs: native/release_env.cpp lets them through) and NFS_DIAGNOSTICS=1. A run with
// NFS_DIAGNOSTICS=1 leaves <Saves>/reports/.running (its log file) while it runs; at its end it packs a report and removes the marker.
// A marker still there at the next start is a run that crashed (or was killed): the start window packs that run's report then.
//
// The report: <Saves>/reports/report_<date>_<time>[_crash].zip, the newest 5 kept - system.txt (CPU, RAM, OS; the graphics card and
// its driver from the run's own log), settings.txt, log.txt (the run's log: its [crash] lines when it crashed), the run's controller
// recording from power-on and the memory card it started from (they replay the run), the diagnostics' files, about.txt. Every text
// is cleaned: the home folder, the game folder, the account and computer names and network addresses are replaced. Never in it: the
// emulated machine's memory (an F9 report's report.state: game data).

#include <filesystem>
#include <string>

namespace safe_report {

struct Choices {
    bool diagnostics = false;  // the main switch: reports at close / crash, and the boxes below
    bool flight = true;        // PS2_FLIGHT: the flight recorder (where each slow frame's time went; also the LAN log)
    bool frames = true;        // PS2_FRAME_LOG: a line per frame
    bool late = true;          // PS2_LATE_LOG: frames that came late, and why
    bool hitches = true;       // PS2_HITCH_LOG: loads and reads that held the game up
    bool present = false;      // PS2_PRESENT_LOG: how pictures reach the screen
    bool shown = false;        // PS2_SHOWN_LOG: which pictures were shown, repeated or skipped
    bool stutter = true;       // PS2_STUTTER_LOG: the stutter summary at the end
    bool pictures = false;     // PS2_VK_PICTURES_LOG: the graphics card's time a picture
};

Choices load(const std::filesystem::path &saves);
void save(const std::filesystem::path &saves, const Choices &c);
// the switches of the choices into this process's environment (before the program starts itself again)
void apply(const std::filesystem::path &saves, const Choices &c);
bool on();  // this run has Diagnostics on (NFS_DIAGNOSTICS=1)

// the run's marker: written at its start, removed by finish(); a marker left = the run before did not end
void started(const std::filesystem::path &saves, const std::filesystem::path &log_file);
bool crashed_before(const std::filesystem::path &saves, std::filesystem::path *log_file);
void forget_crash(const std::filesystem::path &saves);

// pack a report of the run whose log is log_file; reason "close", "crash" or "f9". Returns the zip ("" if none was made)
std::string make(const std::filesystem::path &saves, const std::filesystem::path &log_file, const std::string &reason);
// at the run's clean end: the report (when on), the marker removed
void finish(const std::filesystem::path &saves, const std::filesystem::path &log_file);

// (tests) the cleaning of one text
std::string clean(const std::string &text, const std::filesystem::path &saves);

}  // namespace safe_report
