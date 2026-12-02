// Debugging: start one of the game's cutscenes (ST_CUTSCENE=d04_01, or its index 0-42).
//
// The game's cutscenes are /Event/<name>.bin, played by overlay 88. Overlay 0 holds their table (Europe rev 0:
// 0x020AF780, 43 entries of 0x1C bytes, read by func 0x020A782C):
//   +0x00 char* name ("d00_01" .. "d26_01")
//   +0x04 u8 scene, room, entrance, cutscene     where it plays (scene 0x50: the cutscene stage)
//   +0x08 u8 scene, room, entrance, next         where the game goes after it; next = the cutscene that follows
//                                                 (43: none), so a chain (d04_01 -> d04_05) plays through by itself
//   +0x10 u16 adventure flag                      set once seen (0x400: none)
// 0x02070BD0 (mgr, index, fade) plays one: it gives up if the flag is set, else asks the scene manager
// (0x02071000: *(mgr + 0x58), a 20-byte destination, fade 7 or 10) to go to the place in +0x04. The script command
// that starts one by dungeon and number (0x02067058) finds it by name (0x020A7840, "d%02d_%02d"). This does what
// 0x02070BD0 does without the flag test, at the first field update (st_pad_field).
//
// One after another: ST_CUTSCENE=all (from d02_01: d00_01 is the new game's opening) or ST_CUTSCENE=d04_01+ (from
// that one). Each chain's first cutscene is asked for (one some earlier cutscene leads to is played by the game itself, as the chain goes on); the
// next chain once Link has been free on the field for a second, at least 5 seconds after the last request. Once one
// is asked for, the dialogues skip themselves (main.cpp: a tap and A by turns while Link is not free).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "ntr/runtime.hpp"
#include "st_hooks.hpp"

namespace {

constexpr int kCount = 43;
constexpr uint32_t kEntrySize = 0x1C;

// Europe, revision 0 (the only release these were read from).
constexpr uint32_t kEurTable = 0x020AF780;    // the cutscene table (overlay 0)
constexpr uint32_t kEurRequest = 0x02071000;  // the scene manager's change of scene
constexpr uint32_t kEurMgr = 0x027E09A4;      // the game manager's pointer (its + 0x58: the scene manager)

int g_pending = -2;      // the cutscene to ask for; -2: ST_CUTSCENE not read yet; -1: none
bool g_sequence = false;  // all of them, from g_pending on
uint64_t g_asked_at = 0;  // the frame of the last request (st::pad_frame)
int g_free_run = 0;       // field updates in a row with Link free, since that request
uint64_t g_last_free = 0;

int find(NtrCpu* c, const char* v) {
    char* end = nullptr;
    const long n = std::strtol(v, &end, 10);
    if (end != v && *end == 0) return n >= 0 && n < kCount ? int(n) : -1;
    for (int i = 0; i < kCount; i++) {  // by name
        const uint32_t name = ntr_rd32(c, kEurTable + i * kEntrySize);
        char s[8] = {};
        for (int k = 0; k < 7; k++) s[k] = char(ntr_rd8(c, name + k));
        if (std::strcmp(s, v) == 0) return i;
    }
    std::fprintf(stderr, "[cutscene] no cutscene named %s\n", v);
    return -1;
}

int wanted(NtrCpu* c) {
    const char* v = std::getenv("ST_CUTSCENE");
    if (!v || !*v) return -1;
    std::string s = v;
    if (s == "all") return g_sequence = true, 1;
    if (s.back() == '+') g_sequence = true, s.pop_back();
    const int i = find(c, s.c_str());
    if (i == 0) {  // (the new game's opening: the title screen starts it, 0x020707A8 from overlay 25, not a change
                   // of scene; asked for in a game under way it leaves a black screen)
        std::fprintf(stderr, "[cutscene] d00_01 plays only in a new game\n");
        return g_sequence ? 1 : -1;
    }
    return i;
}

// Whether cutscene i starts a chain: no earlier one leads to it (the game plays those itself).
bool chain_start(NtrCpu* c, int i) {
    for (int j = 0; j < i; j++)
        if (ntr_rd8(c, kEurTable + j * kEntrySize + 11) == i) return false;
    return true;
}

std::string name_of(NtrCpu* c, int i) {
    const uint32_t name = ntr_rd32(c, kEurTable + i * kEntrySize);
    std::string s;
    for (int k = 0; k < 7; k++)
        if (const char ch = char(ntr_rd8(c, name + k))) s += ch;
        else break;
    return s;
}

// Asks the scene manager for cutscene i (as 0x02070BD0 does); false if it is busy.
bool request(NtrCpu* c, int i) {
    const uint32_t mgr = ntr_rd32(c, kEurMgr);
    if (mgr - 0x02000000u >= 0x400000u) return false;
    const uint32_t scenes = ntr_rd32(c, mgr + 0x58);
    if (scenes - 0x02000000u >= 0x400000u) return false;
    const uint32_t e = kEurTable + uint32_t(i) * kEntrySize;
    uint32_t saved[16];
    std::memcpy(saved, c->r, sizeof saved);
    c->r[13] = (saved[13] - 64) & ~7u;
    const uint32_t d = c->r[13];
    for (int k = 0; k < 20; k += 4) ntr_wr32(c, d + k, 0);
    ntr_wr32(c, d + 0x00, ntr_rd8(c, e + 4));    // scene
    ntr_wr8(c, d + 0x0A, ntr_rd8(c, e + 5));     // room
    ntr_wr8(c, d + 0x0B, ntr_rd8(c, e + 6));     // entrance
    ntr_wr8(c, d + 0x0C, 1);
    ntr_wr8(c, d + 0x0E, ntr_rd8(c, e + 7));     // the cutscene
    c->r[0] = scenes, c->r[1] = d, c->r[2] = 7;  // (fade 7, as 0x02070BD0 with r2 = 0)
    ntr_call(c, kEurRequest);
    const uint32_t ok = c->r[0];
    std::memcpy(c->r, saved, sizeof saved);
    if (ok)
        std::fprintf(stderr, "[cutscene] %d %s: scene 0x%02X room %u requested\n", i, name_of(c, i).c_str(),
                     ntr_rd8(c, e + 4), ntr_rd8(c, e + 5));
    return ok != 0;
}

}  // namespace

namespace st {

bool cutscene_autoskip() {
    static const bool off = std::getenv("ST_CUTSCENE_NOSKIP") != nullptr;  // (to compare: the dialogues wait)
    return g_asked_at != 0 && !off;
}

void cutscene_field(NtrCpu* c, bool link_free) {
    if (g_pending == -1) return;
    if (addresses().camera_planes != 0x020764C0) {  // (Europe rev 0's: the table is not known for the others)
        if (g_pending == -2 && std::getenv("ST_CUTSCENE")) std::fprintf(stderr, "[cutscene] Europe rev 0 only\n");
        g_pending = -1;
        return;
    }
    if (g_pending == -2) {
        g_pending = wanted(c);
        if (g_pending < 0) return;
    } else if (g_asked_at) {  // (in a sequence: wait for the last chain to end)
        const uint64_t now = pad_frame();
        if (now < g_asked_at + 300) return;
        g_free_run = link_free && now <= g_last_free + 2 ? g_free_run + 1 : link_free ? 1 : 0;
        g_last_free = now;
        if (g_free_run < 60) return;
    }
    if (!request(c, g_pending)) return;  // (a change of scene under way: again at the next field update)
    g_asked_at = pad_frame(), g_free_run = 0;
    if (!g_sequence) {
        g_pending = -1;
        return;
    }
    do g_pending++;
    while (g_pending < kCount && !chain_start(c, g_pending));
    if (g_pending >= kCount) std::fprintf(stderr, "[cutscene] last chain\n"), g_pending = -1;
}

}  // namespace st
