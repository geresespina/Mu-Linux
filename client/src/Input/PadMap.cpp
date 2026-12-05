// =====================================================================
// CONTROLLER MAPPER (MEAMU Train 100, 2026-11-21) -- see PadMap.h
// for the charter. The fetch rides the system curl (present on
// macOS and on Windows 10 1803+) with its config on a temp file,
// so the account password never appears on a command line. The
// response lands in a second temp file; both are deleted the
// moment the fetch resolves. Everything runs on a detached
// thread: login never waits on the network, and the map swaps in
// atomically whenever it lands (usually before character select
// is done). Any failure at any step keeps the Default preset.
// =====================================================================

#include "Input/PadMap.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

namespace {

const char* kControlNames[PC_COUNT] = {
    "LT", "LB", "L3", "DUP", "DLEFT", "DRIGHT", "DDOWN",
    "BACK", "START",
    "RT", "RB", "Y", "X", "B", "A", "R3"
};

const char* kActionNames[PA_COUNT] = {
    "none", "dash", "teleport", "lock_toggle", "lock_pour",
    "skill1", "skill2", "skill3", "skill4", "skill5",
    "skill6", "skill7", "skill8", "skill9", "skill10",
    "pickup", "fishing", "scheme_toggle", "minimap"
};

// Train 142 (G's corrected map, locked 2026-11-28/29, built
// 2026-12-01) -- THE DEFAULT PRESET. G's correction after Train
// 138 got it wrong: the face buttons are DUAL tap/hold, not
// hold-only. Tap X = skill 3, tap Y = skill 4, tap B = skill 5,
// RB = skill 6, and the hold layer (kDefaultHoldMap below)
// carries hold X = skill 7, hold Y = skill 8, hold B = skill 9.
// L3 = Minimap and LT = Teleport (both move back from Train
// 118/138's placements: LT was minimap, D-right was teleport,
// L3/BACK/D-up carried skills 4/3/5). Skills 3..10 all stay on
// the pad: 3/4/5 tap, 6 RB, 7/8/9 hold, 10 D-down. Controls
// with no spec assignment (D-up, D-right, BACK) are PA_NONE.
// Train 143 (G's order, 2026-12-04): DASH IS REMOVED -- Teleport is
// the ONLY movement special. A, formerly PA_DASH, is PA_TELEPORT:
// Teleport is reachable on BOTH LT and A (same action, same
// hold-to-aim / release-to-land flow; Gamepad's held() checks every
// control carrying the action since this train -- see Gamepad.cpp).
// PA_DASH itself stays in the enum + name table (wire-stable ids,
// shared site contract): it has no handler anywhere, so a stale
// account map binding it fires nothing.
// NOTE (shared-contract law in PadMap.h): the site's
// DEFAULT_BINDINGS (lib/controller-map.js, VPS web tree -- not
// in this repo) still shows the T138 layout + LT=minimap; it
// must be synced to this preset (LT=teleport, L3=minimap, tap
// layer as the primary X/Y/B/RB entries) -- flagged in the
// Train 142 report, not deployed from this build.
const PadAction kDefaultMap[PC_COUNT] = {
    /* LT */ PA_TELEPORT,      // Train 142: LT = Teleport (G's correction)
    /* LB */ PA_LOCK_TOGGLE,
    /* L3 */ PA_MINIMAP,       // Train 142: L3 = Minimap (G's correction)
    /* DUP */ PA_NONE,         // Train 142: unassigned in G's spec
    /* DLEFT */ PA_FISHING,
    /* DRIGHT */ PA_NONE,      // Train 142: Teleport moved to LT
    /* DDOWN */ PA_SKILL10,
    /* BACK */ PA_NONE,        // Train 142: unassigned in G's spec
    /* START */ PA_SCHEME_TOGGLE,
    /* RT */ PA_LOCK_POUR,
    /* RB */ PA_SKILL6,
    /* Y */ PA_SKILL4,         // Train 142: tap Y = Skill 4
    /* X */ PA_SKILL3,         // Train 142: tap X = Skill 3
    /* B */ PA_SKILL5,         // Train 142: tap B = Skill 5
    /* A */ PA_TELEPORT,       // Train 143: A = Teleport too (Dash removed)
    /* R3 */ PA_PICKUP
};

// Train 142: the Default preset's HOLD layer -- the action a
// control fires when held past the tap/hold threshold (the
// state machine lives in PadButtonsTick, Gamepad.cpp). One
// action per control, PA_NONE everywhere except the face
// buttons. Cleared when an account map lands (see FetchThread).
const PadAction kDefaultHoldMap[PC_COUNT] = {
    /* LT */ PA_NONE,
    /* LB */ PA_NONE,
    /* L3 */ PA_NONE,
    /* DUP */ PA_NONE,
    /* DLEFT */ PA_NONE,
    /* DRIGHT */ PA_NONE,
    /* DDOWN */ PA_NONE,
    /* BACK */ PA_NONE,
    /* START */ PA_NONE,
    /* RT */ PA_NONE,
    /* RB */ PA_NONE,
    /* Y */ PA_SKILL8,         // Train 142: hold Y = Skill 8
    /* X */ PA_SKILL7,         // Train 142: hold X = Skill 7
    /* B */ PA_SKILL9,         // Train 142: hold B = Skill 9
    /* A */ PA_NONE,
    /* R3 */ PA_NONE
};

PadAction gActiveMap[PC_COUNT];
PadAction gActiveHoldMap[PC_COUNT];
std::once_flag gInitOnce;
std::atomic<bool> gAccountMapActive{false};
std::mutex gFetchMutex;
std::string gFetchedAccount;

void InitOnce() {
    std::memcpy(gActiveMap, kDefaultMap, sizeof(gActiveMap));
    std::memcpy(gActiveHoldMap, kDefaultHoldMap, sizeof(gActiveHoldMap));
}

int FindName(const char* const* names, int count, const std::string& s) {
    for (int i = 0; i < count; i++) {
        if (s == names[i]) return i;
    }
    return -1;
}

// Minimal extractor for the fetch response: find "bindings",
// then read its "KEY" : "value" string pairs. Anything unknown
// is ignored; a pair that would double-book an action is
// dropped (first control in contract order wins), mirroring
// the site's validator.
bool ParseBindings(const std::string& json, PadAction out[PC_COUNT]) {
    const size_t anchor = json.find("\"bindings\"");
    if (anchor == std::string::npos) return false;
    const size_t open = json.find('{', anchor);
    if (open == std::string::npos) return false;

    bool seen[PC_COUNT] = {};
    bool actionUsed[PA_COUNT] = {};
    PadAction parsed[PC_COUNT];
    for (int i = 0; i < PC_COUNT; i++) parsed[i] = PA_NONE;

    size_t p = open + 1;
    while (p < json.size()) {
        const size_t q1 = json.find('"', p);
        if (q1 == std::string::npos) break;
        const size_t q2 = json.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        const std::string key = json.substr(q1 + 1, q2 - q1 - 1);
        const size_t colon = json.find(':', q2);
        if (colon == std::string::npos) break;
        const size_t v1 = json.find('"', colon);
        if (v1 == std::string::npos) break;
        const size_t v2 = json.find('"', v1 + 1);
        if (v2 == std::string::npos) break;
        const std::string val = json.substr(v1 + 1, v2 - v1 - 1);
        p = v2 + 1;

        const int ci = FindName(kControlNames, PC_COUNT, key);
        const int ai = FindName(kActionNames, PA_COUNT, val);
        if (ci < 0 || ai < 0 || seen[ci]) continue;
        seen[ci] = true;
        if (ai != PA_NONE && actionUsed[ai]) continue; // stays none
        if (ai != PA_NONE) actionUsed[ai] = true;
        parsed[ci] = (PadAction)ai;
        if (json.find('}', p) != std::string::npos && json.find('"', p) > json.find('}', p)) break;
    }

    bool any = false;
    for (int i = 0; i < PC_COUNT; i++) any = any || seen[i];
    if (!any) return false;
    std::memcpy(out, parsed, sizeof(parsed));
    return true;
}

std::string JsonEscape(const char* s) {
    std::string out;
    for (const char* p = s; *p; p++) {
        if (*p == '"' || *p == '\\') { out += '\\'; out += *p; }
        else if ((unsigned char)*p >= 0x20) out += *p;
    }
    return out;
}

void FetchThread(std::string account, std::string password) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec);
    if (ec) return;
    const std::string tag = std::to_string((unsigned long long)
        std::hash<std::string>{}(account) & 0xFFFFFF);
    const fs::path cfgPath = dir / ("meamu-padmap-" + tag + ".cfg");
    const fs::path outPath = dir / ("meamu-padmap-" + tag + ".json");

    {
        std::ofstream cfg(cfgPath, std::ios::trunc);
        if (!cfg) return;
        cfg << "url = \"https://meamu.ca/api/controller-map/fetch\"\n";
        cfg << "header = \"Content-Type: application/json\"\n";
        cfg << "data = \"{\\\"account\\\":\\\"" << JsonEscape(account.c_str())
            << "\\\",\\\"password\\\":\\\"" << JsonEscape(password.c_str()) << "\\\"}\"\n";
        cfg << "output = \"" << outPath.string() << "\"\n";
        cfg << "silent\nmax-time = 8\n";
    }

    std::string cmd = "curl -s -K \"";
    cmd += cfgPath.string();
    cmd += "\"";
#ifdef _WIN32
    FILE* pipe = _popen(cmd.c_str(), "r");
#else
    FILE* pipe = popen(cmd.c_str(), "r");
#endif
    if (pipe) {
#ifdef _WIN32
        _pclose(pipe);
#else
        pclose(pipe);
#endif
    }
    fs::remove(cfgPath, ec);

    std::ifstream in(outPath);
    if (in) {
        std::stringstream ss;
        ss << in.rdbuf();
        in.close();
        PadAction parsed[PC_COUNT];
        if (ParseBindings(ss.str(), parsed)) {
            std::lock_guard<std::mutex> lock(gFetchMutex);
            std::memcpy(gActiveMap, parsed, sizeof(gActiveMap));
            // Train 142: the account contract is one action per
            // control -- the Default's hold layer does not carry
            // over it, or a remapped X would fire the Default's
            // hold skill over the player's own binding.
            for (int i = 0; i < PC_COUNT; i++) gActiveHoldMap[i] = PA_NONE;
            gAccountMapActive = true;
        }
    }
    fs::remove(outPath, ec);
}

} // namespace

PadAction PadMap_ActionFor(int control) {
    std::call_once(gInitOnce, InitOnce);
    if (control < 0 || control >= PC_COUNT) return PA_NONE;
    return gActiveMap[control];
}

PadAction PadMap_HoldActionFor(int control) {
    std::call_once(gInitOnce, InitOnce);
    if (control < 0 || control >= PC_COUNT) return PA_NONE;
    return gActiveHoldMap[control];
}

int PadMap_ControlFor(int action) {
    std::call_once(gInitOnce, InitOnce);
    if (action <= PA_NONE || action >= PA_COUNT) return -1;
    for (int i = 0; i < PC_COUNT; i++) {
        if (gActiveMap[i] == action) return i;
    }
    return -1;
}

bool PadMap_AccountMapActive() {
    return gAccountMapActive.load();
}

void PadMap_OnLogin(const char* account, const char* password) {
    if (!account || !*account || !password) return;
    {
        std::lock_guard<std::mutex> lock(gFetchMutex);
        if (gFetchedAccount == account) return; // once per account per run
        gFetchedAccount = account;
    }
    std::thread(FetchThread, std::string(account), std::string(password)).detach();
}
