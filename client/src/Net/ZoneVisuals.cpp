// ZoneVisuals.cpp — see ZoneVisuals.h for the design and the wire.
//
// RENDER RECIPE (existing assets/effects first, per the brief):
//   * Ground footprint: the MoveMarkers HUD geometry pipeline
//     (Camera_ProjectWorldToScreen + BufferedDraw untextured quads)
//     draws the EXACT server footprint — a 7x7-tile Chebyshev square
//     (radius 3, half-extent 350 world units), subdivided per tile
//     so perspective stays truthful, sitting at terrain height.
//       84 = near-black fill (0.04,0.01,0.06) with a dark-crimson
//            rim — a black-flame scorch patch, not a red carpet.
//       85 = deep-green fill with a living-green rim.
//   * Rising shapes, same projected-geometry pipeline: flickering
//     flame tongues (84: black outer tongue, ember-orange core) and
//     root/vine spikes (85: bark-brown outer, leaf-green core).
//     Anchors are a fixed hash scatter inside the footprint, so the
//     patch reads as one place for its whole life.
//   * Engine particles: the BijuProcVisuals/BloodGore contract —
//     Particle_Spawn on bitmap slot 0x100 (256, the soft-disc
//     sprite) + post-spawn slot tuning — throttled to ~90 ms waves:
//     ember motes rising through the flames (84), leaf motes
//     drifting up through the roots (85).
//
// PLACEHOLDER, stated plainly (Train 145 report): no plant/tree BMD
// is spawned for 85 — this lineage has no runtime BMD-instance API
// a module can call for a timed world prop (world objects are
// map-file driven), so the forest is the in-engine approximation
// above (projected root/vine spikes + leaf particles + the green
// footprint). If a timed-prop API ever lands, 85's spikes are the
// piece to swap for real BMDs. The 84 patch is NOT a placeholder:
// black flames are flame geometry + embers by design.
//
// Lifetime law: a zone renders from its born stamp until exactly
// born + duration (6000 ms from the wire); the first frame past
// that deactivates it — no fade tail beyond the server's 6 s (the
// last 800 ms fade is INSIDE the 6 s).

#include "stdafx.h"
#include "Net/ZoneVisuals.h"
#include "Platform/ITimer.h"
#include "Render/BufferedDraw.h"
#include "Render/Gfx.h"
#include "Core/Window.h"
#include "globals.h"
#include "functions.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace ZoneVisuals;

constexpr int      kMaxZones       = 16;
constexpr float    kHalfExtent     = 350.0f;   // radius 3 Chebyshev, tiles of 100
constexpr uint32_t kDefaultLifeMs  = 6000;     // Train 144 skeleton: 6 s
constexpr uint32_t kParticleWaveMs = 90;
constexpr int      kBitmap         = 256;      // 0x100 soft-disc (BijuProc contract)

// Particle slot layout — identical constants to BijuProcVisuals
// (pool stride 0x70 in DAT_07abf5f0).
constexpr int kSlotType     = 0x04;
constexpr int kSlotLife     = 0x38;
constexpr int kSlotRotation = 0x40;
constexpr int kSlotVelX     = 0x4C;
constexpr int kSlotVelY     = 0x50;
constexpr int kSlotVelZ     = 0x54;

struct Zone {
    bool     active = false;
    int      skill = 0;
    float    x = 0, y = 0;          // world centre
    uint32_t born = 0;
    uint32_t lifeMs = kDefaultLifeMs;
    uint32_t lastWave = 0;
    uint32_t seed = 0;
};
Zone s_Zones[kMaxZones];

uint32_t NowMs()
{
    return (uint32_t)Platform::GetTimer().Ticks();
}

bool IsZoneSkill(int skill) { return skill == 84 || skill == 85; }

void Spawn(int skill, float wx, float wy, uint32_t lifeMs, uint32_t now)
{
    if (!IsZoneSkill(skill)) return;
    // Dedupe: the hero's local prediction and the authoritative
    // F3/FF for the same cast land inside one window — refresh the
    // existing zone onto the server's centre instead of doubling.
    for (Zone& z : s_Zones) {
        if (!z.active || z.skill != skill) continue;
        const float dx = z.x - wx, dy = z.y - wy;
        if (dx * dx + dy * dy <= 160.0f * 160.0f && now - z.born < 1200) {
            z.x = wx; z.y = wy; z.born = now; z.lifeMs = lifeMs;
            z.lastWave = 0;
            return;
        }
    }
    Zone* slot = nullptr;
    for (Zone& z : s_Zones) if (!z.active) { slot = &z; break; }
    if (!slot) {   // full: evict the oldest
        slot = &s_Zones[0];
        for (Zone& z : s_Zones) if (z.born < slot->born) slot = &z;
    }
    slot->active = true;
    slot->skill = skill;
    slot->x = wx; slot->y = wy;
    slot->born = now;
    slot->lifeMs = lifeMs ? lifeMs : kDefaultLifeMs;
    slot->lastWave = 0;
    slot->seed = now ^ (uint32_t)(skill * 7919);
}

bool Project(float wx, float wy, float wz, float* gx, float* gy)
{
    float wp[3] = { wx, wy, wz };
    int sx = 0, sy = 0;
    Camera_ProjectWorldToScreen(wp, &sx, &sy);
    if (sx < -640 || sx > 1280 || sy < -480 || sy > 960) return false;
    *gx = (float)Screen_ToGLX((float)sx);
    *gy = (float)gWindow.GetHeight() - (float)Screen_ToGLY((float)sy);
    return true;
}

bool HeroPos(float* hx, float* hy)
{
    const unsigned char* hero = (const unsigned char*)(uintptr_t)DAT_07abf5d8;
    if (!hero || !hero[0]) return false;
    *hx = *(const float*)(hero + 0x10);
    *hy = *(const float*)(hero + 0x14);
    return true;
}

bool NearHero(float x, float y)
{
    float hx = 0, hy = 0;
    if (!HeroPos(&hx, &hy)) return true;
    const float dx = x - hx, dy = y - hy;
    return dx * dx + dy * dy <= 2600.0f * 2600.0f;   // BloodGore cull
}

// One ground cell (a world-space quad at terrain height + 2, the
// BloodGore splat offset), drawn as two projected triangles.
void DrawGroundCell(float x0, float y0, float x1, float y1,
                    float r, float g, float b, float alpha)
{
    float gx[4], gy[4];
    const float xs[4] = { x0, x1, x1, x0 };
    const float ys[4] = { y0, y0, y1, y1 };
    for (int i = 0; i < 4; ++i) {
        const float z = RequestTerrainHeight(xs[i], ys[i]) + 2.0f;
        if (!Project(xs[i], ys[i], z, &gx[i], &gy[i])) return;
    }
    Gfx::Color4f(r, g, b, alpha);
    BufferedDraw::Begin(BufferedDraw::Primitive::Triangles);
    BufferedDraw::Vertex2f(gx[0], gy[0]);
    BufferedDraw::Vertex2f(gx[1], gy[1]);
    BufferedDraw::Vertex2f(gx[2], gy[2]);
    BufferedDraw::Vertex2f(gx[0], gy[0]);
    BufferedDraw::Vertex2f(gx[2], gy[2]);
    BufferedDraw::Vertex2f(gx[3], gy[3]);
    BufferedDraw::End();
}

// A rising tongue/spike: a ground-anchored triangle whose tip is
// projected at world height h above the anchor.
void DrawSpike(float wx, float wy, float halfWidth, float h,
               float r, float g, float b, float alpha)
{
    const float gz = RequestTerrainHeight(wx, wy) + 2.0f;
    float bx0, by0, bx1, by1, tx, ty;
    if (!Project(wx - halfWidth, wy, gz, &bx0, &by0)) return;
    if (!Project(wx + halfWidth, wy, gz, &bx1, &by1)) return;
    if (!Project(wx, wy, gz + h, &tx, &ty)) return;
    Gfx::Color4f(r, g, b, alpha);
    BufferedDraw::Begin(BufferedDraw::Primitive::Triangles);
    BufferedDraw::Vertex2f(bx0, by0);
    BufferedDraw::Vertex2f(bx1, by1);
    BufferedDraw::Vertex2f(tx, ty);
    BufferedDraw::End();
}

void TuneSlot(int slotIndex, int lifeTicks, float velX, float velZ)
{
    char* slot = DAT_07abf5f0 + slotIndex * 0x70;
    if (!slot[0] || *(int*)(slot + kSlotType) != kBitmap) return;
    *(int*)(slot + kSlotLife) = lifeTicks;
    *(float*)(slot + kSlotRotation) = (float)(rand() % 360);
    *(float*)(slot + kSlotVelX) = velX;
    *(float*)(slot + kSlotVelY) = 0.0f;
    *(float*)(slot + kSlotVelZ) = velZ;
}

void SpawnMote(float x, float y, float z, const float color[3],
               float scale, int lifeTicks, float velZ)
{
    float pos[3] = { x, y, z };
    float dir[3] = { 0.0f, 0.0f, (float)(rand() % 360) };
    float col[3] = { color[0], color[1], color[2] };
    const int slot = Particle_Spawn(kBitmap, pos, dir, col, 0, scale, 0);
    TuneSlot(slot, lifeTicks, 0.6f + (float)(rand() % 20) * 0.06f, velZ);
}

// Deterministic 0..1 hash scatter so a zone's anchors never move.
float Hash01(uint32_t seed, int i, int k)
{
    uint32_t h = seed ^ (uint32_t)(i * 374761393 + k * 668265263);
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xFFFF) / 65535.0f;
}

void RunSelfTestOnce()
{
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    if (!std::getenv("MU_ZONEVISUALS_SELFTEST")) return;
    float hx = 0, hy = 0;
    if (!HeroPos(&hx, &hy)) {
        std::printf("ZONEVISUALS SELFTEST: SKIP (no hero)\n");
        std::fflush(stdout);
        return;
    }
    const uint32_t now = NowMs();
    Spawn(84, hx + 200.0f, hy, kDefaultLifeMs, now);
    Spawn(85, hx - 200.0f, hy, kDefaultLifeMs, now);
    const bool ok = ActiveZones() == 2;
    std::printf("ZONEVISUALS SELFTEST: %s (zones %d)\n",
                ok ? "PASS" : "FAIL", ActiveZones());
    std::fflush(stdout);
    ClearAll();
}

} // namespace

namespace ZoneVisuals {

void Receive(const uint8_t* msg, int size)
{
    if (!msg || size < 8) return;
    if (msg[0] != 0xC1 || msg[2] != 0xF3 || msg[3] != 0xFF) return;
    const int skill = msg[4];
    if (!IsZoneSkill(skill)) return;
    uint32_t lifeMs = msg[7] ? (uint32_t)msg[7] * 1000u : kDefaultLifeMs;
    if (lifeMs > 10000) lifeMs = 10000;
    const float wx = ((float)msg[5] + 0.5f) * 100.0f;
    const float wy = ((float)msg[6] + 0.5f) * 100.0f;
    Spawn(skill, wx, wy, lifeMs, NowMs());
}

void SpawnLocal(int skill, float worldX, float worldY)
{
    Spawn(skill, worldX, worldY, kDefaultLifeMs, NowMs());
}

int ActiveZones()
{
    const uint32_t now = NowMs();
    int n = 0;
    for (const Zone& z : s_Zones)
        if (z.active && now - z.born < z.lifeMs) ++n;
    return n;
}

void ClearAll()
{
    for (Zone& z : s_Zones) z.active = false;
}

} // namespace ZoneVisuals

void Render_ZoneVisuals(void)
{
    RunSelfTestOnce();
    if (SceneFlag != 5) return;
    if (!CharactersClient) return;
    const uint32_t now = NowMs();

    bool drew = false;
    const auto beginDraw = [&]() {
        if (drew) return;
        drew = true;
        EnableAlphaTest(true);
        EnableAlphaBlend();
        GL_SetAlphaTest('\0');   // DisableTexture: untextured geometry
    };

    for (Zone& z : s_Zones) {
        if (!z.active) continue;
        const uint32_t age = now - z.born;
        if (age >= z.lifeMs) { z.active = false; continue; }  // despawn with the server zone
        if (!NearHero(z.x, z.y)) continue;

        const bool flame = (z.skill == 84);
        // Alpha envelope INSIDE the life: 300 ms in, last 800 ms out.
        float fade = 1.0f;
        if (age < 300) fade = (float)age / 300.0f;
        const uint32_t left = z.lifeMs - age;
        if (left < 800) fade = (float)left / 800.0f;

        beginDraw();

        // Footprint: 7x7 tile cells, rim cells brighter than the fill.
        const float fill[3]  = { flame ? 0.04f : 0.05f, flame ? 0.01f : 0.16f, flame ? 0.06f : 0.04f };
        const float rim[3]   = { flame ? 0.45f : 0.30f, flame ? 0.05f : 0.75f, flame ? 0.08f : 0.22f };
        for (int cx = -3; cx <= 3; ++cx) {
            for (int cy = -3; cy <= 3; ++cy) {
                const bool isRim = (cx == -3 || cx == 3 || cy == -3 || cy == 3);
                const float* c = isRim ? rim : fill;
                DrawGroundCell(z.x + cx * 100.0f - 50.0f, z.y + cy * 100.0f - 50.0f,
                               z.x + cx * 100.0f + 50.0f, z.y + cy * 100.0f + 50.0f,
                               c[0], c[1], c[2], (isRim ? 0.50f : 0.55f) * fade);
            }
        }

        // Rising shapes: 14 hash-anchored tongues/spikes.
        for (int i = 0; i < 14; ++i) {
            const float ax = z.x + (Hash01(z.seed, i, 1) * 2.0f - 1.0f) * 300.0f;
            const float ay = z.y + (Hash01(z.seed, i, 2) * 2.0f - 1.0f) * 300.0f;
            const float flick = 0.75f + 0.25f * std::sin((float)now / 110.0f + (float)i * 1.7f);
            if (flame) {
                const float h = (55.0f + Hash01(z.seed, i, 3) * 85.0f) * flick;
                DrawSpike(ax, ay, 26.0f, h, 0.05f, 0.01f, 0.07f, 0.85f * fade);       // black tongue
                DrawSpike(ax, ay, 12.0f, h * 0.62f, 0.95f, 0.32f, 0.05f, 0.80f * fade); // ember core
            } else {
                const float h = (50.0f + Hash01(z.seed, i, 3) * 75.0f) * (0.9f + 0.1f * flick);
                DrawSpike(ax, ay, 15.0f, h, 0.23f, 0.15f, 0.08f, 0.90f * fade);       // bark root
                DrawSpike(ax, ay, 7.0f, h * 0.8f, 0.35f, 0.80f, 0.25f, 0.85f * fade);  // green vine
            }
        }

        // Engine particle waves (throttled): embers up through the
        // flames / leaf motes up through the roots.
        if (now - z.lastWave >= kParticleWaveMs) {
            z.lastWave = now;
            const float ember[3] = { 0.85f, 0.25f, 0.04f };
            const float ash[3]   = { 0.10f, 0.03f, 0.12f };
            const float leaf[3]  = { 0.35f, 0.85f, 0.28f };
            const float moss[3]  = { 0.15f, 0.45f, 0.12f };
            for (int i = 0; i < 6; ++i) {
                const float px = z.x + ((float)(rand() % 601) - 300.0f);
                const float py = z.y + ((float)(rand() % 601) - 300.0f);
                const float pz = RequestTerrainHeight(px, py) + 12.0f + (float)(rand() % 30);
                if (flame) {
                    const float* c = (i & 1) ? ember : ash;
                    SpawnMote(px, py, pz, c, 0.10f + (float)(rand() % 9) * 0.015f,
                              10 + (rand() % 6), 1.6f + (float)(rand() % 12) * 0.15f);
                } else {
                    const float* c = (i & 1) ? leaf : moss;
                    SpawnMote(px, py, pz, c, 0.11f + (float)(rand() % 9) * 0.015f,
                              12 + (rand() % 6), 1.0f + (float)(rand() % 10) * 0.12f);
                }
            }
        }
    }

    if (drew) {
        Gfx::Color4f(1.0f, 1.0f, 1.0f, 1.0f);
        GL_ResetState();
    }
}
