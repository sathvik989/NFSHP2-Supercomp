// NFS_MENU_DUMP=<dir>: the menu screens the game draws, written as JSON for the workbench's Menus page (menu_dump.cpp).
#pragma once

namespace native::menu_dump {

void frame();  // every frame (display_frame): every 15th reads the drawn screens; reads only

}  // namespace native::menu_dump
