/**
 * @file main_test.c
 *
 * Automated test harness for the Cell Phone Demo.
 * Validates the full user journey:
 *   boot -> unlock -> home -> launch each app -> back -> repeat
 * Checks screen stack depth, object tree content, and captures
 * a PNG screenshot of every screen for visual regression.
 *
 * Usage:
 *   build/cellphone_test [output_dir]
 *   # default output: build/screenshots/
 */

#include "lvgl.h"
#include "demos/lv_demos.h"
#include "demos/cellphone/lv_demo_cellphone_common.h"
#include "demos/cellphone/lv_demo_cellphone_home.h"
#include "demos/cellphone/lv_demo_cellphone_lock.h"
#include "demos/cellphone/lv_demo_cellphone_dialer.h"
#include "demos/cellphone/lv_demo_cellphone_calc.h"
#include "demos/cellphone/lv_demo_cellphone_contacts.h"
#include "demos/cellphone/lv_demo_cellphone_navbar.h"
#include "demos/cellphone/lv_demo_cellphone_sms.h"
#include "demos/cellphone/lv_demo_cellphone_music.h"
#include "demos/cellphone/lv_demo_cellphone_photo.h"
#include "demos/cellphone/lv_demo_cellphone_settings.h"
#include "demos/cellphone/lv_demo_cellphone_calllog.h"
#if defined(LV_DEMO_CELLPHONE_SKIN) && LV_DEMO_CELLPHONE_SKIN && LV_USE_SDL
    #include "demos/cellphone/lv_demo_cellphone_skin.h"
#endif

/* Test-only access to private TLSF state for resetting the allocator
 * high-water mark between phases. See mem_reset_peak() below. */
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    #include "../../src/core/lv_global.h"
    #include "../../src/stdlib/builtin/lv_tlsf_private.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*********************
 *      DEFINES
 *********************/
#define SCR_W   CELLPHONE_HOR_RES    /* 240 */
#define SCR_H   CELLPHONE_VER_RES    /* 320 */

/**********************
 *  STATIC VARIABLES
 **********************/
static lv_display_t * s_disp;
static lv_indev_t  *  s_indev;
static int s_pass;
static int s_fail;
static char s_outdir[256] = "build/screenshots";
static bool s_focused_mode;

/* Virtual touch state driven by sim_* helpers */
static lv_indev_state_t s_touch_state = LV_INDEV_STATE_RELEASED;
static lv_point_t       s_touch_point = {0, 0};

/* Snapshot of L2 cache counters at the start of Test 11. The
 * vector-font-cache phase computes a delta against these to gate on
 * Test-11-local hit rate rather than the process-lifetime sum. */
static uint32_t s_l2_hits_pre_test11;
static uint32_t s_l2_misses_pre_test11;

/**********************
 *  TOUCH SIMULATION
 **********************/

static void touch_read_cb(lv_indev_t * indev, lv_indev_data_t * data)
{
    LV_UNUSED(indev);
    data->point = s_touch_point;
    data->state = s_touch_state;
}

static void sim_set_touch_point(int32_t x, int32_t y)
{
#if defined(LV_DEMO_CELLPHONE_SKIN) && LV_DEMO_CELLPHONE_SKIN && LV_USE_SDL
    const cellphone_skin_t * skin = cellphone_skin_active();
    if(skin) {
        x += skin->lcd_x;
        y += skin->lcd_y;
    }
#endif

    s_touch_point.x = x;
    s_touch_point.y = y;
}

/** Advance LVGL by ms milliseconds. */
static void sim_wait(uint32_t ms)
{
    uint32_t frames = ms / 16;
    if(frames < 1) frames = 1;
    for(uint32_t i = 0; i < frames; i++) {
        lv_tick_inc(16);
        lv_timer_handler();
    }
}

/** Read the allocator-tracked peak. Captures every alloc/free along
 *  the path, including transients within a single lv_timer_handler()
 *  call that frame-end polling cannot see. */
static size_t mem_peak_used(void)
{
    lv_mem_monitor_t m;
    lv_mem_monitor(&m);
    return m.max_used;
}

static void print_mem_stats(const char * tag)
{
    lv_mem_monitor_t m;
    lv_mem_monitor(&m);

    size_t used = m.free_size <= m.total_size
                  ? (size_t)(m.total_size - m.free_size)
                  : 0;

    printf("  [mem] %s: used=%zu free=%zu frag=%" LV_PRIu32
           " max=%zu KiB total=%zu\n",
           tag, used, m.free_size, m.frag_pct, mem_peak_used() / 1024,
           m.total_size);
}

static void print_screen_state(const char * tag)
{
    printf("  [state] %s: depth=%d top=%p home=%d dialer=%d calc=%d\n",
           tag,
           cellphone_screen_depth(),
           (void *)cellphone_screen_top(),
           cellphone_screen_top_is(cellphone_home_create),
           cellphone_screen_top_is(cellphone_dialer_create),
           cellphone_screen_top_is(cellphone_calc_create));
}

static void sim_wait_trace(const char * tag, uint32_t ms)
{
    uint32_t frames = ms / 16;
    if(frames < 1) frames = 1;

    printf("  [trace] wait start: %s (%" LV_PRIu32 " ms, %" LV_PRIu32 " frames)\n",
           tag, ms, frames);
    print_screen_state(tag);
    print_mem_stats(tag);

    for(uint32_t i = 0; i < frames; i++) {
        char frame_tag[96];
        lv_snprintf(frame_tag, sizeof(frame_tag), "%s frame %" LV_PRIu32 "/%" LV_PRIu32,
                    tag, i + 1, frames);
        printf("  [trace] %s begin\n", frame_tag);
        lv_tick_inc(16);
        lv_timer_handler();
        printf("  [trace] %s end\n", frame_tag);
        print_screen_state(frame_tag);
        print_mem_stats(frame_tag);
    }

    printf("  [trace] wait done: %s\n", tag);
}

/** Reset the allocator high-water mark to the current usage. Lets a
 *  subsequent lv_mem_monitor().max_used reflect only allocations made
 *  after this point. Used to isolate Test 11's allocator peak from
 *  the test-artifact spike from lv_snapshot_take() in Tests 01-10
 *  (~300 KiB ARGB8888 framebuffer, off in the MCU profile).
 *
 *  Reaches into private TLSF state. Acceptable for test code; if
 *  LVGL gains a public lv_mem_reset_max_used() upstream, switch. */
static void mem_reset_peak(void)
{
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    LV_GLOBAL_DEFAULT()->tlsf_state.max_used =
        LV_GLOBAL_DEFAULT()->tlsf_state.cur_used;
#endif
}

/** Press at (x, y) and hold. */
static void sim_press(int32_t x, int32_t y)
{
    sim_set_touch_point(x, y);
    s_touch_state = LV_INDEV_STATE_PRESSED;
    sim_wait(32);   /* two frames to register */
}

/** Release the touch. */
static void sim_release(void)
{
    s_touch_state = LV_INDEV_STATE_RELEASED;
    sim_wait(32);
}

/** Tap at (x, y): press then release. */
static void sim_click(int32_t x, int32_t y)
{
    sim_press(x, y);
    sim_release();
}

/** Drag from (x1,y1) to (x2,y2) over duration_ms. */
static void sim_drag(int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                     uint32_t duration_ms)
{
    uint32_t steps = duration_ms / 16;
    if(steps < 2) steps = 2;
    sim_press(x1, y1);
    for(uint32_t i = 1; i <= steps; i++) {
        sim_set_touch_point(x1 + (x2 - x1) * (int32_t)i / (int32_t)steps,
                            y1 + (y2 - y1) * (int32_t)i / (int32_t)steps);
        sim_wait(16);
    }
    sim_release();
}

static bool wait_until_depth(int expected_depth, uint32_t timeout_ms)
{
    uint32_t elapsed = 0;
    while(elapsed <= timeout_ms) {
        if(cellphone_screen_depth() == expected_depth) return true;
        sim_wait(16);
        elapsed += 16;
    }

    return cellphone_screen_depth() == expected_depth;
}

static bool wait_until_top(cellphone_screen_create_fn fn, uint32_t timeout_ms)
{
    uint32_t elapsed = 0;
    while(elapsed <= timeout_ms) {
        if(cellphone_screen_top_is(fn)) return true;
        sim_wait(16);
        elapsed += 16;
    }

    return cellphone_screen_top_is(fn);
}

/**********************
 *  PNG WRITER
 **********************/

static uint32_t s_crc32_table[256];
static int s_crc32_inited;

static void crc32_init(void)
{
    if(s_crc32_inited) return;
    for(uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for(int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        s_crc32_table[n] = c;
    }
    s_crc32_inited = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t * d, size_t len)
{
    crc ^= 0xFFFFFFFF;
    for(size_t i = 0; i < len; i++)
        crc = s_crc32_table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

static void put32be(uint8_t * p, uint32_t v)
{
    p[0] = (v >> 24);
    p[1] = (v >> 16);
    p[2] = (v >> 8);
    p[3] = v;
}

static void png_chunk(FILE * f, const char * type,
                      const uint8_t * data, uint32_t len)
{
    uint8_t h[8];
    put32be(h, len);
    memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if(data && len) fwrite(data, 1, len, f);
    uint32_t c = crc32_update(0, (const uint8_t *)type, 4);
    if(data && len) c = crc32_update(c, data, len);
    uint8_t cb[4];
    put32be(cb, c);
    fwrite(cb, 1, 4, f);
}

static void write_png(const char * path, const uint8_t * buf, int w, int h)
{
    crc32_init();
    FILE * f = fopen(path, "wb");
    if(!f) {
        printf("  ERROR: cannot write %s\n", path);
        return;
    }

    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);

    uint8_t ihdr[13];
    put32be(ihdr, (uint32_t)w);
    put32be(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;
    ihdr[9] = 6;
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    png_chunk(f, "IHDR", ihdr, 13);

    uint32_t rr = 1 + (uint32_t)w * 4;
    uint32_t rt = rr * (uint32_t)h;
    uint8_t * raw = malloc(rt);
    for(int y = 0; y < h; y++) {
        uint8_t * d = raw + (uint32_t)y * rr;
        const uint8_t * s = buf + y * w * 4;
        d[0] = 0;
        for(int x = 0; x < w; x++) {
            d[1 + x * 4 + 0] = s[x * 4 + 2]; /* R */
            d[1 + x * 4 + 1] = s[x * 4 + 1]; /* G */
            d[1 + x * 4 + 2] = s[x * 4 + 0]; /* B */
            d[1 + x * 4 + 3] = s[x * 4 + 3]; /* A */
        }
    }

    uint32_t a32 = 1, b32 = 0;
    for(uint32_t i = 0; i < rt; i++) {
        a32 = (a32 + raw[i]) % 65521;
        b32 = (b32 + a32) % 65521;
    }

    uint32_t nb = (rt + 65534) / 65535;
    uint32_t ds = rt + nb * 5 + 6;
    uint8_t * dfl = malloc(ds);
    dfl[0] = 0x78;
    dfl[1] = 0x01;
    uint32_t dp = 2, rem = rt, rp2 = 0;
    while(rem > 0) {
        uint32_t bl = rem > 65535 ? 65535 : rem;
        dfl[dp++] = (rem <= 65535) ? 1 : 0;
        dfl[dp++] = bl & 0xFF;
        dfl[dp++] = (bl >> 8) & 0xFF;
        dfl[dp++] = ~bl & 0xFF;
        dfl[dp++] = (~bl >> 8) & 0xFF;
        memcpy(dfl + dp, raw + rp2, bl);
        dp += bl;
        rp2 += bl;
        rem -= bl;
    }
    put32be(dfl + dp, (b32 << 16) | a32);
    dp += 4;

    png_chunk(f, "IDAT", dfl, dp);
    free(dfl);
    free(raw);
    png_chunk(f, "IEND", NULL, 0);
    fclose(f);
}

/**********************
 *  SCREENSHOT + CHECK
 **********************/

static void screenshot(const char * name)
{
    lv_obj_update_layout(lv_screen_active());
    lv_refr_now(s_disp);

    lv_draw_buf_t * snap = lv_snapshot_take(lv_screen_active(),
                                            LV_COLOR_FORMAT_ARGB8888);
    if(snap && snap->data) {
        char path[512];
        lv_snprintf(path, sizeof(path), "%s/%s.png", s_outdir, name);
        int32_t snap_w = lv_display_get_horizontal_resolution(s_disp);
        int32_t snap_h = lv_display_get_vertical_resolution(s_disp);
        write_png(path, snap->data, snap_w, snap_h);
        lv_draw_buf_destroy(snap);
        printf("  [screenshot] %s/%s.png\n", s_outdir, name);
    }
}

static void check(const char * name, bool condition)
{
    if(condition) {
        printf("  PASS: %s\n", name);
        s_pass++;
    }
    else {
        printf("  FAIL: %s\n", name);
        s_fail++;
    }
}

/** Count total objects in the tree rooted at obj (recursive). */
static uint32_t obj_tree_count(lv_obj_t * obj)
{
    uint32_t n = 1;
    uint32_t cc = lv_obj_get_child_count(obj);
    for(uint32_t i = 0; i < cc; i++) {
        n += obj_tree_count(lv_obj_get_child(obj, i));
    }
    return n;
}

static bool navbar_tab_click_or_fail(uint32_t index, const char * name)
{
    bool ok = cellphone_navbar_tab_click(index);
    check(name, ok);
    return ok;
}

static bool navbar_tab_tap_or_fail(uint32_t index, const char * name)
{
    if(index >= 3) {
        check(name, false);
        return false;
    }

    int32_t tab_w = CELLPHONE_HOR_RES / 3;
    int32_t x = tab_w * (int32_t)index + tab_w / 2;
    int32_t y = CELLPHONE_NAVBAR_Y + CELLPHONE_NAVBAR_H / 2;
    sim_click(x, y);
    bool ok = true;
    check(name, ok);
    return ok;
}

static bool navbar_tab_tap_wait_or_fail(uint32_t index, const char * tap_name,
                                        cellphone_screen_create_fn expected_top,
                                        int expected_depth, const char * state_name)
{
    if(!navbar_tab_tap_or_fail(index, tap_name)) return false;

    bool ok = true;
    if(expected_top) {
        ok = wait_until_top(expected_top, 1000);
    }
    else {
        ok = wait_until_depth(expected_depth, 1000);
    }
    check(state_name, ok);
    return ok;
}

static bool navbar_tab_click_wait_or_fail(uint32_t index, const char * click_name,
                                          cellphone_screen_create_fn expected_top,
                                          int expected_depth, const char * state_name)
{
    if(!navbar_tab_click_or_fail(index, click_name)) return false;

    bool ok = true;
    if(expected_top) {
        ok = wait_until_top(expected_top, 1000);
    }
    if(ok && expected_depth >= 0) {
        ok = wait_until_depth(expected_depth, 1000);
    }

    check(state_name, ok);
    return ok;
}

static void test_dialer_keypad(void)
{
    printf("\n--- Test: Phone keypad interaction ---\n");

    printf("  [progress] dialer keypad home reset start\n");
    cellphone_screen_home();
    sim_wait(500);
    printf("  [progress] dialer keypad home reset done\n");

    int depth_before = cellphone_screen_depth();
    printf("  [progress] dialer keypad push start\n");
    cellphone_screen_push(cellphone_dialer_create);
    printf("  [progress] dialer keypad push done\n");
    sim_wait(500);
    printf("  [progress] dialer keypad settle done\n");

    check("dialer pushed for keypad test", cellphone_screen_depth() == depth_before + 1);
    check("dialer on top", cellphone_screen_top_is(cellphone_dialer_create));

    /* Tap the top-middle key ("2"). */
    printf("  [progress] dialer keypad tap start\n");
    sim_click(CELLPHONE_HOR_RES / 2, CELLPHONE_CONTENT_Y + 80);
    printf("  [progress] dialer keypad tap done\n");
    sim_wait(100);
    printf("  [progress] dialer keypad post-tap settle done\n");
    check("dialer stays on top after digit tap", cellphone_screen_top_is(cellphone_dialer_create));
    check("dialer depth stable after digit tap", cellphone_screen_depth() == depth_before + 1);

    printf("  [progress] dialer keypad pop start\n");
    cellphone_screen_pop();
    printf("  [progress] dialer keypad pop done\n");
    sim_wait(1000);
    printf("  [progress] dialer keypad post-pop settle done\n");
    check("dialer keypad test returned home", cellphone_screen_depth() == depth_before);
}

static void test_calc_keypad(void)
{
    printf("\n--- Test: Calculator keypad interaction ---\n");

    printf("  [progress] calc keypad home reset start\n");
    cellphone_screen_home();
    sim_wait(500);
    printf("  [progress] calc keypad home reset done\n");
    print_screen_state("calc after home reset");
    print_mem_stats("calc after home reset");

    int depth_before = cellphone_screen_depth();
    printf("  [progress] calc keypad push start\n");
    print_mem_stats("calc before push");
    cellphone_screen_push(cellphone_calc_create);
    printf("  [progress] calc keypad push done\n");
    print_screen_state("calc after push");
    print_mem_stats("calc after push");
    sim_wait_trace("calc settle", 500);
    printf("  [progress] calc keypad settle done\n");

    check("calculator pushed for keypad test", cellphone_screen_depth() == depth_before + 1);
    check("calculator on top", cellphone_screen_top_is(cellphone_calc_create));

    /* Tap the top-left digit key. */
    printf("  [progress] calc keypad tap start\n");
    sim_click(CELLPHONE_HOR_RES / 6, CELLPHONE_CONTENT_Y + 96);
    printf("  [progress] calc keypad tap done\n");
    sim_wait(100);
    printf("  [progress] calc keypad post-tap settle done\n");
    check("calculator stays on top after digit tap", cellphone_screen_top_is(cellphone_calc_create));
    check("calculator depth stable after digit tap", cellphone_screen_depth() == depth_before + 1);

    printf("  [progress] calc keypad pop start\n");
    cellphone_screen_pop();
    printf("  [progress] calc keypad pop done\n");
    sim_wait(1000);
    printf("  [progress] calc keypad post-pop settle done\n");
    check("calculator keypad test returned home", cellphone_screen_depth() == depth_before);
}

/**********************
 *       TESTS
 **********************/

static void test_01_boot(void)
{
    printf("\n--- Test 01: Boot (lock screen) ---\n");
    lv_demo_cellphone();
    sim_wait(500);

    check("demo started", cellphone_screen_depth() == 2);
    check("booted to lock screen", cellphone_screen_top_is(cellphone_lock_create));
    screenshot("01_lock_screen");
}

static void test_02_unlock(void)
{
    printf("\n--- Test 02: Slide to unlock ---\n");

    /* Simulate unlock via direct API: show chrome and pop the lock screen.
     * This is equivalent to the slider reaching 90% and triggering the
     * callback in cellphone_lock_create(). */
    cellphone_chrome_set_visible(true);
    cellphone_screen_pop();
    sim_wait(1000);  /* wait for pop animation + delayed delete */

    check("unlocked to home", cellphone_screen_depth() == 1);
    check("lock screen removed", !cellphone_screen_top_is(cellphone_lock_create));
    check("home screen on top", cellphone_screen_top_is(cellphone_home_create));
    screenshot("02_home_screen");
}

static void test_app(const char * name,
                     cellphone_screen_create_fn fn,
                     const char * screenshot_name)
{
    printf("\n--- Test: %s ---\n", name);

    int depth_before = cellphone_screen_depth();

    /* Push the app screen directly */
    printf("  [progress] push start: %s\n", name);
    cellphone_screen_push(fn);
    printf("  [progress] push done: %s\n", name);
    sim_wait(500);
    printf("  [progress] settle done: %s\n", name);

    check("pushed screen", cellphone_screen_depth() == depth_before + 1);

    /* Verify the app screen has meaningful content */
    lv_obj_t * scr = cellphone_screen_top();
    check("top screen exists", scr != NULL);
    if(scr) {
        printf("  [progress] tree count start: %s\n", name);
        uint32_t tree = obj_tree_count(scr);
        printf("  [progress] tree count done: %s\n", name);
        check("screen has content", tree > 2);
        printf("  (object tree: %" LV_PRIu32 " nodes)\n", tree);

        printf("  [progress] screenshot start: %s\n", name);
        screenshot(screenshot_name);
        printf("  [progress] screenshot done: %s\n", name);
    }

    /* Pop back */
    printf("  [progress] pop start: %s\n", name);
    cellphone_screen_pop();
    printf("  [progress] pop done: %s\n", name);
    sim_wait(1000);
    printf("  [progress] post-pop settle done: %s\n", name);

    check("popped back", cellphone_screen_depth() == depth_before);
}

/**********************
 *       MAIN
 **********************/

int main(int argc, char ** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--focused") == 0) {
            s_focused_mode = true;
        }
        else {
            strncpy(s_outdir, argv[i], sizeof(s_outdir) - 1);
            s_outdir[sizeof(s_outdir) - 1] = '\0';
        }
    }

    printf("=== Cell Phone Demo - UI Validation ===\n");
    printf("Output: %s/\n", s_outdir);
    mkdir(s_outdir, 0755);

    lv_init();

    int32_t win_w = SCR_W;
    int32_t win_h = SCR_H;
#if defined(LV_DEMO_CELLPHONE_SKIN) && LV_DEMO_CELLPHONE_SKIN && LV_USE_SDL
    cellphone_skin_get_window_size(&win_w, &win_h);
#endif
    s_disp = lv_sdl_window_create(win_w, win_h);
    lv_sdl_window_set_title(s_disp, "Cell Phone Demo - Validation");

    /* lv_sdl_window_create installs SDL_GetTicks as the tick source and
     * SDL_Delay as the delay source. That makes lv_tick_inc() a no-op, so
     * sim_wait() advances neither the animation timer nor
     * lv_obj_delete_delayed(); future lv_delay_ms() calls would also block
     * on wall time. Clear both so simulated time drives the demo
     * deterministically. */
    lv_tick_set_cb(NULL);
    lv_delay_set_cb(NULL);

    /* Create a simulated touch input device */
    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, touch_read_cb);
    lv_indev_set_display(s_indev, s_disp);
    cellphone_screen_set_transitions_enabled(false);

    sim_wait(100);

    /* Test 01: Boot */
    test_01_boot();

    /* Test 02: Unlock */
    test_02_unlock();

    /* Test 03-10: Push each app, screenshot, pop back */
    /* Navbar click path: push a screen, then dismiss it via the navbar's
     * middle tab (which is contextually "Back" when depth > 1).  Catches
     * regressions in chrome-button hit-test, click event delivery, and any
     * future widget-class swap. */
    {
        printf("\n--- Test: Navbar Back click ---\n");
        int depth_before = cellphone_screen_depth();
        cellphone_screen_push(cellphone_calc_create);
        sim_wait(500);
        check("pre-tap depth +1", cellphone_screen_depth() == depth_before + 1);

        /* Keep one real pointer click smoke test for navbar hit delivery. */
        sim_click(CELLPHONE_HOR_RES / 2, CELLPHONE_NAVBAR_Y + CELLPHONE_NAVBAR_H / 2);
        sim_wait(500);
        check("navbar Back popped one level",
              cellphone_screen_depth() == depth_before);
    }

    /* Root tabs are destinations, not history entries. Switching between
     * them from deeper screens must collapse stale tab roots so Back still
     * means "return one level" instead of "walk old tabs in reverse". */
    {
        printf("\n--- Test: Navbar tab switch resets branch ---\n");
        navbar_tab_click_wait_or_fail(2, "clicked Contacts tab",
                                      cellphone_contacts_create, 2,
                                      "Contacts tab opened at depth 2");

        navbar_tab_click_wait_or_fail(0, "clicked Dialer tab",
                                      cellphone_dialer_create, 2,
                                      "Dialer tab replaced Contacts branch");

        navbar_tab_click_wait_or_fail(2, "clicked Contacts tab again",
                                      cellphone_contacts_create, 2,
                                      "Contacts tab replaced Dialer branch");

        navbar_tab_click_wait_or_fail(1, "clicked middle tab",
                                      NULL, 1,
                                      "navbar Back from root tab returns to Home");
    }

    test_dialer_keypad();
    test_calc_keypad();
    test_app("Phone",      cellphone_dialer_create,   "03_dialer");
    test_app("Contacts",   cellphone_contacts_create, "04_contacts");
    if(!s_focused_mode) {
        /* SMS chat-detail view: the thread list is one screen, a chat detail
         * (bubbles) is reached by tapping a thread.  Test 03-10 only screenshots
         * the thread list, so cover the bubble path here. */
        printf("\n--- Test: SMS chat detail (bubble layout) ---\n");
        int depth_before = cellphone_screen_depth();
        cellphone_screen_push(cellphone_sms_create);
        sim_wait(500);
        check("SMS thread list pushed", cellphone_screen_depth() == depth_before + 1);

        sim_click(CELLPHONE_HOR_RES / 2, CELLPHONE_CONTENT_Y + 40);
        sim_wait(500);
        check("chat detail pushed via row tap",
              cellphone_screen_depth() == depth_before + 2);

        lv_obj_t * detail = cellphone_screen_top();
        if(detail) {
            uint32_t tree = obj_tree_count(detail);
            printf("  (chat detail tree: %" LV_PRIu32 " nodes)\n", tree);
            check("chat detail has bubbles", tree > 5);
            screenshot("05a_messages_detail");
        }

        cellphone_screen_pop();
        sim_wait(500);
        cellphone_screen_pop();
        sim_wait(500);
        check("returned to home after chat", cellphone_screen_depth() == depth_before);
    }
    if(!s_focused_mode) test_app("Messages", cellphone_sms_create, "05_messages");
    test_app("Calculator", cellphone_calc_create, "06_calculator");
    if(!s_focused_mode) test_app("Music",      cellphone_music_create,    "07_music");
    if(!s_focused_mode) test_app("Photos",     cellphone_photo_create,    "08_photos");
    if(!s_focused_mode) test_app("Settings",   cellphone_settings_create, "09_settings");
    test_app("Call Log",    cellphone_calllog_create,  "10_call_log");

    if(s_focused_mode) {
        printf("\n=== Summary ===\n");
        printf("PASS: %d\nFAIL: %d\n", s_pass, s_fail);
        return s_fail == 0 ? 0 : 1;
    }

    /* Test 11: Pool growth across cycles. Drives push/pop on every app
     * five times and gates leak risk on the last two cycle-to-cycle deltas
     * plus a structural invariant.
     *
     * Cycle 0 has legitimate one-time costs (theme styles, statics, vec font
     * bitmap cache fill on first render). The vec font cache also keeps
     * filling for a few cycles when LRU eviction churns: screens hit unique
     * glyph sets only on later visits (e.g. Settings rollers populate
     * "00".."59" after dropdown text gets evicted). Cycles 0-2 are warmup;
     * cycles 3 and 4 should be stable. Gating on the last two deltas with
     * an 8 KiB tolerance comfortably distinguishes residual cache noise
     * from a real per-cycle leak (an actually-broken cellphone_screen_pop
     * grows the pool by ~95 KiB/cycle).
     *
     * The screen-depth invariant is independent of the pool measurement:
     * any push/pop imbalance is caught even if memory accidentally lines
     * up.
     *
     * In addition to the end-of-cycle deltas, the allocator-tracked
     * `lv_mem_monitor_t.max_used` gives the true high-water mark across
     * the whole test, including transients within a single frame that
     * frame-end polling would miss. The peak is the number that
     * `LV_MEM_SIZE` on a target build has to cover, not the steady
     * state. */
    {
        printf("\n--- Test 11: Pool growth across cycles ---\n");
        cellphone_screen_create_fn cycle_fns[] = {
            cellphone_dialer_create,   cellphone_contacts_create,
            cellphone_sms_create,      cellphone_calc_create,
            cellphone_music_create,    cellphone_photo_create,
            cellphone_settings_create, cellphone_calllog_create,
        };
        const int cycle_count = (int)(sizeof(cycle_fns) / sizeof(cycle_fns[0]));
        const int n_cycles = 5;

        int depth_baseline = cellphone_screen_depth();
        size_t end_used[5];

        /* Discard any prior peak (e.g. lv_snapshot_take in Tests 01-10
         * allocates a ~300 KiB ARGB8888 buffer that the MCU profile
         * never hits). After this reset, max_used reflects only Test 11. */
        mem_reset_peak();

        /* Snapshot the L2 cache counters so the vector-font-cache phase
         * gates on the Test 11 delta, not the process-lifetime sum. The
         * earlier per-app phase (Tests 01-10) and chat-detail probe pad
         * the cumulative ratio with one-shot renders that don't reflect
         * the cycle-batch workload we actually want to gate. Guarded on
         * LV_USE_FONT_VEC because the accessor only exists in that build;
         * a non-vec build skips the gate entirely (the matching read-back
         * in the vector-font-cache phase is also LV_USE_FONT_VEC-gated). */
        s_l2_hits_pre_test11 = 0;
        s_l2_misses_pre_test11 = 0;
#if LV_USE_FONT_VEC
        lv_font_vec_get_l2_stats(&s_l2_hits_pre_test11, &s_l2_misses_pre_test11);
#endif

        /* Cover the SMS chat-detail render (reached via row tap, not
         * cycle_fns[]) so the peak gate sees it too. cycle_fns[] only
         * enumerates root creators; without this pass the peak would
         * underestimate the worst case on the target. Done before the
         * cycle batch because once is enough -- chat-detail has no
         * per-cycle leak risk distinct from its parent. The dialer
         * in-call screen is intentionally omitted: its consumers
         * (font_heading + font_large) are both cache-disabled, so it
         * doesn't shift the L2 hit-rate gate, and its widget tree is
         * lighter than the chat-detail render that already runs. */
        lv_display_trigger_activity(s_disp);
        cellphone_screen_push(cellphone_sms_create);
        sim_wait(500);
        sim_click(CELLPHONE_HOR_RES / 2, CELLPHONE_CONTENT_Y + 40);
        sim_wait(500);
        cellphone_screen_pop();  /* chat detail */
        sim_wait(500);
        cellphone_screen_pop();  /* sms list */
        sim_wait(500);

        for(int n = 0; n < n_cycles; n++) {
            for(int i = 0; i < cycle_count; i++) {
                /* Total batch runtime exceeds the 30 s idle-lock timeout, so
                 * reset the inactivity counter each iteration to keep the
                 * lock screen from auto-pushing mid-test. */
                lv_display_trigger_activity(s_disp);
                cellphone_screen_push(cycle_fns[i]);
                sim_wait(500);
                cellphone_screen_pop();
                sim_wait(1000);
            }
            lv_mem_monitor_t m;
            lv_mem_monitor(&m);
            end_used[n] = m.free_size <= m.total_size
                          ? (size_t)(m.total_size - m.free_size)
                          : 0;
            printf("  cycle %d: end-of-cycle used=%zu KiB\n",
                   n, end_used[n] / 1024);
            if(n > 0) {
                bool grew = end_used[n] >= end_used[n - 1];
                size_t delta_kb = (grew ? end_used[n] - end_used[n - 1]
                                   : end_used[n - 1] - end_used[n]) / 1024;
                printf("    delta cycle %d->%d: %c%zu KiB\n",
                       n - 1, n, grew ? '+' : '-', delta_kb);
            }
        }

        check("screen depth restored after cycle batch",
              cellphone_screen_depth() == depth_baseline);

        const size_t budget = 8 * 1024;
        size_t d34 = end_used[4] >= end_used[3]
                     ? end_used[4] - end_used[3] : 0;
        size_t d23 = end_used[3] >= end_used[2]
                     ? end_used[3] - end_used[2] : 0;
        if(d34 > budget || d23 > budget) {
            char msg[128];
            lv_snprintf(msg, sizeof(msg),
                        "post-warmup growth too high: 2->3 %zu KiB, "
                        "3->4 %zu KiB, budget %zu KiB",
                        d23 / 1024, d34 / 1024, budget / 1024);
            check(msg, false);
        }
        else {
            check("post-warmup pool stable across cycles 3 and 4", true);
        }

        /* Peak gate uses the allocator's max_used watermark, which is
         * updated on every alloc/realloc and so captures intra-frame
         * transients (e.g. ThorVG rasterizer scratch buffers, draw-task
         * descriptors) that sampling on frame boundaries would miss.
         * Set the ceiling once a fresh measurement is taken; allow ~11
         * KiB drift before forcing a re-evaluation of LV_MEM_SIZE. */
        size_t pool_peak = mem_peak_used();
        printf("  peak pool occupancy across all cycles: %zu KiB\n",
               pool_peak / 1024);
        /* Ceiling tracks lv_conf_mcu.h LV_MEM_SIZE.  Update both in
         * lockstep -- the gate must equal the shipping pool size minus
         * 0 KiB (the gate enforces the budget directly, not headroom). */
        const size_t peak_ceiling = 76 * 1024;
        if(pool_peak > peak_ceiling) {
            char msg[128];
            lv_snprintf(msg, sizeof(msg),
                        "pool peak %zu KiB exceeds ceiling %zu KiB; "
                        "review lv_conf_mcu.h LV_MEM_SIZE",
                        pool_peak / 1024, peak_ceiling / 1024);
            check(msg, false);
        }
        else {
            check("pool peak below MCU profile ceiling (76 KiB)", true);
        }
    }

#if LV_USE_FONT_VEC
    /* Test: Vector font cache validation */
    {
        printf("\n--- Test: Vector Font Cache ---\n");

        const cellphone_theme_t * theme = cellphone_theme_active();
        check("vec font_sm set",      theme->font_sm != NULL);
        check("vec font_normal set",  theme->font_normal != NULL);
        check("vec font_heading set", theme->font_heading != NULL);
        check("vec font_large set",   theme->font_large != NULL);
        check("vec font_clock set",   theme->font_clock != NULL);

        lv_font_vec_log_stats();

        /* Verify each vec font has valid line_height */
        check("font_sm line_height > 0",      theme->font_sm->line_height > 0);
        check("font_normal line_height > 0",  theme->font_normal->line_height > 0);
        check("font_clock line_height > 0",   theme->font_clock->line_height > 0);

        /* L2 cache hit-rate gate, computed as the Test-11 delta. The
         * configured caps (sm/normal at 2 KiB) keep this above ~70% on
         * the cellphone workload; a drop below 60% means the cache is
         * thrashing and on a slow MCU the doubled rasterization rate
         * would burn frame budget. Gating on the delta (not the
         * process-lifetime cumulative) keeps the per-app phase warmup
         * and chat-detail probe from padding the ratio and masking
         * cycle-batch churn -- those are one-shot renders, not the
         * sustained workload we actually care about. */
        uint32_t l2_hits = 0, l2_misses = 0;
        lv_font_vec_get_l2_stats(&l2_hits, &l2_misses);
        uint32_t l2_hits_delta   = l2_hits   - s_l2_hits_pre_test11;
        uint32_t l2_misses_delta = l2_misses - s_l2_misses_pre_test11;
        uint32_t l2_total_delta  = l2_hits_delta + l2_misses_delta;
        check("L2 hit-rate delta sample is non-empty", l2_total_delta > 0);
        if(l2_total_delta > 0) {
            uint32_t l2_pct = (uint32_t)((uint64_t)l2_hits_delta * 1000u
                                         / (uint64_t)l2_total_delta);
            printf("  L2 hit rate (Test 11 delta): %" LV_PRIu32 ".%" LV_PRIu32 "%%"
                   " over %" LV_PRIu32 " fetches\n",
                   l2_pct / 10u, l2_pct % 10u, l2_total_delta);
            char msg[80];
            lv_snprintf(msg, sizeof(msg),
                        "L2 hit rate >= 60.0%% (got %" LV_PRIu32 ".%" LV_PRIu32 "%%)",
                        l2_pct / 10u, l2_pct % 10u);
            check(msg, l2_pct >= 600);
        }

        /* Verify cache budget compliance on each vec font instance.
         * The expected max sizes mirror the per-font budgets configured
         * in vec_fonts_init() in lv_demo_cellphone.c. A regression that
         * drifts a budget without changing peak enough to trip the
         * cycle gate would slip past `used <= max` alone, so assert
         * the configured caps directly. 0 means "cache disabled". */
        const lv_font_t * vec_fonts[] = {
            theme->font_sm, theme->font_normal, theme->font_heading,
            theme->font_large, theme->font_clock
        };
        const char * vec_names[] = {"sm(12)", "normal(14)", "heading(16)", "large(22)", "clock(32)"};
        const size_t vec_expected_max[] = {
            LV_DEMO_CELLPHONE_FONT_CACHE_SM,
            LV_DEMO_CELLPHONE_FONT_CACHE_NORMAL,
            LV_DEMO_CELLPHONE_FONT_CACHE_HEADING,
            LV_DEMO_CELLPHONE_FONT_CACHE_LARGE,
            LV_DEMO_CELLPHONE_FONT_CACHE_CLOCK
        };

        for(int i = 0; i < 5; i++) {
            int32_t px = lv_font_vec_get_instance_pixel_size(vec_fonts[i]);
            if(px > 0) {
#if LV_FONT_VEC_CACHE_SIZE > 0
                char msg[64];
                size_t used = 0, max = 0;
                bool has_l2 = lv_font_vec_get_instance_l2_size(vec_fonts[i], &used, &max);
                if(vec_expected_max[i] == 0) {
                    lv_snprintf(msg, sizeof(msg), "cache %s disabled (cache_size=0)", vec_names[i]);
                    check(msg, !has_l2);
                }
                else if(has_l2) {
                    printf("  cache %s: %" LV_PRIu32 "/%" LV_PRIu32 " bytes\n",
                           vec_names[i], (uint32_t)used, (uint32_t)max);
                    lv_snprintf(msg, sizeof(msg), "cache %s within budget", vec_names[i]);
                    check(msg, used <= max);
                    lv_snprintf(msg, sizeof(msg), "cache %s configured at %zu B",
                                vec_names[i], vec_expected_max[i]);
                    check(msg, max == vec_expected_max[i]);
                }
                else {
                    /* Expected enabled but the instance reports no live L2
                     * -- the budget split in vec_fonts_init() drifted to
                     * cache_size=0 for this font, or cache create failed at
                     * init. Without this branch the for-loop would silently
                     * skip both gates and the regression would slip past CI. */
                    lv_snprintf(msg, sizeof(msg),
                                "cache %s expected enabled (>=%zu B) but is NULL",
                                vec_names[i], vec_expected_max[i]);
                    check(msg, false);
                }
#endif
                printf("  pixel_size %s: %" LV_PRId32 "\n", vec_names[i], px);
            }
        }
    }
#endif /* LV_USE_FONT_VEC */

    /* Optional heap breakdown via mem_report.c (link with -DCELLPHONE_TEST_REPORT). */
#ifdef CELLPHONE_TEST_REPORT
    extern void cellphone_mem_report(void);
    cellphone_mem_report();
#endif

    /* Summary */
    printf("\n=== Results ===\n");
    printf("  Pass: %d\n", s_pass);
    printf("  Fail: %d\n", s_fail);
    printf("  Total: %d\n", s_pass + s_fail);
    printf("  STATUS: %s\n", s_fail == 0 ? "ALL PASS" : "SOME FAILED");

    lv_sdl_quit();
    return s_fail > 0 ? 1 : 0;
}
