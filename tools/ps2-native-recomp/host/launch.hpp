#pragma once

// ONE START-UP FOR THE PC AND THE CONSOLE (the lead and the master, 2026-12-15: "It always seems a folder issue?" - every
// console problem so far was the console starting the game in other conditions than the PC: the run folder, a switch read
// before it was set, a read-only data folder). host/launch.cpp, used by both hosts:
//
//  1. the switches FIRST: from .preinit_array, before every initialiser - the defaults of the console, then launch.ini
//     (NAME=value lines; args=... more command-line words). On the PC this does nothing unless the console's conditions
//     are asked for (2.); the shell's environment is the PC's own.
//  2. THE CONSOLE'S CONDITIONS ON THE PC: NFS_CONSOLE_SIM=<data root> (the folder the console reads: the drive's
//     nfshp2/data, or the staged one) runs the PC exactly as the console starts the game - the shell's NFS_ / PS2_ / PS5_
//     switches cleared (only the console's defaults and launch.ini), the real working folder left (/), every path through
//     the same path layer as the console's (relative paths against our run folder, writes under the data root redirected
//     to the writable folder), Modern forced, and the console's command line. NFS_CONSOLE_SIM_WRITABLE=<folder>: where it
//     writes (default ~/.cache/nfshp2_console_sim), its logs in <writable>/logs. Extra words after ps2run are kept (tests).
//  NFS_TITLE=<name> (a title's own launch.ini: raceday / racenight): its folders apart - the console's /data/nfshp2_<name>
//     and the drive's nfshp2/logs_<name> (host/ps5.cpp), the PC's <writable>_<name>.
//  3. THE START-UP REPORT: every NFS_ / PS2_ / PS5_ switch the game READS (getenv, wrapped at link) with its value and
//     where the value came from (the environment, a default, launch.ini, unset), and any read BEFORE the start-up set the
//     switches (the console's 84 ms race: NFS_NATIVE_REPLACE read before main) - plus the paths, and the files asked for
//     and missing. <logs>/startup_report.txt, written 15 s and 60 s after the start; on the PC logs/ in the run folder.

#include <string>

namespace launch {

extern std::string g_root, g_writable;  // the game's data (read-only is fine); ours (memory card, states, logs, caches)
extern std::string g_cwd, g_logs;       // the run folder relative paths mean (empty: the system's); where the logs go

bool console_conditions();  // the console, or the PC with NFS_CONSOLE_SIM
const char *where();        // "the PC", "the console", "the PC in the console's conditions"

// first in main() on the PC (the console: ps5_startup does its own folders, then calls finish_command)
void pc_startup(int *argc, char ***argv);
// the console's command line from the data root and the writable folder, launch.ini's args= after it, `extra` after that
void finish_command(int *argc, char ***argv, const char *const *extra, int extra_count);
// launch.ini's NAME=value lines into the environment (the console's ps5_startup reads it again for args=)
void read_launch(const std::string &file, std::string *args);

// the path layer (both hosts link --wrap=open, fopen, stat ...): what a path given means
std::string resolve(const char *given, bool write);

void report_now();  // writes the start-up report (also on a timer: 15 s, 60 s)

}  // namespace launch
