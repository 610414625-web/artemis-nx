#pragma once

#include <string>

namespace artc {

// Returns true when the given game root looks like an Artemis "Lua host"
// title (system.ini + system/first.iet with a [lua] block).  Such titles run
// their whole scenario as Lua scripts that call back into the engine through
// the `engine` object (tag/var/file/...), so the .ast driven core engine of
// artemis-nx cannot execute them.  They are handled by the LuaHost runtime.
bool lua_host_applicable(const std::string& root);

// Command-line parameters exposed to the script through t.args.*
void lua_host_set_args(int argc, char** argv);

// Runs the Lua-host runtime until the game exits.  Returns a process exit code.
int run_lua_host(const std::string& root, int window_w, int window_h);

}  // namespace artc
