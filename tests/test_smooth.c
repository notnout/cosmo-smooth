/*
 * test_smooth.c -- Host regression tests for cosmo-smooth's EGA + 70 Hz
 *                  compositor invariants (compiled with ASan + UBSan).
 *
 * Prevents whole categories of regressions:
 *   1. Intensity-plane effects (cave light beams, translucent sprites) must
 *      NEVER occlude Cosmo or smooth sprites, and must brighten (|= 8) them
 *      both when stationary and during smooth scrolling.
 *   2. Direct-to-active-page world writes (in-game textboxes, hint dialogs,
 *      Ep1 Level 11 cliffhanger, Ep2 Duke Nukum rescue, pause/help menus)
 *      must automatically bake smooth sprites into EGA VRAM and show the live
 *      EGA textbox instead of overwriting it with a stale motion snapshot.
 *   3. Direct-to-active-page HUD writes (rows 152..199) must update the HUD
 *      immediately without interrupting 70 Hz smooth world scrolling.
 *   4. Screen-space overlays (DEMO sign) stay locked during camera scrolls
 *      and are unaffected by world light beams.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cosmo/ega.h"
#include "cosmo/video.h"
#include "dos_hw.h"

/* ------------------------------------------------------------------------ */
/* Mock DOS hardware layer for host testing                                 */
/* ------------------------------------------------------------------------ */

static uint8_t mock_vga_fb[EGA_SCREEN_W * EGA_SCREEN_H];
static uint64_t mock_pit_ticks = 100000ULL;
static uint32_t mock_irq8 = 1;

uint8_t  hw_inb(uint16_t port) { (void)port; return 0; }
void     hw_outb(uint16_t port, uint8_t value) { (void)port; (void)value; }
void     hw_cli(void) {}
void     hw_sti(void) {}
uint32_t hw_save_flags(void) { return 0; }
void     hw_restore_flags(uint32_t flags) { (void)flags; }
void     hw_vga_set_mode(uint8_t mode) { (void)mode; }
void     hw_vga_set_dac(uint8_t i, uint8_t r, uint8_t g, uint8_t b)
{ (void)i; (void)r; (void)g; (void)b; }
uint8_t *hw_vga_framebuffer(void) { return mock_vga_fb; }
void     hw_install_irqs(dos_irq_callback t, dos_irq_callback k) { (void)t; (void)k; }
void     hw_set_kbd_hook(int enabled) { (void)enabled; }
void     hw_restore_irqs(void) {}
void     hw_request_chain_int8(void) {}
void     hw_request_chain_int9(void) {}
int      hw_in_isr(void) { return 0; }
void     hw_set_pit0_divisor(uint16_t d) { (void)d; }
uint32_t hw_irq8_count(void) { return mock_irq8; }
uint64_t hw_read_pit_ticks(void) { return mock_pit_ticks; }
void     hw_delay_us(unsigned us) { (void)us; }
int      hw_getch(void) { return 0; }

/* Stubs needed by lowlevel_ega.c */
uint16_t yOffsetTable[25] = {
    0, 320, 640, 960, 1280, 1600, 1920, 2240, 2560, 2880, 3200, 3520, 3840,
    4160, 4480, 4800, 5120, 5440, 5760, 6080, 6400, 6720, 7040, 7360, 7680
};

void platform_page_flipped(void) {}

/* Lowlevel EGA routines under test */
extern void SelectDrawPage(uint16_t page_num);
extern void BeginPreviewPlayerFrame(void);
extern int  BeginPreviewPlayer(int x, int y);
extern void DrawPreviewPlayerTile(const uint8_t *pixels, uint16_t x, uint16_t y, int white);
extern int  BeginPreviewStar(uint32_t identity, int x, int y, int spin);
extern void DrawPreviewStarTile(const uint8_t *pixels, uint16_t x, uint16_t y);
extern int  BeginPreviewOverlay(void);
extern void DrawPreviewOverlayTile(const uint8_t *pixels, uint16_t x, uint16_t y);
extern void LightenScreenTileWest(uint16_t x, uint16_t y);
extern void LightenScreenTile(uint16_t x, uint16_t y);
extern void LightenScreenTileEast(uint16_t x, uint16_t y);
extern void DrawSpriteTileTranslucent(uint8_t *src, uint16_t x, uint16_t y);
extern void DrawSpriteTile(uint8_t *src, uint16_t x, uint16_t y);

/* Build a solid 8x8 masked sprite tile of color `c` (0..15). */
static void make_solid_sprite_tile(uint8_t tile[40], uint8_t color)
{
    int row;
    for (row = 0; row < 8; ++row) {
        tile[row * 5 + 0] = 0x00; /* opaque */
        tile[row * 5 + 1] = (color & 1u) ? 0xFF : 0x00;
        tile[row * 5 + 2] = (color & 2u) ? 0xFF : 0x00;
        tile[row * 5 + 3] = (color & 4u) ? 0xFF : 0x00;
        tile[row * 5 + 4] = (color & 8u) ? 0xFF : 0x00;
    }
}

static void fill_page_solid_color(uint16_t page, uint8_t color)
{
    uint32_t base = (uint32_t)page * EGA_PAGE_SIZE;
    int p;
    for (p = 0; p < 4; ++p) {
        memset(&ega.vram[p][base], (color & (1u << p)) ? 0xFF : 0x00, EGA_PAGE_BYTES);
    }
    /* Mark preview backdrop mask as solid background */
    for (unsigned y = 0; y < EGA_SCREEN_H; ++y) {
        uint8_t *row = video_preview_mask_row(page, y);
        if (row) memset(row, 0xFF, 40);
    }
}

static void flip_frame(uint16_t page, uint16_t scroll_x, uint16_t scroll_y)
{
    ega_select_active_page((uint8_t)page);
    video_capture_motion_frame(scroll_x, scroll_y, true, false, 13);
}

static void step_idle(uint64_t delta_ticks)
{
    mock_pit_ticks += delta_ticks;
    mock_irq8++;
    dos_video_idle();
}

/* ------------------------------------------------------------------------ */
/* Test 1: Cave light beams & translucent sprites never hide Cosmo/objects  */
/* ------------------------------------------------------------------------ */
static void test_light_beams_and_translucent_sprites(void)
{
    uint8_t green_tile[40];  /* color 2 (green -> brightened becomes 10) */
    uint8_t red_tile[40];    /* color 4 (red -> brightened becomes 12) */
    uint8_t white_ov[40];    /* color 7 (light gray, stays 7 in overlay) */
    uint8_t mask_tile[40];

    make_solid_sprite_tile(green_tile, 2);
    make_solid_sprite_tile(red_tile, 4);
    make_solid_sprite_tile(white_ov, 7);
    make_solid_sprite_tile(mask_tile, 1);

    ega_init();
    ega_out_byte(EGA_PORT_SEQ_INDEX, 0x02); /* match SetVideoMode(0x0D) / DrawLights() */
    video_init("test", 1, false);
    video_set_motion_interpolation(true);

    /* Frame 0 on page 0: Cosmo at tile (10, 6), enemy/spike at tile (12, 6),
     * light beam covering tiles (9,6) west-edge, (10,6) middle, (11,6) east-edge,
     * and translucent sprite at (12,6). Overlay DEMO at (10,6) should stay unlit. */
    SelectDrawPage(0);
    fill_page_solid_color(0, 1);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(9, 5));
    DrawPreviewPlayerTile(green_tile, 10, 6, 0);
    assert(BeginPreviewStar(1, 11, 5, 0));
    DrawPreviewStarTile(red_tile, 12, 6);
    assert(BeginPreviewOverlay());
    DrawPreviewOverlayTile(white_ov, 10, 2); /* DEMO overlay inside a beam */

    /* Draw light beams AFTER Cosmo & star (just like DrawLights() in game1.c) */
    LightenScreenTileWest(9, 6);
    LightenScreenTile(10, 6);
    LightenScreenTileEast(11, 6);
    LightenScreenTile(10, 2); /* beam passing behind DEMO overlay */
    DrawSpriteTileTranslucent(mask_tile, 12, 6);

    flip_frame(0, 10, 10);

    /* Cosmo at (10,6) -> pixel (84, 52): MUST be visible AND brightened (2 | 8 = 10)! */
    assert(mock_vga_fb[52 * 320 + 84] == 10);
    /* Enemy/spike at (12,6) -> pixel (100, 52) behind translucent sprite: 4 | 8 = 12! */
    assert(mock_vga_fb[52 * 320 + 100] == 12);
    /* DEMO overlay at (10,2) -> pixel (84, 20): MUST remain unlit (7)! */
    assert(mock_vga_fb[20 * 320 + 84] == 7);

    /* Frame 1 on page 1: camera scrolls right by 1 tile (scrollX 10 -> 11),
     * Cosmo and enemy move left by 1 tile on screen (10->9, 12->11),
     * light beam moves with terrain (10->9), translucent sprite at (11,6). */
    mock_pit_ticks += 110000ULL;
    SelectDrawPage(1);
    fill_page_solid_color(1, 1);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(8, 5));
    DrawPreviewPlayerTile(green_tile, 9, 6, 0);
    assert(BeginPreviewStar(1, 10, 5, 0));
    DrawPreviewStarTile(red_tile, 11, 6);
    LightenScreenTileWest(8, 6);
    LightenScreenTile(9, 6);
    LightenScreenTileEast(10, 6);
    DrawSpriteTileTranslucent(mask_tile, 11, 6);

    flip_frame(1, 11, 10);

    /* Step halfway through the smooth frame (alpha ~ 0.5 -> shifted right by ~4 px) */
    step_idle(55000ULL);
    /* Cosmo shifted ~4 px right from tile 9 (72..80) -> around x=76..84, pixel x=80 y=52 */
    assert(mock_vga_fb[52 * 320 + 80] == 10);
    /* Enemy/spike shifted ~4 px right from tile 11 (88..96) -> pixel x=96 y=52 */
    assert(mock_vga_fb[52 * 320 + 96] == 12);

    printf("PASS: test_light_beams_and_translucent_sprites\n");
}

/* ------------------------------------------------------------------------ */
/* Test 2: Direct-to-active-page textbox (Level 11 fall / Ep2 Duke Nukum)   */
/* ------------------------------------------------------------------------ */
static void test_active_page_textbox_and_hud(void)
{
    uint8_t green_tile[40];
    uint8_t dialog_tile[40];
    uint8_t hud_tile[40];

    make_solid_sprite_tile(green_tile, 2);
    make_solid_sprite_tile(dialog_tile, 14); /* yellow textbox */
    make_solid_sprite_tile(hud_tile, 11);    /* bright cyan HUD update */

    ega_init();
    ega_out_byte(EGA_PORT_SEQ_INDEX, 0x02); /* match SetVideoMode(0x0D) / DrawLights() */
    video_init("test", 1, false);
    video_set_motion_interpolation(true);

    /* Establish smooth scrolling over 2 frames */
    SelectDrawPage(0);
    fill_page_solid_color(0, 1);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(15, 10));
    DrawPreviewPlayerTile(green_tile, 16, 11, 0);
    flip_frame(0, 20, 20);

    mock_pit_ticks += 110000ULL;
    SelectDrawPage(1);
    fill_page_solid_color(1, 1);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(15, 11));
    DrawPreviewPlayerTile(green_tile, 16, 12, 0);
    flip_frame(1, 20, 21);

    /* First verify HUD write (row tile 20 -> y=160..167 >= 152) updates HUD
     * while keeping smooth scrolling alive! */
    SelectDrawPage(1); /* active page */
    DrawSpriteTile(hud_tile, 5, 20);
    step_idle(30000ULL);
    assert(mock_vga_fb[164 * 320 + 44] == 11); /* HUD updated immediately */
    /* Cosmo still smoothly visible at tile (16, 12) or interpolated above it */
    assert(mock_vga_fb[96 * 320 + 132] == 2 || mock_vga_fb[92 * 320 + 132] == 2);

    /* Now simulate ShowE1CliffhangerMessage (Level 11) WITHOUT calling
     * PlatformSetMotionInterpolationPaused(1): draw textbox directly onto
     * active page 1 at tile (10, 4) -> y=32..39 (< 152), then idle like WaitSpinner! */
    SelectDrawPage(1);
    DrawSpriteTile(dialog_tile, 10, 4);
    step_idle(30000ULL);

    /* Textbox MUST be visible on VGA screen (not overwritten by stale motion_current)! */
    assert(mock_vga_fb[36 * 320 + 84] == 14);
    /* Cosmo (at tile 16, 12 -> y=96..103, x=128..135) MUST ALSO remain visible
     * underneath the textbox because smooth sprites were baked into EGA VRAM! */
    assert(mock_vga_fb[100 * 320 + 132] == 2);

    /* Further WaitSpinner idle ticks must NEVER erase the textbox! */
    step_idle(30000ULL);
    step_idle(30000ULL);
    assert(mock_vga_fb[36 * 320 + 84] == 14);
    assert(mock_vga_fb[100 * 320 + 132] == 2);

    printf("PASS: test_active_page_textbox_and_hud\n");
}

/* ------------------------------------------------------------------------ */
/* Test 3: Opaque sprites drawn after translucent clear lighten & occlude   */
/* ------------------------------------------------------------------------ */
static void test_opaque_over_translucent_and_pause_bake(void)
{
    uint8_t green_tile[40];
    uint8_t opaque_wall[40];
    uint8_t mask_tile[40];

    make_solid_sprite_tile(green_tile, 2);
    make_solid_sprite_tile(opaque_wall, 5); /* magenta opaque sprite */
    make_solid_sprite_tile(mask_tile, 1);

    ega_init();
    ega_out_byte(EGA_PORT_SEQ_INDEX, 0x02); /* match SetVideoMode(0x0D) / DrawLights() */
    video_init("test", 1, false);
    video_set_motion_interpolation(true);

    SelectDrawPage(0);
    fill_page_solid_color(0, 1);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(9, 5));
    DrawPreviewPlayerTile(green_tile, 10, 6, 0);
    /* Translucent sprite at (10, 6) then opaque sprite on top at (10, 6) */
    DrawSpriteTileTranslucent(mask_tile, 10, 6);
    DrawSpriteTile(opaque_wall, 10, 6);
    flip_frame(0, 10, 10);

    /* Opaque sprite on top must occlude Cosmo AND clear translucent lighten -> stays 5 */
    assert(mock_vga_fb[52 * 320 + 84] == 5);

    /* Next frame: Cosmo unobstructed at (14, 6), then pause (e.g. Hint Globe / F1 Help).
     * Pausing must bake Cosmo into EGA VRAM so Cosmo doesn't vanish behind the menu. */
    mock_pit_ticks += 110000ULL;
    SelectDrawPage(1);
    fill_page_solid_color(1, 1);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(13, 5));
    DrawPreviewPlayerTile(green_tile, 14, 6, 0);
    flip_frame(1, 10, 10);

    video_pause_motion_interpolation(true);
    /* Active EGA page itself must now contain Cosmo's pixel (2) at tile (14, 6)! */
    assert(mock_vga_fb[52 * 320 + 116] == 2);
    video_pause_motion_interpolation(false);

    printf("PASS: test_opaque_over_translucent_and_pause_bake\n");
}

/* Build an 8x8 additive masked sprite tile (mask=0xFF transparent, OR'ing `color`). */
static void make_additive_sprite_tile(uint8_t tile[40], uint8_t color)
{
    int row;
    for (row = 0; row < 8; ++row) {
        tile[row * 5 + 0] = 0xFF; /* transparent mask bit = 1 -> (existing & 1) | color */
        tile[row * 5 + 1] = (color & 1u) ? 0xFF : 0x00;
        tile[row * 5 + 2] = (color & 2u) ? 0xFF : 0x00;
        tile[row * 5 + 3] = (color & 4u) ? 0xFF : 0x00;
        tile[row * 5 + 4] = (color & 8u) ? 0xFF : 0x00;
    }
}

/* ------------------------------------------------------------------------ */
/* Test 4: EGA additive masked pixels (Ep2 Frozen Duke ice, Ep3 Bear Trap)  */
/* ------------------------------------------------------------------------ */
static void test_additive_masked_pixels_and_mode_reset(void)
{
    uint8_t cosmo_green[40];
    uint8_t ice_glow[40];    /* mask=1, color=9 (bright blue ice edge over Cosmo) */
    uint8_t trap_glow[40];   /* mask=1, color=1 (additive blue pixel in smooth actor) */
    uint8_t opaque_cap[40];

    make_solid_sprite_tile(cosmo_green, 2);
    make_additive_sprite_tile(ice_glow, 9);
    make_additive_sprite_tile(trap_glow, 1);
    make_solid_sprite_tile(opaque_cap, 4);

    ega_init();
    ega_out_byte(EGA_PORT_SEQ_INDEX, 0x02); /* match SetVideoMode(0x0D) / DrawLights() */
    video_init("test", 1, false);
    video_set_motion_interpolation(true);

    SelectDrawPage(0);
    fill_page_solid_color(0, 0);
    BeginPreviewPlayerFrame();
    assert(BeginPreviewPlayer(9, 5));
    DrawPreviewPlayerTile(cosmo_green, 10, 6, 0);
    /* Smooth actor with additive pixel (color=1) at tile (14, 6) inside light beam (|= 8) */
    assert(BeginPreviewStar(1, 13, 5, 0));
    DrawPreviewStarTile(trap_glow, 14, 6);
    LightenScreenTile(14, 6);
    /* Direct-VRAM sprite with additive blue ice (color=9) over Cosmo at (10, 6) */
    DrawSpriteTile(ice_glow, 10, 6);
    /* Another additive tile at (12, 6) subsequently covered by opaque sprite (color=4) */
    DrawSpriteTile(ice_glow, 12, 6);
    DrawSpriteTile(opaque_cap, 12, 6);

    flip_frame(0, 10, 10);

    /* Cosmo (2) behind additive blue ice (| 9) -> 2 | 9 = 11 (bright cyan), exact EGA! */
    assert(mock_vga_fb[52 * 320 + 84] == 11);
    /* Opaque sprite drawn after ice_glow must clear additive planes -> stays 4! */
    assert(mock_vga_fb[52 * 320 + 100] == 4);
    /* Smooth actor additive color=1 on black (0) + light beam (|= 8) -> 9! */
    assert(mock_vga_fb[52 * 320 + 116] == 9);

    /* Toggling smooth off and back on must never leak stale lighten/additive masks. */
    video_set_motion_interpolation(false);
    video_set_motion_interpolation(true);
    mock_pit_ticks += 110000ULL;
    SelectDrawPage(0);
    fill_page_solid_color(0, 2);
    BeginPreviewPlayerFrame();
    flip_frame(0, 10, 10);
    assert(mock_vga_fb[52 * 320 + 84] == 2);
    assert(mock_vga_fb[52 * 320 + 116] == 2);

    printf("PASS: test_additive_masked_pixels_and_mode_reset\n");
}

int main(void)
{
    test_light_beams_and_translucent_sprites();
    test_active_page_textbox_and_hud();
    test_opaque_over_translucent_and_pause_bake();
    test_additive_masked_pixels_and_mode_reset();
    video_shutdown();
    printf("ALL SMOOTH COMPOSITOR TESTS PASSED\n");
    return 0;
}
