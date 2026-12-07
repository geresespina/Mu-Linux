#include <cstdint>
// HUD_Pass5.cpp — port of sub_4BD650, the largest HUD pass (3734 bytes).
//
// Despite its size, sub_4BD650 is structurally simple — most of the byte
// budget is taken by the *6 anti-tamper hash-table dances* on
// CharacterMachine that the engine inserts before/after every block of
// state reads.  The actual render work is straightforward:
//
//   1. Read HP/Mana from CharacterAttribute (cur+28/30, max+32/34) and
//      compute the empty-fraction for the orb fill.
//   2. Trigger PlayBuffer(34) (low-HP klaxon) when HP fraction < 20%.
//   3. Render HP orb bitmap (234 normal / 247 poisoned) at (97, 432).
//   4. Render MP orb bitmap (235) at (489, 432).
//   5. Hover-tooltips for HP/MP orbs (GlobalText[358]/[359]).
//   6. 4 action buttons (party/character/inventory/guild) at (348/379/410/582)
//      with hover tooltips (GlobalText[361..364]) and pressed-state bitmaps
//      (236/237/238/250) when the corresponding *Opened flag is set.
//   7. Skill-bar render via sub_4BB940 (the 5×4 grid of skills + the main
//      weapon icon at slot 913) when the skill list is unlocked
//      (CharacterAttribute+86 != 0).
//   8. Coin / kill counters from Hero+904 / Hero+908 at (24, 462) and
//      (48, 462).
//   9. Cur HP / Cur MP numbers at (100, 467) and (540, 467).
//  10. Three item-count badges (potions slots) via sub_482E40 at x=226, 257, 288.
//  11. EndBitmap.
//
// All anti-tamper inner blocks gate on `CharacterMachine && dword_55C9BD4`
// — both 0 by default in our build, so the hash-table noise is skipped.
//
// =============================================================================

#include "stdafx.h"
#include "Render/Gfx.h"
#include "Platform/Text.h"
#include "Game/HeroVitals.h"
#include "UI/RenaHud.h"
#include "globals.h"
#include "structs.h"
#include "functions.h"

// External helpers ported in earlier passes.
extern "C" int    GetScreenWidth(void);
extern "C" SIZE*  __cdecl Text_MeasureBox(int, int, const char*, int, char, int);
extern "C" double __cdecl RenderNumber2D(float, float, int, float, float);
void RenderNumberCentered(float centerX, float y, int num);
extern "C" void   __cdecl RenderTipText(int, int, const char*);
extern "C" void   __cdecl SeedQuickPotionTypesFromInventory(void);
// PartyOpened/GuildOpened now #defined in globals.h to DAT_07eaa11x bytes.

#define ItemAttribute  ((ITEM_ATTRIBUTE*)DAT_07d78068)
#define byte_7DB870C   DAT_07db870c
#define dword_559C60   (&DAT_00559c60)
#define dword_559C64   DAT_00559c64
#define dword_559C68   DAT_00559c68
#define byte_559C6C    DAT_00559c6c

// Inventory grid pool — same one HUD_Pass3.cpp's sub_482850 walks.
extern "C" BYTE  OffsetInventoryItems[];

static bool HUD_IsQuestPanelOpenRuntime(void)
{
    return (g_csQuest != 0) &&
           (*(BYTE*)((uintptr_t)g_csQuest + 0x1C87F) != 0);
}

static bool HUD_IsGoldenArcherPanelRuntime(void)
{
    return (GoldenArcherOpenType != 0 && GoldenArcherOpenType != 3);
}

static bool HUD_IsInventoryFamilyActive(void)
{
    return InventoryOpened || CharacterOpened || ShopOpened ||
           WarehouseOpened || ChaosMixOpened || TradeOpened ||
           EventWindowOpened || GuildCreatorOpened ||
           HUD_IsGoldenArcherPanelRuntime() || (ServerDivisionOpened != 0) ||
           HUD_IsQuestPanelOpenRuntime();
}

static bool HUD_IsGuildFamilyActive(void)
{
    return GuildOpened || GuildCreatorOpened;
}

// =============================================================================
// sub_482E40 — count inventory items matching a quick-slot category.
// The original walks its inventory grid.  In this port the authoritative
// inventory storage is OffsetInventoryItems, which is also what renders the
// hotbar and receives every server inventory update.
// =============================================================================
extern "C" int __cdecl sub_482E40(int a1)
{
    char countAsStacks = 0;
    int rangeHi = a1;
    int rangeLo = a1;

    if (a1 == 0) {
        rangeHi = dword_559C60[0];
        switch (rangeHi) {
        case 456:
            rangeLo = rangeHi;
            break;
        case 457:
        case 458:
        case 468:
            countAsStacks = 1;
            rangeLo = rangeHi;
            break;
        default:
            if (rangeHi >= 452 && rangeHi <= 454) {
                rangeHi = 454;
                rangeLo = 452;
            } else {
                rangeHi = 451;
                rangeLo = 448;
            }
            break;
        }
    } else if (a1 == 1) {
        rangeHi = dword_559C64;
        switch (rangeHi) {
        case 456:
            rangeLo = rangeHi;
            break;
        case 457:
        case 458:
        case 468:
            countAsStacks = 1;
            rangeLo = rangeHi;
            break;
        default:
            if (rangeHi >= 448 && rangeHi <= 451) {
                rangeHi = 451;
                rangeLo = 448;
            } else {
                rangeHi = 454;
                rangeLo = 452;
            }
            break;
        }
    } else if (a1 == 2) {
        rangeHi = dword_559C68;
        // IDA: `v2 >= 457 && (v2 <= 458 || v2 == 468)`
        if ((rangeHi >= 457 && rangeHi <= 458) || rangeHi == 468) {
            countAsStacks = 1;
            rangeLo = rangeHi;
        } else if (rangeHi >= 448 && rangeHi <= 451) {
            rangeHi = 451;
            rangeLo = 448;
        } else if (rangeHi >= 452 && rangeHi <= 454) {
            rangeHi = 454;
            rangeLo = 452;
        } else {
            rangeHi = 456;
            rangeLo = 456;
        }
    }

    if (rangeHi < rangeLo) {
        return 0;
    }

    int total = 0;
    // Se conserva la forma legible de `main` (recorrer el inventario como
    // ITEM[64]) en vez del walk de punteros del decompile: son equivalentes —
    // IDA visita cada (tipo buscado, slot) y acá se filtra por rango, y el
    // acumulador `*((std::uint8_t *)v6 - 30)` es el byte +26 = Durability.
    //
    // Lo unico que se corrige es el GATE.  IDA sub_482E40 usa
    // `*((std::int16_t *)v6 - 28) == v9 && *v6 > 0`, donde `*v6` es el campo en
    // slot+56 = ITEM::Key, no Durability.  Coinciden casi siempre porque
    // InsertInventoryItem hace `Key = max(Durability, 1)`, pero no cuando la
    // durabilidad es 0: ahi el item sigue teniendo Key = 1 y el original lo
    // cuenta igual (suma 0, o +1 si countAsStacks).
    const ITEM* inventory = (const ITEM*)OffsetInventoryItems;
    for (int slot = 0; slot < 64; ++slot) {
        const ITEM& item = inventory[slot];
        if (item.Type < rangeLo || item.Type > rangeHi || (int)item.Key <= 0) {
            continue;
        }
        if (countAsStacks) {
            ++total;
        } else {
            total += item.Durability;
        }
    }
    return total;
}


// =============================================================================
// sub_4BB940 — render a single skill icon.
//   Height — skill slot index (0..19) cast to float in IDA.
//   x, y   — screen position (passed as float-cast-of-int).
//   a4     — icon width  (32)
//   a5     — icon height (36)
//
// Reads the skill type at CharacterAttribute[+slot+87].  When non-zero:
//   * Tints special skill type 47 red unless a pet is equipped (Hero+696
//     in {818, 819}).
//   * Renders bitmap 298 with UV indexed by skill type modulo 8x16.
//   * Renders the keybind digit (0..9) at the bottom-right when
//     CharacterAttribute[SelectedHero*64 + slot + 215] != 255.
// =============================================================================
extern "C" void __cdecl sub_4BB940(float HeightArg, float xArg, float yArg,
                                   int a4, int a5)
{
    if (!CharacterAttribute || !Hero) return;

    int slot = (int)HeightArg;
    BYTE* CA = (BYTE*)CharacterAttribute;
    int v10 = *(unsigned char*)(CA + slot + 87);
    if (!v10) return;

    if (v10 == 47) {
        WORD heroFlag = *(WORD*)((BYTE*)(uintptr_t)Hero + EntityOffset(696));
        if (heroFlag != 818 && heroFlag != 819) {
            Gfx::Color3f(1.0f, 0.5f, 0.5f);
        }
    }

    float fx = (float)(int)xArg;
    float fy = (float)(int)yArg;
    float fw = (float)a4;
    float fh = (float)a5;

    if (v10 >= 62 && v10 <= 71) {
        // MEAMU 2026-11-17 (Biju Powers): beast actives -- cell of
        // the BijuPowers atlas (bitmap 0x102, 5x2 grid of glyphs),
        // same draw as RenderSkillIcon in UI_SkillHotkeys.cpp.
        const int cell = v10 - 62;
        const float cellU = (float)(cell % 5) * 0.2f;
        const float cellV = (float)(cell / 5) * 0.5f;
        GL_DrawTexture(0x102, fx, fy, fw, fh, cellU + 0.002f, cellV + 0.002f, 0.196f, 0.496f, 1, 1);
    } else if (v10 == 57) {
        // MEAMU 2026-11-18 (Train 6 prep): Omni Buff -- the last
        // mode-band skill with no dedicated texture; it fell to the
        // stock atlas (index 56 -> row 7, off the 256px texture).
        // Dedicated texture (bitmap 0x0ca), same as the other modes.
        GL_DrawTexture(0x0ca, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 58) {
        // MEAMU 2026-11-15: Mangekyou Sharingan -- no cell exists in
        // the 256px Skill.jpg atlas for skill 58 (row 7 is off the
        // texture), so it draws its dedicated texture (bitmap 299)
        // full-frame, then falls through to the keybind digit.
        GL_DrawTexture(299, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 59) {
        // MEAMU 2026-11-17: Sage Mode -- dedicated texture
        // (the leaf mark) full-frame, same as 58.
        // MEAMU 2026-11-17 (Train 6): bitmap 0x134 (308). Train 5's
        // 0x5F1 sat inside the ContentCatalog texture region (the
        // catalog allocator marches upward from 1450), so a catalog
        // texture overwrote it in-game; bitmap 300 is BITMAP_HIDE.
        // 0x134 is a verified-free gap below the catalog region and
        // below the equipment allocator base 0x136 -- see the loader
        // in Model_SkillEffects.cpp.
        GL_DrawTexture(0x134, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 60) {
        // MEAMU 2026-11-17 (Train 4): Jinchuriki Mode -- dedicated
        // texture (the chakra-cloak flame) full-frame.
        // MEAMU 2026-11-17 (Train 6): bitmap 0x135 (309), NOT 301 --
        // 301 (0x12d) is BITMAP_SKIN (player skin variant 0).
        GL_DrawTexture(0x135, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 72 || v10 == 76) {
        // MEAMU 2026-11-18 (Train 3): Biju Bond -- ignites Jinchuriki
        // Mode, so it draws the Jinchuriki texture (0x135), as BuffBar.
        // MEAMU 2026-11-18 (Train 6 prep): 76 Biju Legion rides the
        // same texture (the soul-pet family icon).
        GL_DrawTexture(0x135, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 73) {
        // MEAMU 2026-11-18 (Train 3): Chakra Cloak -- dedicated
        // texture (bitmap 0x0c8), see Model_SkillEffects.cpp.
        GL_DrawTexture(0x0c8, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 74) {
        // MEAMU 2026-11-18 (Train 3): Perfect Susanoo shares the
        // Biju form bit and draws the Biju texture (0x106); the
        // model is its identity (no new icon, per design).
        GL_DrawTexture(0x106, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 75) {
        // MEAMU 2026-11-18 (Train 3): Dragon Sage Mode -- dedicated
        // texture (bitmap 0x0c9), see Model_SkillEffects.cpp.
        GL_DrawTexture(0x0c9, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 78) {
        // MEAMU 2026-11-21 (Train 101): Super Healing -- the Sage
        // leaf (0x134), its Senju mode family.
        GL_DrawTexture(0x134, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 79) {
        // MEAMU 2026-11-21 (Train 101): Super Defense -- the
        // Mangekyou texture (299), its Uchiha mode family.
        GL_DrawTexture(299, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 80 || v10 == 83 || v10 == 84) {
        // MEAMU 2026-11-21 (Train 108): Amaterasu / Tsukuyomi --
        // the Mangekyou texture (299), their Uchiha family.
        // MEAMU 2026-12-04 (Train 144): + 84 Black Flame Zone, same family.
        GL_DrawTexture(299, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 81 || v10 == 85) {
        // MEAMU 2026-11-21 (Train 108): Deep Forest Bloom -- the
        // Sage leaf (0x134), its Senju family.
        // MEAMU 2026-12-04 (Train 144): + 85 Forest Trap, same family.
        GL_DrawTexture(0x134, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 82) {
        // MEAMU 2026-11-21 (Train 108): Thousand Hands -- the
        // form texture (0x106), like the other form skills.
        GL_DrawTexture(0x106, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 86) {
        // MEAMU 2026-12-05 (Train 146): Verdant Colossus -- the
        // form texture (0x106), like the other form skills.
        GL_DrawTexture(0x106, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else if (v10 == 61) {
        // MEAMU 2026-11-17 (Train 4): Biju Mode -- dedicated texture
        // (the tailed-beast eye) full-frame.
        // MEAMU 2026-11-17 (Train 6): bitmap 0x106 (262), NOT 302 --
        // 302 (0x12e) is the player skin variant 1 texture.
        GL_DrawTexture(0x106, fx, fy, fw, fh, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1);
    } else {
    float v_uv = (float)((double)(a5 * ((v10 - 1) / 8)) * 0.00390625);
    float u_uv = (float)((double)(a4 * ((v10 - 1) % 8)) * 0.00390625);
    float uW   = fw * 0.00390625f;
    float vH   = (fh - 1.0f) * 0.00390625f;
    GL_DrawTexture(298, fx, fy, fw, fh, u_uv, v_uv, uW, vH, 1, 1);
    }

    // Keybind digit per-hero.
    BYTE keybind = *(unsigned char*)(CA + (SelectedHero << 6) + slot + 215);
    if (keybind != 255) {
        RenderNumber2D(fx + 4.0f, fy + 26.0f, keybind, 9.0f, 10.0f);
    }
    byte_559C6C = (char)keybind;
}


// =============================================================================
// sub_4BD650 — main HUD render: orbs, action buttons, skill bar, counters.
// =============================================================================
extern "C" void __cdecl Render_HudPass_4BD650_(void);
void __cdecl Render_HudPass_4BD650_(void)
{
    if (!CharacterAttribute) return;

    // Keep the quick potion categories aligned with the real inventory state.

    BYTE* CA = (BYTE*)CharacterAttribute;

    // Read HP/Mana max+cur.  The engine clamps cur values to max so the
    // orb bar can't render past its full height.
    // DESVIACION (DLL PrintPlayer.cpp): valores de 32 bits (CHeroVitals).
    int max_HP = (int)gHeroVitals.GetMax(VITAL_LIFE);
    int cur_HP = (int)gHeroVitals.GetCurrent(VITAL_LIFE);
    if (cur_HP >= max_HP) cur_HP = max_HP;

    int max_MP = (int)gHeroVitals.GetMax(VITAL_MANA);
    int cur_MP = (int)gHeroVitals.GetCurrent(VITAL_MANA);
    if (cur_MP >= max_MP) cur_MP = max_MP;

    int empty_HP = max_HP - cur_HP;
    int empty_MP = max_MP - cur_MP;
    double hp_frac = max_HP > 0 ? (double)empty_HP / (double)max_HP : 0.0;
    double mp_frac = max_MP > 0 ? (double)empty_MP / (double)max_MP : 0.0;

    // Low-HP audio cue (< 20% HP remaining).
    if (max_HP > 0 && (double)cur_HP / (double)max_HP < 0.2) {
        // PlayBuffer(34, 0, 0) — soft skip; sound system not always wired.
    }

    // MEAMU TRAIN 7 (2026-11-19): this pass's textured draws trust
    // inherited GL state -- 2257 field defect: the bottom bar's
    // centre slots/buttons rendered dark after mode casts (the
    // world/sprite passes leave blend + colour state behind and
    // this pass never normalized it). Normalize at the boundary,
    // the same cure Train 6 applied at the chat-box exit.
    GL_ResetState();
    Gfx::Color4f(1.0f, 1.0f, 1.0f, 1.0f);

    // ── HP orb (left) ────────────────────────────────────────────────────────
    double v19 = hp_frac * 48.0;
    float va  = (float)(v19 * 0.015625);   // u offset into orb texture
    float HpHeight = 48.0f - va;
    float yHp = (float)(v19 + 432.0);
    bool poisoned = (Hero && (*(BYTE*)((BYTE*)(uintptr_t)Hero + 120) & 1) == 1);
    GL_DrawTexture(poisoned ? 247 : 234,
                 97.0f, yHp, 53.0f, HpHeight,
                 0.0f, va, 0.828125f, 0.75f, 1, 1);

    // HP tooltip on hover.
    if ((double)MouseX >= 97.0 && (double)MouseX < 150.0 &&
        (double)MouseY >= 432.0 && (double)MouseY < 480.0) {
        CHAR Buffer[100];
        Platform::TextFormat(Buffer, GlobalText[358], cur_HP, max_HP);
        RenderTipText(103, 419, Buffer);
    }

    // ── MP orb (right) ───────────────────────────────────────────────────────
    double v22 = mp_frac * 48.0;
    float v94 = (float)(v22 * 0.015625);
    float MpHeight = 48.0f - v94;
    float yMp = (float)(v22 + 432.0);
    GL_DrawTexture(235, 489.0f, yMp, 53.0f, MpHeight,
                 0.0f, v94, 0.828125f, 0.75f, 1, 1);

    if ((double)MouseX >= 489.0 && (double)MouseX < 542.0 &&
        (double)MouseY >= 432.0 && (double)MouseY < 480.0) {
        CHAR Buffer[100];
        Platform::TextFormat(Buffer, GlobalText[359], cur_MP, max_MP);
        RenderTipText(495, 419, Buffer);
    }

    // ── Action button: Party (348) ───────────────────────────────────────────
    if ((double)MouseX >= 348.0 && (double)MouseX < 372.0 &&
        (double)MouseY >= 452.0 && (double)MouseY < 476.0) {
        RenderTipText(348, 437, GlobalText[361]);
    }
    if (PartyOpened) {
        GL_DrawTexture(236, 348.0f, 452.0f, 24.0f, 24.0f, 0.0f, 0.0f, 0.75f, 0.75f, 1, 1);
    }

    // ── Action button: Character (379) ───────────────────────────────────────
    if ((double)MouseX >= 379.0 && (double)MouseX < 403.0 &&
        (double)MouseY >= 452.0 && (double)MouseY < 476.0) {
        RenderTipText(379, 437, GlobalText[362]);
    }
    if (CharacterOpened) {
        GL_DrawTexture(237, 379.0f, 452.0f, 24.0f, 24.0f, 0.0f, 0.0f, 0.75f, 0.75f, 1, 1);
    }

    // ── Action button: Inventory (410) ───────────────────────────────────────
    if ((double)MouseX >= 410.0 && (double)MouseX < 434.0 &&
        (double)MouseY >= 452.0 && (double)MouseY < 476.0) {
        RenderTipText(410, 437, GlobalText[363]);
    }
    if (InventoryOpened) {
        GL_DrawTexture(238, 410.0f, 452.0f, 24.0f, 24.0f, 0.0f, 0.0f, 0.75f, 0.75f, 1, 1);
    }

    // ── Action button: Guild (582) ───────────────────────────────────────────
    if ((double)MouseX >= 582.0 && (double)MouseX < 634.0 &&
        (double)MouseY >= 459.0 && (double)MouseY < 477.0) {
        RenderTipText(582, 444, GlobalText[364]);
    }
    if (GuildOpened) {
        GL_DrawTexture(250, 582.0f, 459.0f, 52.0f, 18.0f, 0.0f, 0.0f, 0.8125f, 0.5625f, 1, 1);
    }

    // ── Skill bar (when CharacterAttribute+86 != 0) ──────────────────────────
    if (CA[86]) {
        bool hoveredSkill = false;
        Gfx::Color3f(1.0f, 0.9f, 0.8f);
        // Main weapon skill icon.
        BYTE mainSlot = *(unsigned char*)((BYTE*)(uintptr_t)Hero + EntityOffset(913));
        float mainSkill = (float)mainSlot;
        sub_4BB940(mainSkill, 304.0f, 444.0f, 32, 36);
        if ((double)MouseX >= 304.0 && (double)MouseX < 336.0 &&
            (double)MouseY >= 444.0 && (double)MouseY < 480.0) {
            DAT_0055a3e4 = (DWORD)mainSlot;
            DAT_07ea840c = 320;
            DAT_07ea8408 = 444;
            DAT_07d78094 = 1;
            hoveredSkill = true;
        }

        if (byte_7DB870C) {
            // Grilla de skills: hasta 60 slots (MAX_SKILL_LIST del server).
            // Filas de 20 centradas, apiladas hacia arriba desde y=370 —
            // la fila 0 queda exactamente donde siempre estuvo la tira
            // unica (20 iconos x 32px = los 640px del area UI). El
            // hit-test espejo vive en Chat_InputTick con la misma
            // matematica; el total visible se cuenta desde el array
            // (no desde CA[86]) para que render e input nunca discrepen.
            int slotCount = 0;
            for (int i = 0; i < 60; ++i) {
                if (CA[87 + i]) ++slotCount;
            }
            int v92 = 0;
            int slotIdx = 0;
            do {
                if (CA[slotIdx + 87]) {
                    int row = v92 / 20;
                    int col = v92 - row * 20;
                    int rowCount = slotCount - row * 20;
                    if (rowCount > 20) rowCount = 20;
                    double xCenter = 320.0 - (double)rowCount * 16.0 + (double)col * 32.0;
                    float iconY = 370.0f - (float)row * 36.0f;
                    if (slotIdx == mainSlot) {
                        Gfx::Color3f(1.0f, 0.9f, 0.8f);
                    } else {
                        Gfx::Color3f(0.6f, 0.7f, 0.8f);
                    }
                    sub_4BB940((float)slotIdx, (float)(int)xCenter, iconY, 32, 36);
                    if (!hoveredSkill &&
                        (double)MouseX >= xCenter && (double)MouseX < xCenter + 32.0 &&
                        (double)MouseY >= (double)iconY && (double)MouseY < (double)iconY + 36.0) {
                        DAT_0055a3e4 = (DWORD)slotIdx;
                        DAT_07ea840c = (DWORD)((int)xCenter + 16);
                        DAT_07ea8408 = (DWORD)(int)iconY;
                        DAT_07d78094 = 1;
                        hoveredSkill = true;
                    }
                    ++v92;
                }
                ++slotIdx;
            } while (slotIdx < 60);
        }
        if (!hoveredSkill && (int)DAT_0055a3e4 >= 0 && (int)DAT_0055a3e4 < 60) {
            DAT_0055a3e4 = 0xFFFFFFFF;
        }
    }

    // ── Coin / kill counters at (24,462) and (48,462) ────────────────────────
    // IDA (sub_4BD650) hace `EnableAlphaTest(1)` justo antes del
    // `glColor3f(0.6, 0.6, 0.6)`.  Los digitos salen del TGA `FontTest` (bitmap
    // 1) y necesitan SRC_ALPHA/ONE_MINUS_SRC_ALPHA; sin la llamada heredarian el
    // estado del pase anterior (blend apagado) y los texeles transparentes se
    // pintarian negros.  0x511680 -> GL_SetBlendSrcOver en este arbol.
    GL_SetBlendSrcOver(1);

    int v53 = *(int*)((BYTE*)(uintptr_t)Hero + EntityOffset(904));
    Gfx::Color3f(0.6f, 0.6f, 0.6f);
    RenderNumber2D(24.0f, 462.0f, v53, 8.0f, 9.0f);

    int v62 = *(int*)((BYTE*)(uintptr_t)Hero + EntityOffset(908));
    RenderNumber2D(48.0f, 462.0f, v62, 8.0f, 9.0f);

    // ── HP / MP cur values ───────────────────────────────────────────────────
    Gfx::Color3f(1.0f, 0.95f, 0.75f);
    // DESVIACION: centrados en su esfera (97..150 y 489..542) y con 32 bits.
    // El 0.97k los dibuja en x=100 y x=540, y con 5 cifras el de mana se
    // pisa con el de AG (el DLL lo corría 20 px).
    RenderNumberCentered(123.5f, 467.0f, (int)gHeroVitals.GetCurrent(VITAL_LIFE));
    RenderNumberCentered(515.5f, 467.0f, (int)gHeroVitals.GetCurrent(VITAL_MANA));

    // ── Three item-count badges (potion / arrow / etc) at x=226, 257, 288 ───
    for (int i = 0; i < 3; ++i) {
        int v81 = sub_482E40(i);
        if (v81 > 0) {
            float x_pos = (float)(i) * 31.0f + 226.0f;
            RenderNumber2D(x_pos, 447.0f, v81, 9.0f, 10.0f);
        }
    }

    // ── MEAMU Train 8: Rena balance number (bottom-left corner of
    // the bar; the matching item icon rides the hotbar 3D pass —
    // see UI/RenaHud). No-op until the GS pushes a balance.
    RenaHud::RenderNumber2D();

    GL_End2D();   // EndBitmap
}

// AntiTamper_HashMaintain_C → sub_4BD650.
void AntiTamper_HashMaintain_C(void) { Render_HudPass_4BD650_(); }
