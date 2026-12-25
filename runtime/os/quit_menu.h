// "Quit to Desktop" in the game's main menu (runtime/os/quit_menu.cpp).
#pragma once

namespace wrc::os {
void quit_menu_init();  // after input_init (it chains to its Flash hooks): WRC_QUIT_MENU=1
void quit_menu_poll();  // guest thread, every input poll: ends the program once the button was chosen
}  // namespace wrc::os
