#pragma once

// Every folder the port reads its own data from, decided in one place (so a release build can point them elsewhere).
// exports(): the Modern cars' parts (bodies, sounds, rims, badges, pictures), ending in '/'; NFS_EXPORTS_DIR, else
//   exports/ in the data root, else (the development workspace) its exports folder.
// data(rel): a file or folder of the port's data (tuning/, export/, track_editor/, event_editor/) given relative to the
//   data root; NFS_DATA_DIR is the root, else data/ in the run folder when it is there (the game as installed), else
//   "../../" (the run folder is tools/ps2-native-recomp). The pointer stays
//   valid for the whole run.

#include <string>

namespace native::paths {

const std::string &exports();
const char *data(const char *rel);

}  // namespace native::paths
