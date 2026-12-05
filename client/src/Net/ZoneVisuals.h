#pragma once
// ZoneVisuals.h — MEAMU Train 145 (2026-12-05): REAL GROUND VISUALS
// for the Train 144 mirror-pair clan zones — skill 84 (Black Flame
// zone, Clan B) and skill 85 (Forest Trap zone, Clan A).
//
// Wire: custom packet C1 F3 FF from the GS (staged Train 145 server
// change in CustomMirrorZones::SpawnZone — see the Train 145 report
// landing note). F3 subcode audit (client NetRecv_F3): F0/F1/F2/F5/
// F6/F7/F8/F9/FA/FB/FC/FE are taken server->client, FD is the dash
// client->server subcode; FF was free on both sides. Packet shape
// (8 bytes): [0]=C1 [1]=08 [2]=F3 [3]=FF [4]=skill (84/85)
// [5]=zone centre grid X [6]=zone centre grid Y [7]=duration sec (6).
// The GS broadcasts it (DataSend to the caster + MsgSendV2 to the
// viewport) at the exact moment SpawnZone opens the zone, so every
// player in view sees the same centre for the same 6 s the server
// zone lives. An old GS never sends FF: the module then only shows
// the caster's own locally-predicted zone (Combat.cpp cast hook),
// and remote zones stay invisible until the staged GS lands — the
// landing note in the Train 145 report says so plainly.
//
// The zone store is time-boxed to the packet's duration: the visual
// despawns the frame its life ends, never lingering past the server
// zone (radius 3 Chebyshev / 6 s / 1 s ticks, Train 144 skeleton).

#include <cstdint>

namespace ZoneVisuals {

// F3/FF receive handler (wired in NetRecv_F3). Validates and drops
// malformed packets.
void Receive(const uint8_t* msg, int size);

// Local prediction from the hero's own cast path (Combat.cpp):
// spawns the visual at the cast target's world position at once;
// the authoritative F3/FF that follows inside the dedupe window
// refreshes the same zone instead of doubling it.
void SpawnLocal(int skill, float worldX, float worldY);

// Test/diagnostic surface.
int  ActiveZones();
void ClearAll();

} // namespace ZoneVisuals

// HUD-pass render: ground footprint + flame tongues (84) /
// root-vine spikes (85) + rising engine particles. Declared free
// to match Render_BloodGore / Render_MoveMarkers.
void Render_ZoneVisuals(void);
