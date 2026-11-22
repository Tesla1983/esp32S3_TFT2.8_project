#include "gui_ec11.h"

#include <stdio.h>

#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "gui_theme.h"
#include "gui_widgets.h"

#if defined(APP_EC11_TEST) && APP_EC11_TEST

/*
 * ③ EC11 测试屏（240x320）——只读终端，无触摸交互。
 * 本项目没有注册任何 LVGL 输入设备（无触摸驱动），屏幕上的"按钮"点不了；
 * 所有交互都来自 EC11 自带的 SW 按键（GPIO6），由 sensor_app.c 主循环消费事件。
 * EC11 的 A/B 相在 GPIO5/15、SW 在 GPIO6，与 GPIO4 外接按键模块互不冲突。
 *
 * LVGL 9.6 API（本机 v6.1 managed_components 已核对）：
 *   lv_screen_load() / lv_label_set_text() / lv_obj_align() /
 *   lvgl_port_lock(ms) / lvgl_port_unlock() —— 与 gui.c 现有用法一致。
 */

/* 与 gui.c / gui_boot_ui.c / gui_draw.c 一致，GUI 模块共用 TAG "GUI"：
   日志前缀是回归基线（判据工具按 TAG 分层统计），不另起新 TAG。 */
static const char *TAG = "GUI";

#define UI_W 240
#define PAD  8

static lv_obj_t *s_scr;
static lv_obj_t *s_lbl_dir;
static lv_obj_t *s_lbl_count;
static lv_obj_t *s_lbl_sw;
static lv_obj_t *s_lbl_event;
static lv_obj_t *s_lbl_state;
static lv_obj_t *s_lbl_chk_cw;
static lv_obj_t *s_lbl_chk_ccw;
static lv_obj_t *s_lbl_chk_sw;
static lv_obj_t *s_lbl_pins;  /* 实时引脚电平诊断行 G5/G6/G15 */
static lv_obj_t *s_lbl_goose; /* Goose 旁路解码结果（与上面 COUNT 对照） */

/* 节流：整个快照逐字段比对，无变化则连 LVGL 锁都不取（20 Hz 刷新也几乎零开销） */
static ec11_snapshot_t s_last;
static bool s_has_last;

/** 纯色圆角卡片；与 gui.c::gui_add_panel 同款（那一个是 static，本 TU 用不了）。 */
static lv_obj_t *add_panel(lv_obj_t *parent, int32_t x, int32_t y, int32_t w,
                           int32_t h) {
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, C_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(p, 6, LV_PART_MAIN);
    lv_obj_set_style_border_width(p, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(p, C_LINE, LV_PART_MAIN);
    lv_obj_set_style_pad_all(p, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(p, false);
    return p;
}

/** 1px 分隔线。 */
static void add_rule(lv_obj_t *parent, int32_t y) {
    lv_obj_t *r = lv_obj_create(parent);
    lv_obj_remove_style_all(r);
    lv_obj_set_pos(r, PAD, y);
    lv_obj_set_size(r, UI_W - 2 * PAD, 1);
    lv_obj_set_style_bg_color(r, C_LINE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_PART_MAIN);
}

static void add_caption(lv_obj_t *parent, const char *text, int32_t x,
                        int32_t y) {
    lv_obj_t *l = gui_add_label(parent, text, &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(l, x, y);
}

void gui_ec11_create(void) {
    if (s_scr != NULL) {
        return; /* 幂等 */
    }

    /* lv_obj_create(NULL) 建出的屏幕自动取 display 分辨率（240x320），
       与 gui.c 的三张屏一致，不显式 set_size，避免与 rotation 配置打架。 */
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, C_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollable(s_scr, false);

    /* ── 页眉 ── */
    lv_obj_t *head = add_panel(s_scr, 0, 0, UI_W, 32);
    lv_obj_set_style_radius(head, 0, LV_PART_MAIN);
    lv_obj_t *title =
        gui_add_label(head, "EC11 ROTARY TEST", &lv_font_montserrat_20,
                      C_SENSOR_GREEN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, PAD, 6);
    lv_obj_t *page_no =
        gui_add_label(head, "3/4", &lv_font_montserrat_14, C_DIM);
    lv_obj_align(page_no, LV_ALIGN_TOP_RIGHT, -PAD, 9);

    /* 实时引脚电平诊断行（旋转/按下时观察哪几个数字在变，用于核对真实接线）。
       原来这是静态接线标注 A:5 B:6 SW:15，现改为实时读数。 */
    s_lbl_pins = gui_add_label(s_scr, "G5:1 G6:1 G15:1", &lv_font_montserrat_14,
                               C_DIM);
    lv_obj_set_pos(s_lbl_pins, PAD, 38);
    add_rule(s_scr, 58);

    /* ── 方向 ── */
    add_panel(s_scr, PAD, 64, UI_W - 2 * PAD, 54);
    add_caption(s_scr, "DIRECTION", PAD + 8, 68);
    s_lbl_dir = gui_add_label(s_scr, "IDLE --", &lv_font_montserrat_26, C_DIM);
    lv_obj_set_pos(s_lbl_dir, PAD + 8, 86);

    /* ── 计数值 ── */
    add_panel(s_scr, PAD, 124, UI_W - 2 * PAD, 54);
    add_caption(s_scr, "COUNT / DELTA", PAD + 8, 128);
    s_lbl_count =
        gui_add_label(s_scr, "+0000  /  +0", &lv_font_montserrat_26,
                      C_SENSOR_GREEN);
    lv_obj_set_pos(s_lbl_count, PAD + 8, 146);

    add_rule(s_scr, 184);

    /* ── 按键状态 / 事件 / 测试状态 ── */
    add_caption(s_scr, "SW", PAD, 190);
    s_lbl_sw = gui_add_label(s_scr, "RELEASED", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(s_lbl_sw, 76, 190);

    add_caption(s_scr, "EVENT", PAD, 212);
    s_lbl_event = gui_add_label(s_scr, "--", &lv_font_montserrat_20, C_DIM);
    lv_obj_set_pos(s_lbl_event, 76, 212);

    add_caption(s_scr, "STATE", PAD, 234);
    s_lbl_state = gui_add_label(s_scr, "WAIT", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(s_lbl_state, 76, 234);

    /* ── 三项检查清单 ── */
    s_lbl_chk_cw =
        gui_add_label(s_scr, "CW [--]", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_chk_cw, PAD, 260);
    s_lbl_chk_ccw =
        gui_add_label(s_scr, "CCW[--]", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_chk_ccw, 84, 260);
    s_lbl_chk_sw =
        gui_add_label(s_scr, "SW [--]", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_chk_sw, 160, 260);

    add_rule(s_scr, 280);
    /* 操作提示压成一行，腾出底部给 Goose 旁路读数（14px 两行在 320 高度内
       刚好排满：282 与 300，末行底边 314）。 */
    add_caption(s_scr, "CLICK:ENTER  LONG:EXIT", PAD, 282);

    /* Goose 旁路解码：格式 "+020/+005" = 相位步数 / 格数。
       与上方 COUNT 对照：同一次旋转两者应同向、格数一致。 */
    s_lbl_goose = gui_add_label(s_scr, "GOOSE ----/---", &lv_font_montserrat_14,
                                C_DIM);
    lv_obj_set_pos(s_lbl_goose, PAD, 300);

    ESP_LOGI(TAG, "③ EC11 测试屏已创建（240x320，ASCII 终端风格）");
}

lv_obj_t *gui_ec11_screen(void) { return s_scr; }

void gui_ec11_on_show(void) { s_has_last = false; }

/** 逐字段比对，避免结构体 padding 参与 memcmp 造成伪差异。 */
static bool same_snapshot(const ec11_snapshot_t *a,
                          const ec11_snapshot_t *b) {
    return a->count == b->count && a->delta == b->delta && a->dir == b->dir &&
           a->pressed == b->pressed && a->last_event == b->last_event &&
           a->event_seq == b->event_seq && a->event_fresh == b->event_fresh &&
           a->cw_ok == b->cw_ok && a->ccw_ok == b->ccw_ok &&
           a->sw_ok == b->sw_ok && a->state == b->state &&
           a->driver_ready == b->driver_ready &&
           a->raw_g5 == b->raw_g5 && a->raw_g6 == b->raw_g6 &&
           a->raw_g15 == b->raw_g15 && a->goose_pos == b->goose_pos &&
           a->goose_detents == b->goose_detents &&
           a->goose_ready == b->goose_ready;
}

void gui_ec11_update(const ec11_snapshot_t *snap) {
    if (s_scr == NULL || snap == NULL) {
        return; /* 无屏降级：LCD 未起时不能崩 */
    }
    if (s_has_last && same_snapshot(&s_last, snap)) {
        return; /* 20 Hz 调用里绝大多数拍都在这里返回，不取锁不重画 */
    }
    if (!lvgl_port_lock(100)) {
        ESP_LOGW(TAG, "LVGL 锁超时，EC11 页刷新未生效");
        return; /* 不更新缓存 ⇒ 下一拍会重试 */
    }

    char buf[32];

    /* 旋转方向：CW 亮绿 / CCW 琥珀 / IDLE 暗灰，颜色本身也是方向信息 */
    lv_color_t dir_color = C_DIM;
    const char *dir_txt = "IDLE --";
    if (snap->dir == EC11_DIR_CW) {
        dir_txt = "CW  >>";
        dir_color = C_SENSOR_GREEN;
    } else if (snap->dir == EC11_DIR_CCW) {
        dir_txt = "CCW <<";
        dir_color = C_WARN;
    }
    lv_label_set_text(s_lbl_dir, dir_txt);
    lv_obj_set_style_text_color(s_lbl_dir, dir_color, LV_PART_MAIN);

    snprintf(buf, sizeof(buf), "%+05d  / %+d", snap->count, snap->delta);
    lv_label_set_text(s_lbl_count, buf);

    /* 实时引脚电平：旋转/按下时看哪一位翻转，即可核对真实接线 */
    snprintf(buf, sizeof(buf), "G5:%d G6:%d G15:%d", (int)snap->raw_g5,
             (int)snap->raw_g6, (int)snap->raw_g15);
    lv_label_set_text(s_lbl_pins, buf);

    lv_label_set_text(s_lbl_sw, snap->pressed ? "PRESSED" : "RELEASED");
    lv_obj_set_style_text_color(s_lbl_sw, snap->pressed ? C_WARN : C_TEXT,
                                LV_PART_MAIN);

    lv_label_set_text(s_lbl_event,
                      snap->event_fresh
                          ? ec11_probe_event_name(snap->last_event)
                          : "--");
    lv_obj_set_style_text_color(s_lbl_event,
                                snap->event_fresh ? C_ACCENT : C_DIM,
                                LV_PART_MAIN);

    const char *state_txt = "WAIT";
    lv_color_t state_color = C_TEXT;
    switch (snap->state) {
    case EC11_TEST_NO_DRIVER:
        state_txt = "NO DRIVER";
        state_color = C_ALERT;
        break;
    case EC11_TEST_RUNNING:
        state_txt = "TESTING";
        state_color = C_WARN;
        break;
    case EC11_TEST_PASS:
        state_txt = "PASS";
        state_color = C_OK;
        break;
    case EC11_TEST_WAIT:
    default:
        break;
    }
    lv_label_set_text(s_lbl_state, state_txt);
    lv_obj_set_style_text_color(s_lbl_state, state_color, LV_PART_MAIN);

    snprintf(buf, sizeof(buf), "CW [%s]", snap->cw_ok ? "OK" : "--");
    lv_label_set_text(s_lbl_chk_cw, buf);
    lv_obj_set_style_text_color(s_lbl_chk_cw,
                                snap->cw_ok ? C_OK : C_DIM, LV_PART_MAIN);

    snprintf(buf, sizeof(buf), "CCW[%s]", snap->ccw_ok ? "OK" : "--");
    lv_label_set_text(s_lbl_chk_ccw, buf);
    lv_obj_set_style_text_color(s_lbl_chk_ccw,
                                snap->ccw_ok ? C_OK : C_DIM, LV_PART_MAIN);

    snprintf(buf, sizeof(buf), "SW [%s]", snap->sw_ok ? "OK" : "--");
    lv_label_set_text(s_lbl_chk_sw, buf);
    lv_obj_set_style_text_color(s_lbl_chk_sw,
                                snap->sw_ok ? C_OK : C_DIM, LV_PART_MAIN);

    /* Goose 旁路：就绪显示 "+020/+005"（相位步数/格数），未就绪显示占位。
       与上面的 COUNT 对照即可判断 Goose 解码是否与主链路一致。 */
    if (snap->goose_ready) {
        snprintf(buf, sizeof(buf), "GOOSE %+04d/%+03d", (int)snap->goose_pos,
                 (int)snap->goose_detents);
        lv_label_set_text(s_lbl_goose, buf);
        lv_obj_set_style_text_color(s_lbl_goose, C_SENSOR_GREEN, LV_PART_MAIN);
    } else {
        lv_label_set_text(s_lbl_goose, "GOOSE ----/---");
        lv_obj_set_style_text_color(s_lbl_goose, C_DIM, LV_PART_MAIN);
    }

    s_last = *snap;
    s_has_last = true;
    lvgl_port_unlock();
}

#else /* !APP_EC11_TEST —— 默认构建：不建屏、不链接 EC11 UI 逻辑 */

void gui_ec11_create(void) {}
lv_obj_t *gui_ec11_screen(void) { return NULL; }
void gui_ec11_update(const ec11_snapshot_t *snap) { (void)snap; }
void gui_ec11_on_show(void) {}

#endif
