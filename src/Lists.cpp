// Lists.cpp - game.units_near and game.nearest_each: two distance queries over lists a script already holds (a
// computer player's units, the enemies it sees), which a script would otherwise write as a loop in a loop.
//
// A list is read raw, from index 1 to its first nil. An entry is a unit or a table; its tile is entry.x, entry.y as Lua
// reads them (the entry's metatable counts), or a table's [1], [2] when x reads nil. An entry whose x or y is nil has
// no tile and counts nowhere. Coordinates and the radius are whole numbers within 2^29 of 0; a distance is the squared
// one in tiles, from straight differences (no wrap round a 512-wide map). Integer math and no order but the lists', so
// every machine gets the same answers. The work is charged to the call's instruction budget as it goes.
//
// These are plain Lua C functions: reading an entry can raise a Lua error (a bad value, an __index that fails, the
// budget), which longjmps, so no C++ object that owns anything is alive across a read. Scratch arrays are userdata.

#include "Lists.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "LuaHost.h"

extern "C" {
#include "lua.h"
#include "lauxlib.h"
}

namespace OP2Lua {
namespace {

constexpr int64_t kMaxCoord = int64_t(1) << 29;
constexpr int64_t kNearestCell = 8;   // nearest_each's grid: square cells this many tiles wide
constexpr int kPayEvery = 4096;       // the budget is charged in steps of this many units of work

// A unit of work is an entry read, a cell looked up or a distance measured.
struct Meter {
  lua_State* L;
  int pending = 0;
  void Tick() {
    if (++pending >= kPayEvery) {
      Budget::Charge(L, pending);
      pending = 0;
    }
  }
};

// The whole number at `idx`: an integer, or a float with a whole value, within `limit` of 0 (no limit when 0 but the
// integers'). Anything else is an error naming entry `i` of list `list` (or the argument when i is 0).
int64_t Whole(lua_State* L, int idx, int64_t limit, const char* fn, const char* list, lua_Integer i, const char* what) {
  idx = lua_absindex(L, idx);
  lua_Integer v = 0;
  bool whole = false;
  if (lua_isinteger(L, idx)) {
    v = lua_tointeger(L, idx);
    whole = true;
  } else if (lua_type(L, idx) == LUA_TNUMBER) {
    const lua_Number d = lua_tonumber(L, idx);
    whole = (std::floor(d) == d) && lua_numbertointeger(d, &v);
  }
  // Compared without negating v, which would overflow on math.mininteger.
  if (whole && ((limit == 0) || ((v >= -limit) && (v <= limit)))) return v;
  const char* range = (limit == 0) ? "" : " within 2^29 of 0";
  const char* got = (lua_type(L, idx) == LUA_TSTRING) ? lua_pushfstring(L, "the string \"%s\"", lua_tostring(L, idx))
                                                      : luaL_tolstring(L, idx, nullptr);
  if (i == 0) luaL_error(L, "%s: %s must be a whole number%s (got %s)", fn, what, range, got);
  luaL_error(L, "%s: entry %I of %s: %s must be a whole number%s (got %s)", fn, i, list, what, range, got);
  return 0;
}

// A list's length as the helpers read it: raw, up to its first nil.
lua_Integer RawLen(lua_State* L, int list) {
  lua_Integer n = 0;
  while (lua_rawgeti(L, list, n + 1) != LUA_TNIL) {
    lua_pop(L, 1);
    ++n;
  }
  lua_pop(L, 1);
  return n;
}

struct Tile {
  int64_t x, y, id;
  bool has;
};

// Entry `i` of the list at `list`: its tile, and its id when `wantId` and it has a tile.
Tile ReadEntry(lua_State* L, int list, lua_Integer i, bool wantId, const char* fn, const char* name) {
  Tile e{0, 0, 0, false};
  lua_rawgeti(L, list, i);
  const int v = lua_gettop(L);
  const int t = lua_type(L, v);
  if ((t != LUA_TTABLE) && (t != LUA_TUSERDATA))
    luaL_error(L, "%s: entry %I of %s is a %s, not a unit or a table", fn, i, name, lua_typename(L, t));
  lua_getfield(L, v, "x");
  if (lua_isnil(L, -1) && (t == LUA_TTABLE)) {
    lua_pop(L, 1);
    lua_geti(L, v, 1);
    lua_geti(L, v, 2);
  } else {
    lua_getfield(L, v, "y");
  }
  e.has = !lua_isnil(L, -2) && !lua_isnil(L, -1);
  if (e.has) {
    e.x = Whole(L, -2, kMaxCoord, fn, name, i, "x");
    e.y = Whole(L, -1, kMaxCoord, fn, name, i, "y");
    if (wantId) {
      lua_getfield(L, v, "id");
      e.id = Whole(L, -1, 0, fn, name, i, "id");
    }
  }
  lua_settop(L, v - 1);
  return e;
}

// Lua's floor division (//) for a positive divisor.
int64_t FloorDiv(int64_t a, int64_t s) { return (a >= 0) ? (a / s) : -((-a + s - 1) / s); }

// A grid cell's entry: the cell, then the entry's place in its scratch array (so a cell's entries keep list order).
struct Cell {
  int64_t cx, cy;
  int32_t k;
};
bool CellLess(const Cell& a, const Cell& b) {
  if (a.cx != b.cx) return a.cx < b.cx;
  if (a.cy != b.cy) return a.cy < b.cy;
  return a.k < b.k;
}
// The entries of cell (cx, cy) in `cells` (sorted): [*first, *last).
void CellRange(const Cell* cells, int32_t n, int64_t cx, int64_t cy, const Cell** first, const Cell** last) {
  const Cell lo{cx, cy, INT32_MIN}, hi{cx, cy, INT32_MAX};
  *first = std::lower_bound(cells, cells + n, lo, CellLess);
  *last = std::upper_bound(*first, cells + n, hi, CellLess);
}

// A scratch array of `count` T, as a userdata left on the stack (the GC frees it).
template <typename T> T* Scratch(lua_State* L, lua_Integer count) {
  if (count > (INT32_MAX / static_cast<lua_Integer>(sizeof(T)))) luaL_error(L, "list too long");
  return static_cast<T*>(lua_newuserdatauv(L, static_cast<size_t>(std::max<lua_Integer>(count, 1)) * sizeof(T), 0));
}

// game.units_near(units, centres, radius) -> the entries of `units` within `radius` tiles of at least one entry of
// `centres` (dx*dx + dy*dy <= radius*radius), in the order of `units`, an entry listed twice twice. Empty when radius
// is negative or no centre has a tile. Centres go in a grid of cells `radius` tiles wide, so a unit looks in 9 cells.
int UnitsNear(lua_State* L) {
  constexpr const char* fn = "game.units_near";
  luaL_checktype(L, 1, LUA_TTABLE);
  luaL_checktype(L, 2, LUA_TTABLE);
  luaL_checkany(L, 3);
  const int64_t radius = Whole(L, 3, kMaxCoord, fn, nullptr, 0, "radius");
  lua_settop(L, 3);
  luaL_checkstack(L, 8, nullptr);
  Meter m{L};
  if (radius < 0) {
    lua_newtable(L);
    return 1;
  }
  const int64_t s = std::max<int64_t>(radius, 1), r2 = radius * radius;

  const lua_Integer nc = RawLen(L, 2);
  struct Centre { int64_t x, y; };
  Centre* centres = Scratch<Centre>(L, nc);   // index 4
  Cell* cells = Scratch<Cell>(L, nc);         // index 5
  int32_t k = 0;
  for (lua_Integer i = 1; i <= nc; ++i) {
    m.Tick();
    const Tile e = ReadEntry(L, 2, i, false, fn, "centres");
    if (!e.has) continue;
    centres[k] = Centre{e.x, e.y};
    cells[k] = Cell{FloorDiv(e.x, s), FloorDiv(e.y, s), k};
    ++k;
  }
  std::sort(cells, cells + k, CellLess);

  lua_newtable(L);   // index 6: the answer
  const lua_Integer nu = RawLen(L, 1);
  lua_Integer out = 0;
  for (lua_Integer j = 1; j <= nu; ++j) {
    m.Tick();
    const Tile u = ReadEntry(L, 1, j, false, fn, "units");
    if (!u.has || (k == 0)) continue;
    const int64_t cx = FloorDiv(u.x, s), cy = FloorDiv(u.y, s);
    bool hit = false;
    for (int64_t gx = cx - 1; (gx <= cx + 1) && !hit; ++gx) {
      for (int64_t gy = cy - 1; (gy <= cy + 1) && !hit; ++gy) {
        m.Tick();
        const Cell *first, *last;
        CellRange(cells, k, gx, gy, &first, &last);
        for (const Cell* c = first; (c != last) && !hit; ++c) {
          m.Tick();
          const int64_t dx = u.x - centres[c->k].x, dy = u.y - centres[c->k].y;
          hit = (dx * dx + dy * dy) <= r2;
        }
      }
    }
    if (hit) {
      lua_rawgeti(L, 1, j);
      lua_rawseti(L, 6, ++out);
    }
  }
  return 1;
}

// game.nearest_each(points, units) -> nearest, d2: two lists as long as `points`: the entry of `units` nearest each
// point and its squared distance, or false and false when the point or every unit has no tile. A tie goes to the
// lowest id, then to the earlier entry of `units`; every entry of `units` with a tile needs a whole-number id.
// Units go in a grid of 8-tile cells searched in rings round the point's cell: a unit beyond ring r is more than r*8
// tiles away on one axis, so once the best is within that no unit further out can match it.
int NearestEach(lua_State* L) {
  constexpr const char* fn = "game.nearest_each";
  luaL_checktype(L, 1, LUA_TTABLE);
  luaL_checktype(L, 2, LUA_TTABLE);
  lua_settop(L, 2);
  luaL_checkstack(L, 8, nullptr);
  Meter m{L};
  const int64_t s = kNearestCell;

  const lua_Integer nu = RawLen(L, 2);
  struct Unit { int64_t x, y, id; lua_Integer index; };
  Unit* units = Scratch<Unit>(L, nu);   // index 3, in list order
  Cell* cells = Scratch<Cell>(L, nu);   // index 4
  int32_t n = 0;
  int64_t loX = 0, hiX = 0, loY = 0, hiY = 0;
  for (lua_Integer i = 1; i <= nu; ++i) {
    m.Tick();
    const Tile e = ReadEntry(L, 2, i, true, fn, "units");
    if (!e.has) continue;
    units[n] = Unit{e.x, e.y, e.id, i};
    const Cell c{FloorDiv(e.x, s), FloorDiv(e.y, s), n};
    cells[n] = c;
    if ((n == 0) || (c.cx < loX)) loX = c.cx;
    if ((n == 0) || (c.cx > hiX)) hiX = c.cx;
    if ((n == 0) || (c.cy < loY)) loY = c.cy;
    if ((n == 0) || (c.cy > hiY)) hiY = c.cy;
    ++n;
  }
  std::sort(cells, cells + n, CellLess);

  const lua_Integer np = RawLen(L, 1);
  lua_createtable(L, static_cast<int>(std::min<lua_Integer>(np, INT32_MAX)), 0);   // index 5: nearest
  lua_createtable(L, static_cast<int>(std::min<lua_Integer>(np, INT32_MAX)), 0);   // index 6: d2
  for (lua_Integer p = 1; p <= np; ++p) {
    m.Tick();
    const Tile pt = ReadEntry(L, 1, p, false, fn, "points");
    int32_t best = -1;
    int64_t bd = 0;
    const auto consider = [&](int32_t i) {
      m.Tick();
      const int64_t dx = units[i].x - pt.x, dy = units[i].y - pt.y, d = dx * dx + dy * dy;
      if ((best < 0) || (d < bd) ||
          ((d == bd) && ((units[i].id < units[best].id) || ((units[i].id == units[best].id) && (i < best))))) {
        best = i;
        bd = d;
      }
    };
    if (pt.has && (n > 0)) {
      const int64_t cx = FloorDiv(pt.x, s), cy = FloorDiv(pt.y, s);
      const int64_t far = std::max({ cx - loX, hiX - cx, cy - loY, hiY - cy });
      int32_t seen = 0;
      for (int64_t r = 0; r <= far; ++r) {
        if ((2 * r + 1) * (2 * r + 1) > 2 * static_cast<int64_t>(n)) {
          // More cells than entries: every entry, once (the same answer).
          best = -1;
          for (int32_t i = 0; i < n; ++i) consider(i);
          break;
        }
        for (int64_t gx = cx - r; gx <= cx + r; ++gx) {
          const bool edge = (gx == cx - r) || (gx == cx + r);
          const int64_t step = edge ? 1 : 2 * r;
          for (int64_t gy = cy - r; gy <= cy + r; gy += step) {
            m.Tick();
            const Cell *first, *last;
            CellRange(cells, n, gx, gy, &first, &last);
            for (const Cell* c = first; c != last; ++c) consider(c->k);
            seen += static_cast<int32_t>(last - first);
          }
        }
        if ((best >= 0) && ((bd <= (r * s) * (r * s)) || (seen == n))) break;
      }
    }
    if (best >= 0) {
      lua_rawgeti(L, 2, units[best].index);
      lua_pushinteger(L, bd);
    } else {
      lua_pushboolean(L, 0);
      lua_pushboolean(L, 0);
    }
    lua_rawseti(L, 6, p);
    lua_rawseti(L, 5, p);
  }
  return 2;
}

}  // namespace

void RegisterListHelpers(lua_State* L, int gameIndex) {
  gameIndex = lua_absindex(L, gameIndex);
  lua_pushcfunction(L, &UnitsNear);
  lua_setfield(L, gameIndex, "units_near");
  lua_pushcfunction(L, &NearestEach);
  lua_setfield(L, gameIndex, "nearest_each");
}

}  // namespace OP2Lua
