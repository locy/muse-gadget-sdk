/*
 * MeowKit 畫面右上角狀態字（CONFIG_MEOWKIT_TIMER）：自架 TTS 服務連在哪。
 *   區網 ＝ 家裡區網 HTTP；外網 ＝ 公開 HTTPS（出門）；語音離線 ＝ 兩邊都連不到，回覆只顯示文字。
 * 放在 lv_layer_top()，所有畫面上都看得到；2 秒更新一次（在 LVGL task 裡跑，不用另外加鎖）。
 */
#include "sdkconfig.h"
#if CONFIG_MEOWKIT_TIMER

#include "meowkit_status.h"

#include "lvgl.h"
#include "meowkit_tts.h"
#include "muse_board.h"

extern lv_font_t muse_font_cjk_16;   /* board_meowkit_s3.c 從 microSD 載入的中文字型 */

static lv_obj_t *s_label;
static int s_shown = 99;

static void tick(lv_timer_t *t)
{
    (void)t;
    int link = meowkit_tts_link();
    if (link == s_shown) return;
    s_shown = link;
    const char *text = link == 1 ? "區網" : link == 2 ? "外網" : link == -1 ? "語音離線" : "";
    uint32_t color = link == 2 ? 0xF0A030 : link == -1 ? 0xE05050 : 0x7A8090;
    lv_label_set_text(s_label, text);
    lv_obj_set_style_text_color(s_label, lv_color_hex(color), 0);
}

void meowkit_status_start(void)
{
    const muse_board_t *b = muse_board_get();
    if (s_label || !b || !b->display_lock || !b->display_lock(2000)) return;
    s_label = lv_label_create(lv_layer_top());
    lv_obj_set_style_text_font(s_label, &muse_font_cjk_16, 0);
    lv_obj_set_style_text_opa(s_label, LV_OPA_80, 0);
    lv_obj_align(s_label, LV_ALIGN_TOP_RIGHT, -6, 2);
    lv_label_set_text(s_label, "");
    lv_timer_create(tick, 2000, NULL);
    b->display_unlock();
}

#endif  // CONFIG_MEOWKIT_TIMER
