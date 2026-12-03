# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


EPD_TASK_HARNESS = r"""
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "led_status.h"
#define CONFIG_HOMEHUB_BUTTON_LABEL "BOOT"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
typedef unsigned TickType_t;
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
typedef int *SemaphoreHandle_t;
static int locks;
/* Another task's step, run as the next lock is let go (racing). */
static void (*racing)(void);
static bool race_at_next_give;
static void xSemaphoreTake(SemaphoreHandle_t m, TickType_t t) { (void)m; (void)t; locks++; }
static void xSemaphoreGive(SemaphoreHandle_t m) {
    (void)m;
    locks--;
    if (race_at_next_give && racing) {
        void (*r)(void) = racing;
        racing = NULL;
        race_at_next_give = false;
        r();
    }
}
typedef int stack_monitor_t;
#define STACK_MONITOR_INIT 0
static void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
#define STATUS_SETTLE_MS 1500
#define FULL_REFRESH_EVERY 10
#define EPD_FRAME_BYTES 8
static uint8_t frame[EPD_FRAME_BYTES], shown[EPD_FRAME_BYTES], canvas[EPD_FRAME_BYTES];
static uint8_t *s_frame = frame, *s_shown = shown, *s_canvas = canvas;
static size_t s_canvas_bytes = sizeof(canvas);
/* The panel: each refresh, and whether it fails. */
static int refreshes;
static bool refresh_fails;
static esp_err_t update(const uint8_t *f, const uint8_t *prev, bool full) {
    (void)f; (void)prev; (void)full;
    refreshes++;
    return refresh_fails ? ESP_FAIL : ESP_OK;
}
static const struct { int title_y, title_max_scale, status_y, status_scale;
                      esp_err_t (*update)(const uint8_t *, const uint8_t *, bool); } panel = {0, 1, 10, 1, update},
    *s_panel = &panel;
static void draw_character(void) {}
static void draw_text(const char *t, int y, int scale) { (void)t; (void)y; (void)scale; }
static void epd_dither(void) {}
static int the_lock;
static SemaphoreHandle_t s_panel_lock = &the_lock, s_lock = &the_lock, s_mutex = &the_lock;
static int s_fast_refreshes = FULL_REFRESH_EVERY;
static bool s_image_mode, s_image_dirty, s_status_drawn, s_refreshing, s_bench, s_drawn_bench;
static const char *s_drawn_label;
static char s_drawn_title[48], s_title[48];
static led_state_t s_state = LED_STATE_BOOT;
/* Link (link_pairing.c): the prompt armed, and the armings reported on the panel (a report again is nothing new; a
 * hiding undoes it, and a report whose epoch a hiding has passed is stale). A race armed (racing) runs as soon as the
 * display has read the epoch, before its report. */
static bool armed, reported;
static int presented;
static uint32_t hide_epoch;
static bool link_pairing_confirmation_armed(void) { return armed; }
static uint32_t link_pairing_prompt_epoch(void) { race_at_next_give = racing != NULL; return hide_epoch; }
static void link_pairing_prompt_presented_at(uint32_t epoch) {
    if (epoch != hide_epoch) return;
    presented += armed && !reported;
    reported = armed;
}
static void link_pairing_prompt_hidden(void) { hide_epoch++; reported = false; }
static bool s_ready = true;
#define EPD_W 4
#define EPD_H 2
#define EPD_COLOR 0
static uint16_t rgb565_from_be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint8_t luma565(uint16_t px) { return (uint8_t)px; }
@LABEL@
/* The task's waits: each top-level one runs the next step (notified, or a timeout); the settle waits find nothing. */
typedef struct { void (*run)(void); bool notified; } step_t;
static const step_t *steps;
static int step, nsteps;
static TickType_t waited;
static jmp_buf done;
static uint32_t ulTaskNotifyTake(int clear, TickType_t ticks) {
    (void)clear;
    if (ticks == STATUS_SETTLE_MS) return 0;
    waited = ticks;
    if (step == nsteps) longjmp(done, 1);
    const step_t *s = &steps[step++];
    s->run();
    return s->notified;
}
@TASK@
@IMAGE@
static const char *confirm(void) { return status_label(LED_STATE_PAIRING_CONFIRM_REQUIRED); }
/* An image on the panel, then a phone's first setup asks for the press. */
static void ask_over_image(void) {
    s_image_mode = s_image_dirty = true;
    s_state = LED_STATE_PAIRING_CONFIRM_REQUIRED;
    armed = true;
    reported = false;
}
static void drawn_over_image(void) {
    assert(!s_image_mode && s_drawn_label == confirm() && presented == 1 && waited == portMAX_DELAY);
    s_state = LED_STATE_BLE_CONNECTED;   /* a status comes in while the prompt waits */
}
static void kept(void) {
    assert(s_drawn_label == confirm() && waited == 8000);   /* held: looked at again till the prompt is over */
    armed = false;                                          /* it's over (the press, or the phone gave up) */
}
static void over(void) { assert(s_drawn_label == status_label(LED_STATE_BLE_CONNECTED) && waited == portMAX_DELAY); }
/* A refresh of the prompt that fails: it isn't on the panel, so no press counts, and it's drawn again on a timer. */
static void ask_failing(void) {
    s_state = LED_STATE_PAIRING_CONFIRM_REQUIRED;
    armed = refresh_fails = true;
    reported = false;
}
static void failed(void) {
    assert(presented == 1 && !s_status_drawn && waited == 1000);
    refresh_fails = false;
}
static void retried(void) { assert(presented == 2 && s_drawn_label == confirm() && waited == portMAX_DELAY); }
/* An image lands just after the task found the prompt on the panel, before its report: the report is stale, so the
 * prompt isn't armed under the image; the task draws it back over the image, and that report arms it. */
static void image_now(void) {
    static const uint16_t px[2] = {0};
    assert(led_status_draw_rect(0, 0, 2, 1, px) && s_image_mode);
}
static void ask_racing_an_image(void) {
    s_state = LED_STATE_PAIRING_CONFIRM_REQUIRED;
    armed = true;
    reported = false;
    s_status_drawn = false;
    racing = image_now;
}
static void raced(void) { assert(presented == 2 && !reported && s_image_mode && !racing); }
static void drawn_back(void) { assert(presented == 3 && !s_image_mode && s_drawn_label == confirm()); }
int main(void) {
    static const step_t script[] = {
        {ask_over_image, true}, {drawn_over_image, true}, {kept, false}, {over, false},
        {ask_failing, true}, {failed, false}, {retried, false},
        {ask_racing_an_image, true}, {raced, true}, {drawn_back, false},
    };
    steps = script;
    nsteps = (int)(sizeof(script) / sizeof(script[0]));
    if (!setjmp(done)) epd_task(NULL);
    assert(step == nsteps && !locks);
    return 0;
}
"""


class LinkEpaperStatusTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        out = Path(cls.temp.name)
        source = (ROOT / "main/epaper_status.c").read_text()
        start = source.index("// ---- Pixels (host-tested)")
        (out / "epaper_pixels.inc").write_text(source[start:source.index("// ---- Panel", start)])
        it8951 = (ROOT / "main/epd_it8951.c").read_text()
        pack = it8951[it8951.index("static void pack_gray16_row("):
                      it8951.index("static esp_err_t load_gray16(")]
        (out / "it8951_pack.inc").write_text(pack)
        dither = source[source.index("static void epd_dither("):
                        source.index("// ---- Status screen")]
        (out / "epaper_status_dither.inc").write_text(dither)
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmd = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(out),
               str(ROOT / "tests/link_epaper_status_harness.c"), "-o", str(out / "epaper.exe")]
        compiled = subprocess.run(cmd, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)
        cls.out = out

    def test_the_setup_prompt_takes_the_panel_until_it_is_on_it(self):
        # The status task (epd_task) with the panel and Link faked: a setup prompt waiting for its press is drawn over
        # an image and over a status that came in meanwhile, takes its press only once its refresh is done, and a
        # refresh that failed is tried again on a timer rather than leaving it unshown.
        source = (ROOT / "main/epaper_status.c").read_text()
        label = source[source.index("static const char *status_label("):]
        label = label[:label.index("\n}\n") + 3]
        task = source[source.index("// The pairing prompt is on the panel"):source.index("// ---- led_status.h")]
        image = source[source.index("// An image is going on the panel"):source.index("static bool draw_done(")]
        harness = self.out / "epd_task.c"
        harness.write_text(EPD_TASK_HARNESS.replace("@LABEL@", label).replace("@TASK@", task)
                           .replace("@IMAGE@", image))
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "epd_task"
        compiled = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                   "-I", str(ROOT / "main"), str(harness), "-o", str(binary)],
                                  capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_pixels(self):
        result = subprocess.run([str(self.out / "epaper.exe")], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_portrait_mapping(self):
        source = (ROOT / "main/epd_ssd1677.c").read_text()
        start = source.index("static void ssd1677_transpose_rows(")
        end = source.index("static void ssd1677_gray4_plane_rows(", start)
        harness = (self.out / "sticky_mapping.c")
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + source[start:end] + """
int main(void) {
    uint8_t src[16], dst[16];
    memset(src, 0xFF, sizeof(src));
    src[0] &= 0x7F;
    src[9] &= 0xEF;
    src[15] &= 0xFE;
    ssd1677_transpose_rows(dst, src, 0, 4, 8, 16);
    ssd1677_transpose_rows(dst + 8, src, 4, 4, 8, 16);
    assert(dst[0] == 0x7F && dst[1] == 0xFF);
    assert(dst[6] == 0xFF && dst[7] == 0xBF);
    assert(dst[14] == 0xFF && dst[15] == 0xFE);
    static uint8_t full_src[480 * 800 / 8], full_dst[480 * 800 / 8];
    memset(full_src, 0xFF, sizeof(full_src));
    full_src[0] &= 0x7F;
    full_src[799 * 60 + 59] &= 0xFE;
    full_src[200 * 60 + 2] &= 0xEF;
    for (int row = 0; row < 480; row += 40) {
        ssd1677_transpose_rows(full_dst + row * 100, full_src, row, 40, 480, 800);
    }
    assert(full_dst[0] == 0x7F);
    assert(full_dst[479 * 100 + 99] == 0xFE);
    assert(full_dst[19 * 100 + 25] == 0x7F);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_mapping"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_gray4_planes(self):
        source = (ROOT / "main/epd_ssd1677.c").read_text()
        start = source.index("static void ssd1677_gray4_plane_rows(")
        end = source.index("static esp_err_t epd_frame(", start)
        harness = self.out / "sticky_gray4.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + source[start:end] + """
int main(void) {
    uint8_t src[16] = {0xD8};
    uint8_t high[8], low[8];
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    assert(high[0] == 0x7F && low[0] == 0x7F);
    assert(high[1] == 0xFF && low[1] == 0x7F);
    assert(high[2] == 0x7F && low[2] == 0xFF);
    assert(high[3] == 0xFF && low[3] == 0xFF);
    memset(src, 0, sizeof(src));
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    for (int i = 0; i < 8; i++) assert(high[i] == 0xFF && low[i] == 0xFF);
    memset(src, 0xFF, sizeof(src));
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    for (int i = 0; i < 8; i++) assert(high[i] == 0 && low[i] == 0);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_gray4"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_touch_maps_screen_edges(self):
        board = (ROOT / "components/muse/boards/board_reterminal_sticky.c").read_text()
        start = board.index("static uint16_t sticky_touch_y(")
        end = board.index("static bool touch_read(", start)
        harness = self.out / "sticky_touch_y.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#define SCREEN_H 800\n"
                           + board[start:end] + """
int main(void) {
    assert(sticky_touch_y(0) == 799);
    assert(sticky_touch_y(12) == 787);
    assert(sticky_touch_y(399) == 400);
    assert(sticky_touch_y(766) == 33);
    assert(sticky_touch_y(799) == 0);
    assert(sticky_touch_y(800) == 0);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_touch_y"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_muse_images_dither_to_four_grays(self):
        ui = (ROOT / "components/muse/muse_ui.c").read_text()
        start = ui.index("static void dither_gray4_565(")
        end = ui.index("void muse_ui_image_done(", start)
        harness = self.out / "muse_dither_gray4.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + ui[start:end] + """
#define W 64
#define H 32
static int level(uint16_t p) {
    for (int i = 0; i < 4; i++) {
        static const uint16_t g[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};
        if (p == g[i]) return i;
    }
    return -1;
}
int main(void) {
    static uint16_t px[W * H];
    int16_t err[2 * (W + 2)];
    /* The four grays come through exactly. */
    const uint16_t exact[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < W * H; k++) px[k] = exact[i];
        dither_gray4_565(px, W, H, err);
        for (int k = 0; k < W * H; k++) assert(px[k] == exact[i]);
    }
    /* Mid gray (128) between two of them: a mix of 85 and 170 averaging 128. */
    for (int k = 0; k < W * H; k++) px[k] = 0x8410;
    dither_gray4_565(px, W, H, err);
    long sum = 0;
    int seen[4] = {0};
    for (int k = 0; k < W * H; k++) {
        int l = level(px[k]);
        assert(l >= 0);
        seen[l]++;
        sum += l * 85;
    }
    assert(seen[1] > 0 && seen[2] > 0 && seen[0] == 0 && seen[3] == 0);
    long avg = sum / (W * H);
    assert(avg >= 120 && avg <= 136);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "muse_dither_gray4"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
