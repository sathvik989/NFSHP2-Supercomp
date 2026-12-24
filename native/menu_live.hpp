// NFS_MENU_LIVE=<dir> / NFS_MENU_EDITS=<file> (Modern): the running game as the workbench's menu editor: its picture out,
// the page's buttons in, the lead's menu edits applied to the loaded screens (menu_live.cpp).
#pragma once

namespace native::menu_live {

void frame();  // every frame (display_frame)
unsigned short held();  // the buttons the page's pad.txt holds down (our own panels read them too: lan_menu.cpp)

}  // namespace native::menu_live
