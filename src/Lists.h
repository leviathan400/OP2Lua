#pragma once

// game.units_near and game.nearest_each: distance queries over lists a script already holds (src/Lists.cpp).

struct lua_State;

namespace OP2Lua {

// Sets units_near and nearest_each in the table at `gameIndex` (the game table).
void RegisterListHelpers(lua_State* L, int gameIndex);

}  // namespace OP2Lua
