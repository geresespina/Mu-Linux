// ActionMove.cpp — MEAMU Train 13 (2026-11-19): the ACTION control
// scheme. See ActionMove.h for the full design. In short:
//
//   * Scheme state is CUserSettings' ([Controls] Scheme, persisted);
//     this module caches it, flips it on F5, and drives only in ACTION.
//   * WASD/arrows steer through a virtual cursor parked on the ground
//     point 2 tiles ahead in the held direction + a held virtual left
//     button (the NavMove/KbPlay rails): the game's hold-to-move issues
//     the steps. The direction is CAMERA-RELATIVE by construction: the
//     8 world octants around the hero are projected to screen with the
//     live camera (Camera_ProjectWorldToScreen) every tick and the one
//     whose screen direction best matches the held keys wins — rotate
//     the camera (F10 3D view) and W follows the view.
//   * The hero faces the movement octant while driving.
//   * The player's own mouse is AIM: if the real cursor has moved away
//     from this module's parked point, parking yields for a grace beat
//     so hover targeting (SelectedCharacter) stays the player's.
//   * Double-tap a direction (<= 300 ms release->press, first tap
//     <= 350 ms) = DASH request to the server; the tap's walk step is
//     suppressed for the rest of that press. Server-executed only.
//   * TryBlinkEngage(): the shared blink-engage hook (both schemes).

#include "stdafx.h"
#include "Input/ActionMove.h"
#include "Config/UserSettings.h"  // gUserSettings ([Controls] Scheme)
#include "Input/Gamepad.h"        // Gamepad_IsDriving (mutual yield)
#include "Platform/IInput.h"      // Platform::InputEvent, GetInput
#include "Core/Window.h"          // gWindow
#include "Entity/EntityTypes.h"   // CHARACTER, CHARACTER_STRIDE
#include "Entity/EntityName.h"    // EntityName::Get
#include "functions.h"            // Camera_ProjectWorldToScreen, CreateAngle
#include "Net/Net.h"              // gNetwork
#include "Render/ActionCamera.h"  // Train 15: strafe facing law (gActionCamera)
#include "Input/ActionJump.h"     // Train 29: air-dash glide / teleport air-cancel (gActionJump)
#include "Game/NinjaRun.h"        // Train 37: pure-dash burst window (gDashBurstEndMs)
#include "Input/KbPlay.h"         // Train 31: latch release on scheme flip (KbPlay_ClearAttackLatch)
#include "Input/TargetLock.h"     // Train 91: TargetLock_FollowHeld (the RT pour gate)
#include <SDL3/SDL.h>             // SDL_GetTicks
#include "Net/MoveMarkers.h"        // MEAMU Train 63: teleport vanish kick
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

extern "C" void DbgLogPublic(const char* msg);
extern void __cdecl SetPlayerStop(CHARACTER*);   // Entity/Character_Motion.cpp

namespace Platform {
void DeliverSDLInput(const InputEvent& event);   // SDLWindow.cpp
unsigned RealInputSerial();                      // SDLInput.cpp
}

// MEAMU Train 92: global forward declaration (definition beside
// ActionMove_OnTeleportLanded, global scope).
bool ActionMove_TryBufferTeleport(unsigned char mode, unsigned char b5,
                                  unsigned char b6, bool airDash);

namespace {

// ── Tuning ───────────────────────────────────────────────────────────────────
constexpr int   kSchemeVk     = 0xC0;   // VK_OEM_3 — the GRAVE/backtick
                                        // key, scheme flip (G's pick,
                                        // Train 13 amendment 4). Census:
                                        // NO KeyHeld/KeyState consumer of
                                        // 0xC0 exists anywhere in the tree
                                        // (every other 0xC0 hit is a data
                                        // offset, model/sound id or packet
                                        // byte), and Win32 delivers it
                                        // natively as VK_OEM_3. The SDL
                                        // mapper did not route the key at
                                        // all (VirtualKey had no GRAVE
                                        // case -> 0); Train 13 adds that
                                        // one case in SDLInput.cpp. (F5
                                        // was the interim pick and stays
                                        // free/unbound: one key, one job.)
constexpr float kNavRadius    = 0.22f;  // of min(winW, winH), as NavMove
constexpr int   kStepTiles    = 2;      // lookahead the cursor parks at
constexpr unsigned kDashWindowMs = 300; // release -> second press
constexpr unsigned kDashBurstMs  = 380; // Train 37: pure-dash burst window
constexpr unsigned kTapMaxMs     = 350; // longest first press still a tap
constexpr unsigned kAimGraceMs   = 500; // park yield after the player
                                        // moves the real mouse

// ── Bounce 13 dash wire — LIVE (Train 15 integration) ────────────────────────
// Authoritative spec: builds/bounce13-dash-2026-11-19/DASH-WIRE.md.
// One C1 frame, 7 bytes: [C1][07][F3][FD][mode][b5][b6] — head 0xF3,
// subcode 0xFD (census-proven free both directions; the F3 wildcard in
// HackPacketCheck.txt passes it with no data change).
//   mode 0 (direction):     b5 = engine Dir 0..7, b6 = 0
//   mode 1 (dash-to-target): b5/b6 = target server index HB/LB
// The GS answers with the stock teleport notification (C3 1C) on success
// and silence on refusal; the client falls back to walking (blink) or
// simply does not move (direction dash). NO cooldown, no mana, all classes.
constexpr unsigned char kDashHead = 0xF3;
constexpr unsigned char kDashSub  = 0xFD;
constexpr unsigned char kDashModeDirection = 0;
constexpr unsigned char kDashModeTarget    = 1;
constexpr unsigned char kDashModeClickTp   = 2;   // Train 17 (Feature 3):
                                        // double-click ground teleport --
                                        // b5 = landing tile X, b6 = tile Y
                                        // (map coords, one byte each).
constexpr int   kClickTpRangeTiles = 8; // clamp ceiling for mode 2 = the
                                        // GS dash MaxRange (Dash.txt,
                                        // Bounce 13). G's clamp rule: a
                                        // click beyond range lands at the
                                        // furthest tile of the range along
                                        // the hero->click line.

// ── State ────────────────────────────────────────────────────────────────────
bool          gInit       = false;
ControlScheme gScheme     = ControlScheme::Classic;
bool          gGravePrev  = false;
unsigned      gFlipSerial = 0;   // ++ on every flip (Train 14 hook)

bool  gBtnDown   = false;               // this module's virtual LMB state
float gParkX = 0.0f, gParkY = 0.0f;     // last parked cursor (window px)
bool  gParkValid = false;
unsigned gAimYieldT = 0;                // last time the player took the mouse

// Double-tap tracking, per direction slot (0=fwd 1=back 2=left 3=right;
// each slot is fed by its WASD key AND its arrow key).
struct TapSlot {
    bool     held       = false;
    unsigned pressT     = 0;   // when the current press began
    unsigned releaseT   = 0;   // when the last tap ended
    unsigned pressDur   = 0;   // how long that tap was held
    bool     consumed   = false;  // this press became a dash: no walk
};
TapSlot gTaps[4];
constexpr int kSlotVk[4][2] = { { 0x57, 38 },   // W / Up
                                { 0x53, 40 },   // S / Down
                                { 0x41, 37 },   // A / Left
                                { 0x44, 39 } }; // D / Right

int gBlinkKey = -1;   // network Key of the target already blink-attempted

void ActLog(const char* fmt, ...)
{
    char buf[256];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    DbgLogPublic(buf);
    fprintf(stderr, "%s\n", buf);
    fflush(stderr);
}

void Say(const char* fmt, ...)
{
    char buf[160];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    UIChatLogWindow_AddText(nullptr, buf, 1);
    ActLog("ACTION: %s", buf);
}

void SendMouse(Platform::InputEventType type, float x, float y)
{
    Platform::InputEvent ev{};
    ev.type = type;
    ev.x = (int)lroundf(x);
    ev.y = (int)lroundf(y);
    Platform::DeliverSDLInput(ev);
}

void SetButton(bool down)
{
    if (down == gBtnDown) return;
    gBtnDown = down;
    SendMouse(down ? Platform::InputEventType::LeftDown
                   : Platform::InputEventType::LeftUp, gParkX, gParkY);
}

void ParkCursor(float x, float y)
{
    gParkX = x; gParkY = y; gParkValid = true;
    SendMouse(Platform::InputEventType::MouseMove, x, y);
}

void ReleaseDrive()
{
    SetButton(false);
    gParkValid = false;
}

bool KeyHeld(int vk)
{
    return ((unsigned short)Platform::GetInput().KeyState(vk) & 0x8000) != 0;
}

CHARACTER* HeroC() { return (CHARACTER*)(uintptr_t)Hero; }

CHARACTER* EntryAt(int idx)
{
    return (CHARACTER*)((char*)(uintptr_t)CharactersClient + idx * CHARACTER_STRIDE);
}

int Cheb(CHARACTER* a, CHARACTER* b)
{
    const int dx = std::abs((int)a->PositionX - (int)b->PositionX);
    const int dy = std::abs((int)a->PositionY - (int)b->PositionY);
    return dx > dy ? dx : dy;
}

bool HeroDead() { return Hero != 0 && HeroC()->Dead != 0; }

// The drive's gates: in-world, hero present, chat/text input closed, no
// error modal, hero alive. (The scheme flip has its own, looser gate:
// it must also work standing still with panels closed only.)
bool DriveGates()
{
    return SceneFlag == 5 && Hero != 0 && CharactersClient != 0 &&
           InputEnable == 0 && DAT_083a7c24 == 0 && !HeroDead();
}

// ── Dash brake (MEAMU Train 16, Fix 4 — GunZ rule: dash is an INSTANT
// verb; G's playtest: "runs a few steps first, THEN teleports") ────────
// Armed by SendDashRequest (the one choke point BOTH dash kinds pass
// through) BEFORE the packet goes out, right after ReleaseDrive() has
// killed this module's virtual hold: stop-then-send, never
// send-then-stop. While armed, every synthetic movement source stays
// off: this module's drive (ActionMove_Tick checks it), NavMove's
// arrow/follow drives and Player_InputTick's walk-in move packet (both
// read ActionMove_DashBraking()). The brake clears when:
//   * the hero's tile changes (the teleport landed — with every drive
//     off, nothing of ours can move him first), or
//   * a FRESH direction press edge arrives (the player's new input
//     takes control back; DashScan clears it), or
//   * kDashBrakeMs lapses — the GS refuses SILENTLY (no negative ack on
//     the wire), so without a timeout a refused dash would wedge
//     movement until re-press; on lapse the callers' walk-in fallback
//     resumes exactly as Train 13 designed it.
constexpr unsigned kDashBrakeMs = 600;
bool     gBrakeActive  = false;
unsigned gBrakeArmedMs = 0;
int      gBrakeTileX   = 0;
int      gBrakeTileY   = 0;

// ── Dash glide (MEAMU Train 95, G's report: "dash looks like
// a teleport") ───────────────────────────────────────────────────────
// The server answers a dash with the Teleport machinery, so the
// landing handler snaps the hero to the end tile -- on screen a
// dash and a teleport were the same vanish/reappear. The client is
// the only side that knows which verb it sent, so it remembers
// the wire mode + the hero's render position at send time; when
// a DASH (mode 0) landing arrives promptly, the logical tile
// still adopts the server's tile instantly (sync law untouched)
// but the RENDERED body glides from the send position to the
// landing tile at ~33 tiles/s, facing the travel direction --
// visibly travelling every in-between tile, GunZ-style. Teleport
// (modes 1/2) keeps the pure vanish/reappear.
unsigned char gWireMode    = 0xFF;   // mode of the last F3 FD frame sent
unsigned      gWireSentMs  = 0;
float         gWireFromPos[3] = { 0.0f, 0.0f, 0.0f };
bool          gGlideActive = false;
float         gGlideFrom[3] = { 0.0f, 0.0f, 0.0f };
float         gGlideTo[3]   = { 0.0f, 0.0f, 0.0f };
unsigned      gGlideStartMs = 0;
unsigned      gGlideDurMs   = 0;

void ArmDashBrake(unsigned now)
{
    gBrakeActive  = true;
    gBrakeArmedMs = now;
    if (Hero != 0) {
        gBrakeTileX = (int)HeroC()->PositionX;
        gBrakeTileY = (int)HeroC()->PositionY;
    }
}

// Lazy evaluation: correct no matter which module asks first in a frame.
bool DashBrakeActive(unsigned now)
{
    if (!gBrakeActive) return false;
    if (Hero != 0) {
        CHARACTER* hero = HeroC();
        const int dx = std::abs((int)hero->PositionX - gBrakeTileX);
        const int dy = std::abs((int)hero->PositionY - gBrakeTileY);
        if ((dx > dy ? dx : dy) >= 1) { gBrakeActive = false; return false; }  // landed
    }
    if ((int)(now - gBrakeArmedMs) > (int)kDashBrakeMs) { gBrakeActive = false; return false; }
    return true;
}

// ── Direct drive (MEAMU Train 17 — bugs #5/#6: strafe/backpedal dead) ──────
// While the Action Camera is POINTER-LOCKED, the park-and-hold drive
// can never move the hero: Input_OnEvent's MouseMove case
// (Input_WndProc.cpp) consumes every MouseMove as a camera look delta
// when PointerLocked() and never writes the cursor globals, and
// CActionCamera::Update() pins those globals to screen centre every
// sim step. Player_ProcessInput's ground branch therefore raycasts the
// SAME centre tile for every key — the tile along the camera forward —
// so only "forward" ever produced steps (W looked fine by coincidence;
// A/D/S routed forward too). The octant selection was never broken;
// its output channel was.
//
// Fix: while locked, this module issues the move ITSELF, with the exact
// tail Player_InputTick's ground-click branch uses — Path_FindRoute
// into the hero's own path buffer, MovementType = 0,
// Combat_SendMovePathPacket — aimed at the tile kStepTiles ahead in
// the chosen octant. The virtual button stays UP while locked, so the
// input tick cannot interleave centre routes. Re-issue mirrors
// hold-to-move: on octant change, when the current route runs out
// (Movement == 0), or on a 200 ms refresh once the target tile has
// shifted with the hero; a 1-tile FindRoute fallback covers a blocked
// 2-tile target, and no route at all = the hero stops, exactly like
// clicking into a wall. GS pacing is unchanged (steps pace on
// MoveSpeed server-side; one path packet per re-route, like a click).
constexpr unsigned kDirectRefreshMs = 200;
int      gDirectOx = 0, gDirectOy = 0;     // last issued octant
int      gDirectTx = -1, gDirectTy = -1;   // last issued target tile
unsigned gDirectIssueT = 0;                // last issue / failed attempt
bool     gDirectValid = false;

void ResetDirectDrive()
{
    gDirectValid = false;
    gDirectTx = gDirectTy = -1;
}


// MEAMU Train 27: cancel the hero's issued path — the actual stop.
// Releasing the virtual button never cancelled the route the engine
// was already walking (the follower consumes CHARACTER::PathNum/
// PathX/PathY), so on keyup he kept running to the last issued tile:
// G's "why does it auto run?" — this is the cancel his release means.
void CancelHeroMovement()
{
    CHARACTER* hero = HeroC();
    if (!hero) return;
    hero->PathNum = 0;
    hero->PathCurrent = 0;
    hero->Movement = 0;
    SetPlayerStop(hero);
}

// ReleaseDrive + forget the direct-drive route state + (Train 27)
// cancel the walked path when a drive was actually live. Every
// Action-context early-out funnels here (no-keys, gates lost, dash
// brake); the CLASSIC early-out below uses the plain release instead,
// so Classic's click-to-move completion is untouched.
void StopDrive()
{
    CHARACTER* hero = HeroC();
    const bool wasDriving = gBtnDown || gDirectTx != -1
        || (hero && hero->PathNum > 0);
    ReleaseDrive();
    ResetDirectDrive();
    if (wasDriving) CancelHeroMovement();
}

void DirectDriveIssue(int ox, int oy, unsigned now)
{
    ActionMove_UnstickIfTrapped(now);   // MEAMU Train 141
    CHARACTER* hero = HeroC();
    const int hx = (int)hero->PositionX;
    const int hy = (int)hero->PositionY;
    if (hero->Movement != 0) {
        // Click-branch parity gate (Player_InputTick IDA gates): while
        // walking, only re-route when the cached route start is still
        // within 2 tiles of the hero's real position.
        const int rx = (int)(hero->Object.Position[0] * 0.01f);
        const int ry = (int)(hero->Object.Position[1] * 0.01f);
        if (std::abs(hx - rx) >= 2 || std::abs(hy - ry) >= 2) return;
    }
    // MEAMU Train 28 (fluid drive): the direct drive routes ONE tile
    // ahead, not kStepTiles — a shorter rolling route keeps the
    // re-route parity gate above from ever refusing a turn mid-route,
    // so a direction change bites within a tile. (The park drive's
    // cursor lookahead keeps kStepTiles; it is a different animal.)
    const int tx = hx + ox;
    const int ty = hy + oy;
    const bool octChanged = !gDirectValid || ox != gDirectOx || oy != gDirectOy;
    if (!octChanged && (int)(now - gDirectIssueT) < (int)kDirectRefreshMs
        && hero->Movement != 0)
        return;   // same octant, just issued, route still walking
                  // (Train 28: a drained route re-issues at once —
                  // the 200 ms cap must never stall a held direction)
    if (!octChanged && hero->Movement != 0 && tx == gDirectTx && ty == gDirectTy)
        return;   // already walking a route to this exact target
    unsigned char* pathBuf =
        (unsigned char*)((uintptr_t)hero + EntityOffset(0x354));
    unsigned int ok = Path_FindRoute(hx, hy, tx, ty, pathBuf, 0.0f);
    int usedTx = tx, usedTy = ty;
    if ((char)ok == '\0') {
        usedTx = hx + ox; usedTy = hy + oy;   // 1-tile fallback
        ok = Path_FindRoute(hx, hy, usedTx, usedTy, pathBuf, 0.0f);
    }
    gDirectOx = ox; gDirectOy = oy;
    gDirectTx = usedTx; gDirectTy = usedTy;
    gDirectIssueT = now;
    gDirectValid = true;
    if ((char)ok == '\0') return;             // wall: no route, hero stops
    hero->MovementType = 0;
    Combat_SendMovePathPacket(hero, AsObject((uintptr_t)hero));
}

// ── Dash / blink wire (LIVE — DASH-WIRE.md) ──────────────────────────────────
// Emits exactly: C1 07 F3 FD <mode> <b5> <b6>. For mode 1, keyOrDir is the
// target's server object index (CHARACTER.Key, the viewport/attack-packet
// index) split MAKE_NUMBERW-style: b5 = HB, b6 = LB. For mode 0, keyOrDir
// is the engine Dir byte (see OctantOf) and b6 = 0.
// The ONE choke point every dash frame passes through (modes 0/1 via
// SendDashRequest below, mode 2 via ActionMove_TeleportToPoint).
bool EmitDashFrame(unsigned char mode, BYTE b5, BYTE b6, const char* label)
{
    // MEAMU Train 16 (Fix 4): STOP-THEN-SEND. Kill this module's movement
    // output and arm the dash brake BEFORE the request leaves, so no
    // step can be issued from the fire frame until the teleport lands.
    // (The shipped order sent first and let the tick sort it out after;
    // a second held direction kept the drive alive for the whole round
    // trip — the run-up G felt.)
    ReleaseDrive();
    ArmDashBrake((unsigned)SDL_GetTicks());
    // Train 95: remember the verb + where the body was when it
    // was sent, so the landing can glide a dash (and only a dash).
    gWireMode   = mode;
    gWireSentMs = (unsigned)SDL_GetTicks();
    if (Hero) {
        gWireFromPos[0] = HeroC()->Object.Position[0];
        gWireFromPos[1] = HeroC()->Object.Position[1];
        gWireFromPos[2] = HeroC()->Object.Position[2];
    }
    const BYTE pkt[7] = { 0xC1, 0x07, kDashHead, kDashSub, mode, b5, b6 };
    gNetwork.SendC1(pkt, sizeof(pkt));
    Combat_NoteTeleportSent();   // Train 89: the wire teleport opens the round-trip gate
    ActLog("ACTION-WIRE: %s sent — C1 07 F3 FD %02X %02X %02X",
           label, (unsigned)mode, (unsigned)b5, (unsigned)b6);
    return true;
}

bool SendDashRequest(unsigned char mode, int keyOrDir)
{
    BYTE b5, b6;
    if (mode == kDashModeTarget) {
        b5 = (BYTE)((keyOrDir >> 8) & 0xFF);   // target index HB
        b6 = (BYTE)(keyOrDir & 0xFF);          // target index LB
    } else {
        b5 = (BYTE)(keyOrDir & 0xFF);          // engine Dir 0..7
        b6 = 0;
    }
    // MEAMU Train 92: a dash pressed mid-flight is buffered and
    // fired at the landing -- the server drops FD frames sent while
    // a teleport is in progress, which ate chained dashes.
    if (mode == 0 && ActionMove_TryBufferTeleport(mode, b5, b6, true)) {
        ActLog("ACTION: dash buffered (teleport in flight)");
        return true;
    }
    const bool sent = EmitDashFrame(mode, b5, b6,
        mode == kDashModeTarget ? "blink-to-target" : "dash");
    // MEAMU Train 29: a direction dash in the air becomes an air-dash
    // (the jump converts to a glide; chains refresh it). A blink is a
    // teleport-class arrival — the air state ends.
    if (sent) {
        if (mode == kDashModeTarget) gActionJump.CancelAir();
        else gActionJump.OnAirDash();
    }
    return sent;
}

// World octant of a tile delta, in the ENGINE's Dir numbering — the value
// that, assigned to lpObj->Dir, faces the character that way (DASH-WIRE.md,
// Bounce 13; precedent CustomTrain.cpp kSparDirX/Y). Train 15 VERIFIED this
// table against the wire spec line by line: Train 13's draft table was the
// same cycle rotated one step (its 0 = (0,+1)); the engine's 0 = (−1,+1),
// so every value here is the draft's +1 mod 8. Table (dx,dy) -> Dir:
//   (−1,+1)=0  (0,+1)=1  (+1,+1)=2  (+1,0)=3
//   (+1,−1)=4  (0,−1)=5  (−1,−1)=6  (−1,0)=7
// NOTE: Movement.h's Entity_GetDirCode is a declared-but-never-defined
// decompile stub (and returns an FPU angle code, not an octant) — the
// engine's real, defined angle helper is CreateAngle (functions.h), used
// for the facing write in the drive. OctantOf's only other consumer is
// the drive's best-octant validity check (>= 0), which is numbering-blind.
int OctantOf(int dx, int dy)
{
    if (dx < 0  && dy > 0)  return 0;
    if (dx == 0 && dy > 0)  return 1;
    if (dx > 0  && dy > 0)  return 2;
    if (dx > 0  && dy == 0) return 3;
    if (dx > 0  && dy < 0)  return 4;
    if (dx == 0 && dy < 0)  return 5;
    if (dx < 0  && dy < 0)  return 6;
    return 7;   // dx<0, dy==0
}

// MEAMU Train 90: screen-vector -> world Dir byte, using the drive's
// own projection method (project the 8 world steps to screen, pick
// by dot) -- the dash goes exactly where the drive would walk.
static int DashDirFromScreenVec(int sx, int sy)
{
    if (!Hero || (sx == 0 && sy == 0)) return -1;
    CHARACTER* hero = HeroC();
    const float hx = hero->Object.Position[0];
    const float hy = hero->Object.Position[1];
    int hsx = 0, hsy = 0;
    Camera_ProjectWorldToScreen((float*)hero->Object.Position, &hsx, &hsy);
    const float wl = sqrtf((float)(sx * sx + sy * sy));
    const float wx = sx / wl, wy = sy / wl;
    int bestOct = -1; float bestDot = -2.0f;
    for (int oy = -1; oy <= 1; ++oy)
        for (int ox = -1; ox <= 1; ++ox) {
            if (ox == 0 && oy == 0) continue;
            float wp[3] = { hx + (float)ox * 100.0f, hy + (float)oy * 100.0f,
                            hero->Object.Position[2] };
            int px = 0, py = 0;
            Camera_ProjectWorldToScreen(wp, &px, &py);
            const float dx = (float)(px - hsx), dy = (float)(py - hsy);
            const float len = sqrtf(dx * dx + dy * dy);
            if (len < 1.0f) continue;
            const float dot = (dx / len) * wx + (dy / len) * wy;
            if (dot > bestDot) { bestDot = dot; bestOct = OctantOf(ox, oy); }
        }
    return (bestOct >= 0 && bestDot > 0.3f) ? bestOct : -1;
}

// Classic fallback: dash along the hero's facing (the yaw convention
// the LT sweep used: forward = (sin, cos) of 180 - Angle[2]).
static int DashDirFromFacing()
{
    if (!Hero) return -1;
    CHARACTER* hero = HeroC();
    const float rad = (180.0f - hero->Object.Angle[2]) * 0.017453292f;
    const float fx = sinf(rad), fy = cosf(rad);
    int bestOct = -1; float bestDot = -2.0f;
    for (int oy = -1; oy <= 1; ++oy)
        for (int ox = -1; ox <= 1; ++ox) {
            if (ox == 0 && oy == 0) continue;
            const float len = sqrtf((float)(ox * ox + oy * oy));
            const float dot = ((float)ox / len) * fx + ((float)oy / len) * fy;
            if (dot > bestDot) { bestDot = dot; bestOct = OctantOf(ox, oy); }
        }
    return bestOct;
}

// Feed the four direction slots; returns true when a double-tap fired
// this tick. History: Train 15 fired the dash WIRE (a server
// teleport); Train 36 (G's ruling) removed the teleport — Space owns
// teleporting; Train 37 (G's call) makes the gesture a PURE DASH: the
// fire now opens the NinjaRun burst window (a timed speed factor —
// no wire, no blink; direction = the live drive, camera-relative by
// construction). The press is NOT consumed: the held direction must
// keep driving, faster. Slot press edges are the tap events; a held
// slot is not a tap.
bool DashScan(unsigned now, int wantX, int wantY)
{
    (void)wantX; (void)wantY;   // the burst amplifies the live drive;
                                // it does not pick its own vector
    bool fired = false;
    for (int s = 0; s < 4; ++s) {
        TapSlot& t = gTaps[s];
        const bool held = KeyHeld(kSlotVk[s][0]) || KeyHeld(kSlotVk[s][1]);
        if (held && !t.held) {                       // press edge
            // Train 16 (Fix 4): a FRESH press takes control back from a
            // dash brake armed earlier (strict >: an edge in the same
            // scan that armed the brake — a simultaneous second key —
            // must not clear the brake the firing edge just armed).
            if (gBrakeActive && now > gBrakeArmedMs) gBrakeActive = false;
            t.pressT = now;
            if (t.releaseT != 0 && now - t.releaseT <= kDashWindowMs &&
                t.pressDur <= kTapMaxMs) {
                // Double-tap: WIRE DASH (Train 90). Train 37's pure
                // burst died with Train 53's lockstep (the factor
                // machinery was retired; the flag drove nothing).
                // The dash is the F3 FD mode-0 relocation again, in
                // the tapped direction (slot screen vectors W/S/A/D).
                static const int kSlotVec[4][2] = { {0,-1}, {0,1}, {-1,0}, {1,0} };
                const int ddir = DashDirFromScreenVec(kSlotVec[s][0], kSlotVec[s][1]);
                if (ddir >= 0) SendDashRequest(0, ddir);
                ActLog("ACTION: double-tap dash (slot %d, dir %d)", s, ddir);
                t.releaseT = 0;                      // no triple-tap chain
                fired = true;
            }
        } else if (!held && t.held) {                // release edge
            t.releaseT = now;
            t.pressDur = now - t.pressT;
            t.consumed = false;
        }
        t.held = held;
    }
    return fired;
}

void FlipScheme()
{
    const ControlScheme next = (gScheme == ControlScheme::Classic)
                             ? ControlScheme::Action : ControlScheme::Classic;
    gScheme = next;
    ++gFlipSerial;                          // Train 14 edge-detects this
    gUserSettings.SetControlScheme(next);   // persists [Controls] Scheme
    ReleaseDrive();
    // MEAMU Train 31: entering Action clears any Space attack latch —
    // its Classic walk-in has no place in manual-movement mode.
    if (next == ControlScheme::Action) KbPlay_ClearAttackLatch();
    Say("Control scheme: %s", next == ControlScheme::Action
        ? "ACTION (WASD + mouse aim)" : "CLASSIC (click to move)");
    ActLog("ACTION: scheme -> %s (grave)", next == ControlScheme::Action ? "ACTION" : "CLASSIC");
}

} // namespace

// MEAMU Train 87: a teleport landing forgets the direct-drive
// route state, so the drive's next issue is built fresh from the
// landing tile (the 1C handler kills + rebases the path itself).
// Defined at global scope (the header's declaration): the drive
// state lives in the anonymous namespace above, visible in this
// TU, so the reset is one call.
// ── MEAMU Train 92: pending-teleport slot ──────────────────────────
// One slot, latest wins, 1600 ms expiry (the flight timeout is
// 1500 ms; a stale entry never fires on an unrelated landing).
namespace {
    bool          gPendValid = false;
    unsigned char gPendMode = 0, gPendB5 = 0, gPendB6 = 0;
    bool          gPendAirDash = false;
    unsigned      gPendT = 0;
}

bool ActionMove_TryBufferTeleport(unsigned char mode, unsigned char b5,
                                         unsigned char b6, bool airDash)
{
    if (!Combat_TeleportInFlight()) return false;
    gPendValid = true; gPendMode = mode; gPendB5 = b5; gPendB6 = b6;
    gPendAirDash = airDash; gPendT = (unsigned)SDL_GetTicks();
    return true;
}

void ActionMove_FlushPendingTeleport()
{
    if (!gPendValid) return;
    gPendValid = false;
    if ((unsigned)SDL_GetTicks() - gPendT > 1600) return;   // stale
    const bool sent = EmitDashFrame(gPendMode, gPendB5, gPendB6,
                                    "buffered-teleport");
    if (sent) {
        if (gPendAirDash) gActionJump.OnAirDash();
        else gActionJump.CancelAir();
    }
}

void ActionMove_OnTeleportLanded()
{
    ResetDirectDrive();
    // Train 95: a DASH landing starts the glide. The handler has
    // already adopted the server's tile + render position; the
    // glide rewinds the RENDER position to the send point and
    // plays it forward in ActionMove_Tick. A landing that arrives
    // late (> 1.5 s after the send) or barely moved (< 2 tiles)
    // is not a dash landing -- no glide.
    if (gWireMode == 0 && Hero) {
        const unsigned now = (unsigned)SDL_GetTicks();
        const float dx = HeroC()->Object.Position[0] - gWireFromPos[0];
        const float dy = HeroC()->Object.Position[1] - gWireFromPos[1];
        const float adx = dx < 0.0f ? -dx : dx;
        const float ady = dy < 0.0f ? -dy : dy;
        const float tiles = (adx > ady ? adx : ady) / 100.0f;
        if (now - gWireSentMs <= 1500 && tiles >= 2.0f) {
            gGlideFrom[0] = gWireFromPos[0];
            gGlideFrom[1] = gWireFromPos[1];
            gGlideFrom[2] = gWireFromPos[2];
            gGlideTo[0] = HeroC()->Object.Position[0];
            gGlideTo[1] = HeroC()->Object.Position[1];
            gGlideTo[2] = HeroC()->Object.Position[2];
            unsigned dur = (unsigned)(tiles * 30.0f);   // ~33 tiles/s
            if (dur < 90) dur = 90;
            if (dur > 240) dur = 240;
            gGlideDurMs   = dur;
            gGlideStartMs = now;
            gGlideActive  = true;
            HeroC()->Object.Angle[2] = CreateAngle(gGlideFrom[0], gGlideFrom[1],
                                                   gGlideTo[0], gGlideTo[1]);
            ActLog("ACTION: dash glide %.1f tiles over %u ms", tiles, dur);
        }
    }
    gWireMode = 0xFF;   // consumed by this landing, whatever it was
}

bool ActionMove_IsAction()
{
    return gInit && gScheme == ControlScheme::Action &&
           SceneFlag == 5 && Hero != 0;
}

bool ActionMove_DashBraking()
{
    return DashBrakeActive((unsigned)SDL_GetTicks());
}

ControlScheme ActionMove_Scheme() { return gScheme; }

unsigned ActionMove_SchemeFlipSerial() { return gFlipSerial; }

bool ActionMove_TryBlinkEngage(int targetIdx, int attackRangeTiles)
{
    // MEAMU Train 91 (G's law: RT NEVER teleports): Train 13's
    // blink-engage survived Train 88's hunt removal underneath the
    // pour -- both callers (KbPlay's AimAndPark and the stock
    // attack branch in Player_InputTick, which the mirrored '2'
    // cast-hold routes through) blink the hero onto any aim target
    // beyond reach, so an RT pour at a monster that stepped out of
    // Skill 2's range teleported him onto it. While the RT/RMB
    // pour drives, blink-engage is OFF, centrally, for every
    // caller: the pour locks + follows + casts in range only, and
    // an out-of-range target is never blinked onto. Keyboard casts
    // and AUTO keep the closer when RT is not held.
    if (TargetLock_FollowHeld()) return false;
    if (targetIdx < 0 || targetIdx >= 400 || !Hero || !CharactersClient)
        return false;
    CHARACTER* hero = HeroC();
    CHARACTER* tgt  = EntryAt(targetIdx);
    if (tgt->Object.Live == 0 || tgt->Dead != 0) { gBlinkKey = -1; return false; }
    const int key = (int)tgt->Key;
    if (Cheb(hero, tgt) <= attackRangeTiles) {
        if (gBlinkKey == key) gBlinkKey = -1;   // range closed: re-arm
        return false;
    }
    if (gBlinkKey == key) return false;         // one attempt per engagement
    gBlinkKey = key;
    const bool sent = SendDashRequest(kDashModeTarget, key);
    ActLog("ACTION: blink-engage %s (key %d, dist %d > range %d) %s",
           EntityName::Get((char*)tgt), key, Cheb(hero, tgt),
           attackRangeTiles, sent ? "sent" : "NOT SENT");
    return sent;
}

bool ActionMove_BlinkToTarget(int targetIdx)
{
    if (targetIdx < 0 || targetIdx >= 400 || !Hero || !CharactersClient)
        return false;
    CHARACTER* tgt = EntryAt(targetIdx);
    if (tgt->Object.Live == 0 || tgt->Dead != 0) return false;
    const bool sent = SendDashRequest(kDashModeTarget, (int)tgt->Key);
    ActLog("ACTION: blink-to-lock %s (key %d) %s",
           EntityName::Get((char*)tgt), (int)tgt->Key, sent ? "sent" : "NOT SENT");
    return sent;
}

// Train 48: pad dash state — a stored screen-space direction the
// Train 90: read by ActionMove_PadDash at the press to aim the wire dash.
int      gPadDashX = 0, gPadDashY = -1;

void ActionMove_PadDashDir(int sx, int sy)
{
    if (sx == 0 && sy == 0) { gPadDashX = 0; gPadDashY = -1; }   // neutral stick: forward
    else { gPadDashX = sx; gPadDashY = sy; }
}

void ActionMove_PadDash()
{
    // MEAMU Train 90: the pad dash is the WIRE dash (see DashScan).
    // Action: the left-stick direction, camera-relative via the
    // projection picker (neutral stick = screen-up = camera
    // forward). Classic: the hero's facing. Server-paced relocation
    // with the step-back landing; Bounce 33's window covers it.
    int dir = -1;
    if (gActionCamera.SchemeIsAction()) dir = DashDirFromScreenVec(gPadDashX, gPadDashY);
    if (dir < 0) dir = DashDirFromFacing();
    if (dir >= 0) SendDashRequest(0, dir);
    ActLog("ACTION: pad dash (dir %d)", dir);
}

bool ActionMove_CameraLocked()
{
    return gActionCamera.PointerLocked();
}

// MEAMU Train 20: one direct route issue toward an arbitrary tile —
// DirectDriveIssue's tail, exported for the parked-cursor drives
// (KbPlay walk-in, NavMove /follow) that cannot steer while the
// camera is pointer-locked. Same disciplines as the WASD drive:
// the click-branch parity gate while a route is running, and the
// Train 16 dash brake (no movement output while a teleport is in
// flight). The caller owns the re-issue cadence and target choice.
bool ActionMove_DirectRouteTo(int tileX, int tileY)
{
    if (SceneFlag != 5 || Hero == 0 || CharactersClient == 0 ||
        DAT_083a7c24 != 0 || HeroDead())
        return false;
    if (DashBrakeActive((unsigned)SDL_GetTicks())) return false;
    ActionMove_UnstickIfTrapped((unsigned)SDL_GetTicks());   // MEAMU Train 141
    CHARACTER* hero = HeroC();
    const int hx = (int)hero->PositionX;
    const int hy = (int)hero->PositionY;
    if (tileX == hx && tileY == hy) return false;
    if (hero->Movement != 0) {
        // Click-branch parity gate (same as DirectDriveIssue): while
        // walking, only re-route when the cached route start is still
        // within 2 tiles of the hero's real position.
        const int rx = (int)(hero->Object.Position[0] * 0.01f);
        const int ry = (int)(hero->Object.Position[1] * 0.01f);
        if (std::abs(hx - rx) >= 2 || std::abs(hy - ry) >= 2) return false;
    }
    unsigned char* pathBuf =
        (unsigned char*)((uintptr_t)hero + EntityOffset(0x354));
    const unsigned int ok = Path_FindRoute(hx, hy, tileX, tileY, pathBuf, 0.0f);
    if ((char)ok == '\0') return false;
    hero->MovementType = 0;
    Combat_SendMovePathPacket(hero, AsObject((uintptr_t)hero));
    return true;
}

// ── MEAMU Train 139: landing-tile law ──────────────────────────────
// G's recurring report (first recorded 2026-11-23, again 2026-11-29):
// "still gets a bit stuck if he lands close to a wall or on/near a
// tile he cannot go to" -- after a teleport the hero sometimes
// cannot move AT ALL until he teleports again. Trains 87/89/92 are
// all present and healthy (landing rebase, flight gate, landing
// buffers); the hole they never covered is the landing TILE itself:
//
//   * The pad marker's landable test (Gamepad's TpTileLandable)
//     only rejected the 0x04|0x08 bits. The movement A* (PF_AStar)
//     rejects every attr >= 2 -- so the marker happily rested on,
//     and fired at, tiles the pathfinder calls walls (attr 0x10,
//     0x40, 0x11, ...), and it never asked whether the tile has a
//     way OUT.
//   * ActionMove_TeleportToPoint (double-click / event teleports)
//     resolved NOTHING: the raw clicked tile went on the wire.
//   * The 1C handler adopts the server's landing tile verbatim.
//     A server-resolved landing in a pocket -- every neighbour
//     A*-blocked, or exits only through diagonals whose two
//     orthogonal neighbours are blocked (the A* corner-cut rule)
//     -- leaves the direct drive with no legal first step in ANY
//     direction: Path_FindRoute fails all 8 octants, and Train
//     111's rescue deliberately excludes the drive's 1-tile calls.
//
// The law now, shared by every teleport path: a landing tile must
// be walkable under the A*'s OWN predicate (attr, 0x20 stripped,
// occupancy 0x02 masked, < 2) AND escapable (at least one of the
// 8 first steps legal under the A*'s step rules).
namespace {
bool LandingWalkable(int x, int y)
{
    if (x < 0 || x >= 256 || y < 0 || y >= 256) return false;
    unsigned int a = ((const unsigned char*)&DAT_0838bc70)[y * 256 + x];
    if ((a & 0x20) == 0x20) a -= 0x20;
    a &= ~0x02u;   // occupancy is a body, not terrain (Train 112's rule)
    return (int)a < 2;
}
}  // namespace

bool ActionMove_TileWalkable(int x, int y) { return LandingWalkable(x, y); }

bool ActionMove_TileEscapable(int x, int y)
{
    // Same direction tables + corner-cut rule as PF_AStar.
    static const int DX[8] = { 1, 1, 1, 0, -1, -1, -1,  0 };
    static const int DY[8] = {-1, 0, 1, 1,  1,  0, -1, -1 };
    for (int d = 0; d < 8; ++d) {
        const int nx = x + DX[d], ny = y + DY[d];
        if (!LandingWalkable(nx, ny)) continue;
        if ((d & 1) == 0) {   // diagonal: never cut a closed corner
            if (!LandingWalkable(x + DX[d], y) && !LandingWalkable(x, y + DY[d]))
                continue;
        }
        return true;
    }
    return false;
}

// Nearest tile to (wx,wy) that may be landed on: inside the blink
// ring around the hero (Chebyshev 1..8, the range every teleport
// path already enforces), walkable AND escapable. Scoring matches
// Train 85's resolver (Chebyshev ring around the want, then
// Manhattan), so the marker and the wire agree.
bool ActionMove_ResolveLanding(int hx, int hy, int wx, int wy, int& outX, int& outY)
{
    auto inRing = [&](int x, int y) {
        if (x < 0 || x > 255 || y < 0 || y > 255) return false;
        const int adx = x > hx ? x - hx : hx - x;
        const int ady = y > hy ? y - hy : hy - y;
        const int cheb = adx > ady ? adx : ady;
        return cheb >= 1 && cheb <= 8;
    };
    if (inRing(wx, wy) && LandingWalkable(wx, wy) && ActionMove_TileEscapable(wx, wy)) {
        outX = wx; outY = wy; return true;
    }
    int bestScore = 0x7FFFFFFF;
    bool found = false;
    for (int cx = wx - 8; cx <= wx + 8; ++cx) {
        for (int cy = wy - 8; cy <= wy + 8; ++cy) {
            if (!inRing(cx, cy)) continue;
            if (!LandingWalkable(cx, cy) || !ActionMove_TileEscapable(cx, cy)) continue;
            const int adx = cx > wx ? cx - wx : wx - cx;
            const int ady = cy > wy ? cy - wy : wy - cy;
            const int cheb = adx > ady ? adx : ady;
            const int score = cheb * 100 + adx + ady;
            if (score < bestScore) { bestScore = score; outX = cx; outY = cy; found = true; }
        }
    }
    return found;
}

// The 1C guarantee's search: nearest walkable + escapable tile
// within 4 tiles of a landing that has no step out.
bool ActionMove_FindEscapeTileR(int lx, int ly, int radius, int& outX, int& outY)
{
    int bestScore = 0x7FFFFFFF;
    bool found = false;
    for (int cx = lx - radius; cx <= lx + radius; ++cx) {
        for (int cy = ly - radius; cy <= ly + radius; ++cy) {
            if (cx == lx && cy == ly) continue;
            if (!LandingWalkable(cx, cy) || !ActionMove_TileEscapable(cx, cy)) continue;
            const int adx = cx > lx ? cx - lx : lx - cx;
            const int ady = cy > ly ? cy - ly : ly - cy;
            const int cheb = adx > ady ? adx : ady;
            const int score = cheb * 100 + adx + ady;
            if (score < bestScore) { bestScore = score; outX = cx; outY = cy; found = true; }
        }
    }
    return found;
}

bool ActionMove_FindEscapeTile(int lx, int ly, int& outX, int& outY)
{
    return ActionMove_FindEscapeTileR(lx, ly, 4, outX, outY);
}

// ── MEAMU Train 141: movement-level unstick ────────────────────────
// G, 2026-11-29, after Train 139: "its better but im still getting
// stuck" -- always near walls / fences, never on open ground, never
// self-freeing. Train 139's guarantee only runs on gate-0 1C landings
// and only rescues within 4 tiles. The measured root is wider: the
// client's Stadium attr grid and the server's disagree on ~40k tiles
// (server Terrain6.att vs the World7/Terrain7.att this client loads
// for map 6 -- mid-field at (66,112) the server walks attr 0 where
// the client reads attr 4), so a server-resolved landing can leave
// the hero standing on a tile the client's own A* cannot leave, or
// cannot even stand on, far from any client-walkable tile -- via ANY
// arrival path (gate warp, 0x11 position set, respawn, dash end, or
// a landing Train 139 could not rescue). The guarantee therefore
// moves to the one place every arrival path shares: the next move
// the hero issues. If no route is live and his tile is not walkable
// under the A*'s predicate, or offers no legal first step, the
// adoption Train 87/139 stamp at landings is applied on the spot to
// the nearest walkable + escapable tile within 12, and the drive
// continues from there. Invisible, instant, throttled to one
// adoption per 500 ms.
static unsigned gUnstickLastMs = 0;

bool ActionMove_UnstickIfTrapped(unsigned now)
{
    if (Hero == 0 || HeroDead()) return false;
    CHARACTER* hero = HeroC();
    if (hero->Movement != 0) return false;   // a route is being walked
    if ((int)(now - gUnstickLastMs) < 500) return false;
    const int hx = (int)hero->PositionX;
    const int hy = (int)hero->PositionY;
    if (ActionMove_TileWalkable(hx, hy) && ActionMove_TileEscapable(hx, hy))
        return false;   // legitimate ground: stop-at-wall stands
    int ex = 0, ey = 0;
    if (!ActionMove_FindEscapeTileR(hx, hy, 12, ex, ey)) {
        ActLog("ACTION: Train141 unstick -- trapped at (%d,%d), no escape tile within 12", hx, hy);
        gUnstickLastMs = now;
        return false;
    }
    const float wx = ((float)ex + 0.5f) * 100.0f;
    const float wy = ((float)ey + 0.5f) * 100.0f;
    hero->Object.Position[0] = wx;
    hero->Object.Position[1] = wy;
    hero->Object.Position[2] = RequestTerrainHeight(wx, wy);
    hero->PositionX = ex;
    hero->PositionY = ey;
    hero->PathNum = 0;
    hero->PathCurrent = 0;
    hero->PathX[0] = (BYTE)ex;
    hero->PathY[0] = (BYTE)ey;
    hero->TargetX = (BYTE)ex;
    hero->TargetY = (BYTE)ey;
    ResetDirectDrive();
    gUnstickLastMs = now;
    ActLog("ACTION: Train141 unstick -- (%d,%d) has no legal first step; adopting escape tile (%d,%d)",
           hx, hy, ex, ey);
    return true;
}

// MEAMU Train 17 (Feature 3): double-click ground teleport, dash wire
// mode 2. Player_InputTick's ground-click branch detects the physical
// double-click and hands over the clicked tile; this function clamps
// and sends. BOTH schemes (the dash system is scheme-wide, like blink):
// DriveGates carries no scheme condition. Clamp (G's rule): a click
// beyond kClickTpRangeTiles lands at the furthest tile of the range
// along the hero->click line -- never a failed cast, never a short
// hop; a click inside range lands exactly on the clicked tile.
bool ActionMove_TeleportToPoint(int tileX, int tileY)
{
    if (!DriveGates()) return false;   // in-world, alive, chat/text
                                       // closed, no error modal
    CHARACTER* hero = HeroC();
    const int hx = (int)hero->PositionX;
    const int hy = (int)hero->PositionY;
    const int dx = tileX - hx, dy = tileY - hy;
    const int adx = std::abs(dx), ady = std::abs(dy);
    const int cheb = adx > ady ? adx : ady;
    if (cheb == 0) return false;       // clicked the hero's own tile
    int tx = tileX, ty = tileY;
    bool clamped = false;
    if (cheb > kClickTpRangeTiles) {
        const float s = (float)kClickTpRangeTiles / (float)cheb;
        tx = hx + (int)lroundf((float)dx * s);
        ty = hy + (int)lroundf((float)dy * s);
        clamped = true;
    }
    if (tx < 0 || ty < 0 || tx > 255 || ty > 255) return false;
    // MEAMU Train 139: the destination goes through the landing law
    // (walkable + escapable under the A*'s own rules) before it is
    // buffered or sent -- this path used to ship the raw tile.
    {
        int rx = tx, ry = ty;
        if (ActionMove_ResolveLanding(hx, hy, tx, ty, rx, ry)) { tx = rx; ty = ry; }
    }
    // MEAMU Train 92: same mid-flight buffering for point teleports
    // (marker fire / double-click during a flight).
    if (ActionMove_TryBufferTeleport(kDashModeClickTp, (BYTE)tx, (BYTE)ty, false)) {
        ActLog("ACTION: click-teleport buffered (teleport in flight)");
        gActionJump.CancelAir();
        return true;
    }
    const bool sent = EmitDashFrame(kDashModeClickTp, (BYTE)tx, (BYTE)ty,
                                    "click-teleport");
    if (sent) gActionJump.CancelAir();   // Train 29: teleports land grounded
    ActLog("ACTION: click-teleport to (%d,%d)%s", tx, ty,
           clamped ? " (clamped: click was beyond range)" : "");
    return sent;
}

// ── Double-click pairing state (MEAMU Train 25 — teleport latency cut) ──
// Train 17 detected the pair inside Player_ProcessInput's 40 ms step, so
// the second press waited 0-40 ms (avg ~20) just to be NOTICED. The state
// now lives here so Input_OnEvent's LeftDown (which runs at press time)
// can fire the teleport within ~1 ms of the physical click. The tick
// keeps its Train 17 detection as fallback on the same state.
namespace {
    bool     gDcValid = false;
    int      gDcTileX = 0, gDcTileY = 0;   // tick-validated ground tile (first click)
    int      gDcUiX = 0, gDcUiY = 0;       // first click's cursor (UI 640x480 space)
    unsigned gDcT = 0;
    unsigned gDcSerial = 0;
    unsigned gDcFiredSerial = 0;           // tombstone: a fired press never re-pairs
    bool     gDcLocked = false;            // pair stored by the locked (Train 26) path
    constexpr unsigned kDcWindowMs = 300;
    constexpr int kDcPixelSlop = 8;        // a double-click is one spot
    constexpr int kDcTileSlop = 1;         // locked path: aim wobble between presses
}

// The tick's Train 17 detection, on shared state (semantics unchanged:
// fresh physical press inside the window fires at the CURRENT click's
// tile; a firing press is consumed and tombstoned — no triple chain).
bool ActionMove_TickDoubleClick(int tileX, int tileY, int uiX, int uiY, unsigned serial)
{
    // A pair stored by the locked event path is not the tick's to
    // consume (Train 26) — drop it and treat this click fresh.
    if (gDcLocked) { gDcValid = false; gDcLocked = false; }
    const unsigned now = (unsigned)SDL_GetTicks();
    if (gDcValid && serial != gDcSerial && now - gDcT <= kDcWindowMs) {
        gDcValid = false;
        gDcFiredSerial = serial;
        return ActionMove_TeleportToPoint(tileX, tileY);
    }
    if (serial != gDcFiredSerial) {
        gDcValid = true; gDcLocked = false;
        gDcTileX = tileX; gDcTileY = tileY;
        gDcUiX = uiX; gDcUiY = uiY;
        gDcT = now; gDcSerial = serial;
    }
    return false;
}

// Event path (Input_OnEvent LeftDown, at press time): fire NOW if the
// stored first click is fresh, this press lands on the same spot, and
// the physical button is really down (hardware KeyState — synthetic
// edges from the drives never qualify). Fires at the stored tile: the
// tick validated it as ground, and the slop keeps it the clicked tile.
bool ActionMove_TryEventTeleport(int uiX, int uiY)
{
    // MEAMU Train 26: the pointer-locked (Action) path. Train 13's
    // Action suppression makes the physical click invisible to the
    // input tick, so tick-side pairing can NEVER run in Action mode —
    // this path owns the pairing there. The sim raycasts the tile
    // under the aim every step (SimulationPreparation's RenderTerrain(1)
    // pick globals); while locked the cursor is pinned to the centre,
    // so that tile IS his aim — fresh to the current step.
    if (gActionCamera.PointerLocked()) {
        if (SelectedCharacter != -1) return false;  // aiming at a character: the attack flow owns this click
        if (((unsigned short)Platform::GetInput().KeyState(1) & 0x8000) == 0) return false;
        const int tileX = (int)*(const float*)&DAT_080ab288;
        const int tileY = (int)*(const float*)&DAT_080ab28c;
        if (tileX < 0 || tileY < 0 || tileX > 255 || tileY > 255) return false;
        const unsigned now = (unsigned)SDL_GetTicks();
        if (gDcValid && gDcLocked && now - gDcT <= kDcWindowMs
            && std::abs(tileX - gDcTileX) <= kDcTileSlop
            && std::abs(tileY - gDcTileY) <= kDcTileSlop) {
            gDcValid = false; gDcLocked = false;
            gDcFiredSerial = Platform::RealInputSerial();
            return ActionMove_TeleportToPoint(tileX, tileY);
        }
        gDcValid = true; gDcLocked = true;
        gDcTileX = tileX; gDcTileY = tileY; gDcT = now;
        gDcSerial = Platform::RealInputSerial();
        return false;
    }
    // Unlocked: a locked-stored pair is not this path's to fire.
    if (gDcLocked) { gDcValid = false; gDcLocked = false; return false; }
    if (!gDcValid) return false;
    const unsigned now = (unsigned)SDL_GetTicks();
    if (now - gDcT > kDcWindowMs) { gDcValid = false; return false; }
    if (std::abs(uiX - gDcUiX) > kDcPixelSlop || std::abs(uiY - gDcUiY) > kDcPixelSlop) return false;
    if (((unsigned short)Platform::GetInput().KeyState(1) & 0x8000) == 0) return false;
    const int tx = gDcTileX, ty = gDcTileY;
    gDcValid = false; gDcLocked = false;
    gDcFiredSerial = Platform::RealInputSerial();
    return ActionMove_TeleportToPoint(tx, ty);
}

void ActionMove_Tick()
{
    // Train 95: advance the dash glide (render position only --
    // the logical tile has been the server's since the landing).
    if (gGlideActive && Hero) {
        const unsigned now = (unsigned)SDL_GetTicks();
        const unsigned el = now - gGlideStartMs;
        if (el >= gGlideDurMs) {
            HeroC()->Object.Position[0] = gGlideTo[0];
            HeroC()->Object.Position[1] = gGlideTo[1];
            HeroC()->Object.Position[2] = gGlideTo[2];
            gGlideActive = false;
        } else {
            const float t = (float)el / (float)gGlideDurMs;
            const float e = 1.0f - (1.0f - t) * (1.0f - t);   // ease-out: fast launch, settle in
            HeroC()->Object.Position[0] = gGlideFrom[0] + (gGlideTo[0] - gGlideFrom[0]) * e;
            HeroC()->Object.Position[1] = gGlideFrom[1] + (gGlideTo[1] - gGlideFrom[1]) * e;
            HeroC()->Object.Position[2] = gGlideFrom[2] + (gGlideTo[2] - gGlideFrom[2]) * e;
        }
    }

    if (!gInit) {
        gInit = true;
        gScheme = gUserSettings.GetControlScheme();
        ActLog("ACTION: module init — control scheme %s (Config.ini [Controls] Scheme; grave flips)",
               gScheme == ControlScheme::Action ? "ACTION" : "CLASSIC");
    }
    const unsigned now = (unsigned)SDL_GetTicks();

    // ── Grave/backtick: scheme flip ──────────────────────────────────────────
    // Same discipline as KbPlay's F9: the press edge counts only with the
    // chat input closed and no error modal up; the flip is immediate and
    // persists. Works in CLASSIC too (that is the point of the key).
    const bool grave = KeyHeld(kSchemeVk);
    if (grave && !gGravePrev && SceneFlag == 5 && Hero != 0 &&
        InputEnable == 0 && DAT_083a7c24 == 0)
        FlipScheme();
    gGravePrev = grave;

    if (!ActionMove_IsAction()) { ReleaseDrive(); ResetDirectDrive(); return; }
    if (!DriveGates() || Gamepad_IsDriving()) { StopDrive(); return; }

    // ── Held direction (screen space: x right, y down) ───────────────────────
    const int wantX = (KeyHeld(0x44) || KeyHeld(39) ? 1 : 0) -
                      (KeyHeld(0x41) || KeyHeld(37) ? 1 : 0);
    const int wantY = (KeyHeld(0x53) || KeyHeld(40) ? 1 : 0) -
                      (KeyHeld(0x57) || KeyHeld(38) ? 1 : 0);

    // Double-tap -> dash. A press consumed by a dash must not also walk:
    // while EVERY held direction slot is consumed, the drive stays off.
    DashScan(now, wantX, wantY);
    // MEAMU Train 37: keep the shared burst flag honest every step
    // (the render seam refreshes it per frame too).
    NinjaRun::gDashBurst = (NinjaRun::gDashBurstEndMs != 0 &&
                            (int)(now - NinjaRun::gDashBurstEndMs) < 0);
    if (!NinjaRun::gDashBurst) NinjaRun::gDashBurstEndMs = 0;
    // MEAMU Train 16 (Fix 4): while a dash/teleport is in flight the
    // drive stays OFF even when another direction is still held live —
    // no steps between the request and the landing. When the brake
    // clears on landing, the still-held keys resume the drive on the
    // next tick (correct shooter behaviour); the steps BEFORE the
    // teleport were the bug.
    if (DashBrakeActive(now)) { StopDrive(); return; }
    bool anyHeld = false, anyLive = false;
    for (int s = 0; s < 4; ++s) {
        if (!gTaps[s].held) continue;
        anyHeld = true;
        if (!gTaps[s].consumed) anyLive = true;
    }
    // Train 90: the Train 48 pad-dash drive override is GONE -- the
    // dash is a wire relocation now; nothing auto-drives after it
    // (the manual-movement law).
    int effX = wantX, effY = wantY;
    if (!anyHeld || (wantX == 0 && wantY == 0) || !anyLive) {
        StopDrive();
        return;
    }
    if (!anyLive) {
        StopDrive();
        return;
    }

    // ── Camera-relative octant: project the 8 world steps, pick by dot ──────
    CHARACTER* hero = HeroC();
    const float hx = hero->Object.Position[0];
    const float hy = hero->Object.Position[1];
    int hsx = 0, hsy = 0;
    Camera_ProjectWorldToScreen((float*)hero->Object.Position, &hsx, &hsy);
    const float wl = sqrtf((float)(effX * effX + effY * effY));
    const float wx = effX / wl, wy = effY / wl;

    int   bestOct = -1;
    float bestDot = -2.0f;
    int   bestSx = 0, bestSy = 0;
    int   bestOx = 0, bestOy = 0;
    for (int oy = -1; oy <= 1; ++oy) {
        for (int ox = -1; ox <= 1; ++ox) {
            if (ox == 0 && oy == 0) continue;
            float wp[3] = { hx + (float)(ox * kStepTiles) * 100.0f,
                            hy + (float)(oy * kStepTiles) * 100.0f,
                            hero->Object.Position[2] };
            int sx = 0, sy = 0;
            Camera_ProjectWorldToScreen(wp, &sx, &sy);
            const float dx = (float)(sx - hsx), dy = (float)(sy - hsy);
            const float len = sqrtf(dx * dx + dy * dy);
            if (len < 1.0f) continue;
            const float dot = (dx / len) * wx + (dy / len) * wy;
            if (dot > bestDot) {
                bestDot = dot;
                bestOct = OctantOf(ox, oy);
                bestSx = sx; bestSy = sy;
                bestOx = ox; bestOy = oy;
            }
        }
    }

    const float winW = (float)gWindow.GetRealWidth();
    const float winH = (float)gWindow.GetRealHeight();
    const float radius = kNavRadius * (winW < winH ? winW : winH);

    float parkX, parkY;
    if (bestOct >= 0 && bestDot > 0.3f) {
        // Park at the projected step point, pushed out to the nav radius
        // (projection space is 640x480; the input layer wants window px).
        const float dx = (float)(bestSx - hsx), dy = (float)(bestSy - hsy);
        const float len = sqrtf(dx * dx + dy * dy);
        parkX = winW * 0.5f + (dx / len) * radius;
        parkY = winH * 0.5f + (dy / len) * radius;
        // Face the step: the engine's own angle for this delta (degrees,
        // the same value Entity_FaceTarget/CreateAngle produce in-world).
        // Cast-call like KbPlay: functions.h carries a stale wrong-sig
        // declaration of CreateAngle alongside the true one.
        typedef float (__cdecl *CreateAngleFn)(float, float, float, float);
        hero->Object.Angle[2] = ((CreateAngleFn)&CreateAngle)(hx, hy,
            hx + (float)bestOx * 100.0f, hy + (float)bestOy * 100.0f);
        // MEAMU Train 15 (strafe facing law, G 2026-11-19 12:37 — Vice City
        // TPS): while the action camera is pointer-locked, the hero ALWAYS
        // faces the camera yaw. WASD then strafes / backpedals around the
        // aim instead of turning him into the movement direction. The
        // movement step above is unchanged — only the facing is overridden,
        // with the camera's own convention (facing = 180 - camYaw, the same
        // value ActionCamera's idle ease targets). Camera not locked
        // (Classic, kill switch, cursor UI up) = face-movement stands.
        if (gActionCamera.PointerLocked()) {
            // MEAMU Train 22: facing is NOT pinned here anymore —
            // ActionCamera's per-frame writer is the single owner of the
            // hero's facing while locked (the duplicate pin here, the
            // path turn and the old camera follow were the three writers
            // whose fight twitched the hero). Drive logic below unchanged.
            // MEAMU Train 17: while locked, the park below can never
            // reach the game (Input_OnEvent eats MouseMove as a look
            // delta; the camera pins the cursor globals to centre) --
            // drive directly instead, and keep the virtual button up
            // so Player_ProcessInput does not interleave routes toward
            // the pinned centre tile. See DirectDriveIssue.
            SetButton(false);
            gParkValid = false;
            DirectDriveIssue(bestOx, bestOy, now);
            return;
        }
    } else {
        // Projection degenerate (should not happen): NavMove's screen park.
        if (gActionCamera.PointerLocked()) { StopDrive(); return; }
        parkX = winW * 0.5f + wx * radius;
        parkY = winH * 0.5f + wy * radius;
    }

    // ── Aim yield: the player's real mouse outranks the park ─────────────────
    // The mouse globals are 640-space; my park is window px. If the real
    // cursor sits somewhere else, the player moved it — do not re-park
    // for a grace beat (their hover aim owns SelectedCharacter). The held
    // button keeps walking toward wherever their cursor rests, which is
    // stock hold-to-move steering.
    bool parkNow = true;
    if (gParkValid) {
        const float park640x = gParkX * 640.0f / winW;
        const float park640y = gParkY * 480.0f / winH;
        if (std::fabs((float)(int)DAT_083a427c - park640x) > 3.0f ||
            std::fabs((float)(int)DAT_083a4278 - park640y) > 3.0f) {
            gAimYieldT = now;
            gParkValid = false;
        }
    }
    if (now - gAimYieldT < kAimGraceMs) parkNow = false;
    if (parkNow) ParkCursor(parkX, parkY);

    // Hold the button (with KbPlay-style clobber repair: Player_InputTick
    // zeroes the shared MouseLButton flag when it decides nobody is
    // clicking, so re-assert the hold whenever the flag is down).
    if (DAT_083a42c4 == 0) gBtnDown = false;
    SetButton(true);
}
