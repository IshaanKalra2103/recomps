// Mac app integration (launch without a command line).
#pragma once

#include <string>

namespace app {

// The game folder: saved choice, well-known locations, or a folder picker (saved for next time).
// Empty if the user cancelled.
std::string find_game_root(const std::string& user_root);

}  // namespace app
