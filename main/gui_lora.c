#include "gui_lora.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "gui_theme.h"
#include "gui_widgets.h"

#if defined(APP_LORA_TEST) && APP_LORA_TEST

/* 四个 GUI 模块共用 TAG "GUI"（判据工具按 TAG 分层，见 tools/陷阱速查.md）。 */
static const char *TAG = "GUI";

#define UI_W 240
#define PAD  8

/* 超过此时长没收到新字节 ⇒ STALE。
 * 🔴 这个判据是**单向**的：`reply_frames` 只增不减，所以只要收到过一个字节，
 *    NO REPLY 就再也不会出现，屏上只能一路走到 STALE。因此误锁的兜底不能放在
 *    这里，必须由 lora_probe 的自动解锁负责（连续零回显会清空 reply_frames，
 *    屏面才回到 NO REPLY）。 */
#define STALE_AFTER_MS 15000U

static lv_obj_t *s_scr;
static lv_obj_t *s_lbl_baud; /* 当前探测波特率 + 是否锁定 */
static lv_obj_t *s_lbl_link;  /* 大字：R<轮次> <槽位>/10 */
static lv_obj_t *s_lbl_state; /* 状态短标签：LINK OK / NO PEER / STALE / UART FAIL */
static lv_obj_t *s_lbl_lb;   /* UART1 内部回环自检结果（区分固件侧 / 模块侧） */
static lv_obj_t *s_lbl_probe;
static lv_obj_t *s_lbl_reply;
static lv_obj_t *s_lbl_bytes;
static lv_obj_t *s_lbl_last;
static lv_obj_t *s_lbl_hex;
static lv_obj_t *s_lbl_ascii;
static lv_obj_t *s_lbl_tag;  /* 最近一条关键事件 + 安全标注（互发实验） */
/* 2026-11-15 00:40 完整帧协议新增的三列小字（与主值同行、右移对齐）：
 * RT=累计重传次数 / CRC=CRC 校验失败帧数 / RSSI=最近一帧信号强度。 */
static lv_obj_t *s_lbl_rt;
static lv_obj_t *s_lbl_crc;
static lv_obj_t *s_lbl_rssi;

static lora_snapshot_t s_last;
static bool s_has_last;

/* ══════════════ 屏面闪烁修复（2026-11-16）══════════════
 *
 * 【现象】④ 屏显示期间整页持续闪烁。
 *
 * 【根因】本页旧实现每次刷新都把 12 个 label **无条件** 全量重写一遍，而
 *   LVGL 9.6 的 `lv_label_set_text()` 内部（`set_text_internal()`/
 *   `lv_label_mark_need_refr_text()`）**不做内容比较**：只要调用就必然执行
 *   `lv_obj_invalidate(obj)`（旧区域）+ 布局完成后再失效一次（新区域）。
 *   `lv_obj_set_style_text_color()` 同理，走 `lv_obj_apply_local_style()` →
 *   `lv_obj_refresh_style()` 也会失效对象区域。
 *
 *   而快照几乎每一拍都在变：
 *     · `rx_bytes` 每收到一个字节 +1（AT 回显、+SEND:OK、+NNMI 全算），
 *       20 Hz 采样下几乎每次都不同 ⇒ `same_snapshot()` 拦不住；
 *     · `last_tag` 每帧固定翻两次（`SEND OK` → `ACK OK`），433 ms/帧。
 *   ⇒ 20 Hz × 18 次调用 ≈ 每秒 300+ 次失效，整页被反复重绘；tag 行真实地
 *     在两个字符串之间来回切换。局部刷屏是"分带"写屏（240×40 一条），
 *     反复重写同一批区域就表现为肉眼可见的闪烁。
 *
 * 【修复】① 每行缓存"已上屏文本/颜色"，只有该行**真的变了**才碰 LVGL；
 *        ② 事件行加"显示稳压"：低优先级事件（SEND OK / AT OK 这类传输
 *           回执）不得抢占已显示的高优先级事件，避免每帧来回翻。
 *   两条都只在 UI 层，不改协议层语义、不改刷新频率、不动已验收的显示配置。
 * ────────────────────────────────────────────────────── */

/** 屏面动态行编号。顺序与 create() 里的挂接一一对应。 */
typedef enum {
    R_BAUD = 0,
    R_STATE,
    R_LINK,
    R_LB,
    R_ROUND,
    R_TX,
    R_ACK,
    R_THIS,
    R_RT,
    R_CRC,
    R_RSSI,
    R_TAG,
    R_HEX,
    R_ASC,
    R_NUM,
} ui_row_t;

static lv_obj_t *s_row[R_NUM];
static char s_row_txt[R_NUM][40]; /* 上次已上屏的字符串（HEX 行最长 8×3=24 字符） */
static lv_color_t s_row_col[R_NUM];
static bool s_row_col_ok[R_NUM];

/** 事件行稳压窗口（ms）：低优先级事件必须等这么久没被同值刷新才允许占屏。 */
#define TAG_HOLD_MS 1500u

/** 与 gui_ec11.c 同款纯色圆角卡片。 */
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

/* ── 计数缩写：把 uint32 压到 ≤5 字符，保证不会顶到右列 ────────────────
 *  ④ 屏 TX / ACK 是 20 号字、从 x=84 起排，右列 RT / CRC 固定在 x=150。
 *  20 号字每字符约 11 px ⇒ 5 字符 = 55 px，84+55 = 139，留 11 px 余量；
 *  第 6 位就会到 150 撞上 RT 列。实测跑两天就能到 6 位（每轮 10 帧）。
 *
 *  分档（最宽 5 字符）：
 *    < 1000        → "999"        原样，不损失精度
 *    < 10000       → "1.2K"       保留一位小数
 *    < 1000000     → "999K"       整数 K
 *    < 10000000    → "1.2M"       保留一位小数
 *    ≥ 10000000    → "4294M"      整数 M（uint32 上限 4294M）
 *
 *  🔴 只在 ≥1000 时才缩写：小数值（重传次数、CRC 错误数通常 <100）仍显示精确值。
 *  🔴 用整数运算，不引入浮点：本文件在 ISR 之外但仍在 20 Hz 刷屏路径上，
 *     且项目整体禁用浮点。 */
static void fmt_count(char *out, size_t cap, uint32_t v) {
    if (v < 1000u) {
        snprintf(out, cap, "%u", (unsigned)v);
    } else if (v < 10000u) {
        snprintf(out, cap, "%u.%uK", (unsigned)(v / 1000u),
                 (unsigned)((v % 1000u) / 100u));
    } else if (v < 1000000u) {
        snprintf(out, cap, "%uK", (unsigned)(v / 1000u));
    } else if (v < 10000000u) {
        snprintf(out, cap, "%u.%uM", (unsigned)(v / 1000000u),
                 (unsigned)((v % 1000000u) / 100000u));
    } else {
        snprintf(out, cap, "%uM", (unsigned)(v / 1000000u));
    }
}

/* ── 行差分：内容一致就完全跳过（跳过 = 不产生任何失效/重绘） ── */
static void row_text(ui_row_t id, const char *txt) {
    if (s_row[id] == NULL) {
        return;
    }
    if (strcmp(s_row_txt[id], txt) == 0) {
        return; /* 🔴 关键：LVGL 自己不比较内容，必须在这里拦掉 */
    }
    snprintf(s_row_txt[id], sizeof(s_row_txt[id]), "%s", txt);
    lv_label_set_text(s_row[id], txt);
}

static void row_color(ui_row_t id, lv_color_t color) {
    if (s_row[id] == NULL) {
        return;
    }
    if (s_row_col_ok[id] && lv_color_eq(s_row_col[id], color)) {
        return;
    }
    s_row_col[id] = color;
    s_row_col_ok[id] = true;
    lv_obj_set_style_text_color(s_row[id], color, LV_PART_MAIN);
}

/* ── 事件行稳压 ──
 * 优先级只用来判断"能否立刻抢占"，数值越大越紧急：0=传输回执（每帧都有，
 * 属于噪声级）、1=正常协议事件、2=异常、3=故障。 */
static char s_tag_shown[16];
static uint32_t s_tag_seen_ms; /* 最近一次"该事件仍在持续"的时刻 */
static bool s_tag_shown_valid;

static uint8_t tag_prio(const char *t) {
    if (t == NULL) {
        return 0;
    }
    if (strcmp(t, "CRC ERR") == 0 || strcmp(t, "MODULE ERR") == 0 ||
        strcmp(t, "BCAST FALLBACK") == 0) {
        return 3;
    }
    if (strcmp(t, "NO ACK") == 0) {
        return 2;
    }
    if (strcmp(t, "ACK OK") == 0 || strcmp(t, "ACK DUP") == 0 ||
        strcmp(t, "REQ>ACK") == 0 || strcmp(t, "BEAT") == 0) {
        return 1;
    }
    return 0; /* SEND OK / AT OK / WAIT */
}

/** 决定是否把候选事件切到屏上；返回值仅用于日志调试时可忽略。
 *  🔴 规则：同值只更新"仍在持续"的时间戳；更高优先级的立即抢占；
 *     更低的必须等 TAG_HOLD_MS 内没有任何同值刷新才允许占屏。
 *     这样每帧必现的 SEND OK 不会再和 ACK OK 交替闪烁。 */
static void tag_offer(const char *cand, uint32_t now_ms) {
    if (cand == NULL || cand[0] == '\0') {
        cand = "WAIT";
    }
    if (!s_tag_shown_valid) {
        snprintf(s_tag_shown, sizeof(s_tag_shown), "%s", cand);
        s_tag_seen_ms = now_ms;
        s_tag_shown_valid = true;
        return;
    }
    if (strcmp(cand, s_tag_shown) == 0) {
        s_tag_seen_ms = now_ms; /* 仍在持续 ⇒ 不允许被低优先级顶掉 */
        return;
    }
    if (tag_prio(cand) > tag_prio(s_tag_shown)) {
        snprintf(s_tag_shown, sizeof(s_tag_shown), "%s", cand);
        s_tag_seen_ms = now_ms;
        return;
    }
    if ((uint32_t)(now_ms - s_tag_seen_ms) >= TAG_HOLD_MS) {
        snprintf(s_tag_shown, sizeof(s_tag_shown), "%s", cand);
        s_tag_seen_ms = now_ms;
    }
}

/** 清空全部差分缓存：进屏 / 重建屏后首次刷新必定写满。 */
static void lora_ui_cache_reset(void) {
    for (int i = 0; i < (int)R_NUM; ++i) {
        s_row_txt[i][0] = '\0';
        s_row_col_ok[i] = false;
    }
    s_tag_shown_valid = false;
    s_tag_shown[0] = '\0';
    s_tag_seen_ms = 0;
}

void gui_lora_create(void) {
    if (s_scr != NULL) {
        return;
    }

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, C_BG, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollable(s_scr, false);

    /* 页眉 */
    lv_obj_t *head = add_panel(s_scr, 0, 0, UI_W, 32);
    lv_obj_set_style_radius(head, 0, LV_PART_MAIN);
    lv_obj_t *title = gui_add_label(head, "LORA TP1110-MK20",
                                    &lv_font_montserrat_20, C_SENSOR_GREEN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, PAD, 6);
    lv_obj_t *page_no = gui_add_label(head, "4/4", &lv_font_montserrat_14,
                                      C_DIM);
    lv_obj_align(page_no, LV_ALIGN_TOP_RIGHT, -PAD, 9);

    /* 接线（静态事实，不是从模块读回的型号参数） */
    s_lbl_baud = gui_add_label(s_scr, "UART1 -- 8N1", &lv_font_montserrat_14,
                               C_DIM);
    lv_obj_set_pos(s_lbl_baud, PAD, 36);
    add_caption(s_scr, "TX:17 RX:18 RST:16(HI-Z)", PAD, 52);
    add_rule(s_scr, 70);

    /* 链路状态大字 */
    add_panel(s_scr, PAD, 76, UI_W - 2 * PAD, 50);
    s_lbl_state = gui_add_label(s_scr, "WAIT", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_state, PAD + 8, 80);
    s_lbl_link = gui_add_label(s_scr, "R0 0/10", &lv_font_montserrat_26, C_DIM);
    lv_obj_set_pos(s_lbl_link, PAD + 8, 96);
    s_lbl_lb = gui_add_label(s_scr, "LB:--", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_lb, 150, 80); /* 与 LINK caption 同行：给大字让出整行 */
    add_rule(s_scr, 132);

    /* 互发实验计数四行：轮次 / 累计发帧 / 累计 ACK / 本轮 10 次进度
     * 右侧三列小字依次是 重传次数 / CRC 错误数 / RSSI，只占主值右侧余量。 */
    add_caption(s_scr, "ROUND", PAD, 140);
    s_lbl_probe = gui_add_label(s_scr, "0", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(s_lbl_probe, 84, 138);

    add_caption(s_scr, "TX", PAD, 162);
    s_lbl_reply = gui_add_label(s_scr, "0", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(s_lbl_reply, 84, 160);
    s_lbl_rt = gui_add_label(s_scr, "RT:0", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_rt, 150, 164);

    add_caption(s_scr, "ACK", PAD, 184);
    s_lbl_bytes = gui_add_label(s_scr, "0", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(s_lbl_bytes, 84, 182);
    s_lbl_crc = gui_add_label(s_scr, "CRC:0", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_crc, 150, 186);

    add_caption(s_scr, "THIS", PAD, 206);
    s_lbl_last = gui_add_label(s_scr, "0/10", &lv_font_montserrat_20, C_TEXT);
    lv_obj_set_pos(s_lbl_last, 84, 204);
    s_lbl_rssi = gui_add_label(s_scr, "RSSI:--", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_rssi, 150, 208);
    add_rule(s_scr, 230);

    /* 最近一帧原始字节：HEX + ASCII 双视图，不解释字段含义 */
    add_caption(s_scr, "HEX", PAD, 236);
    s_lbl_hex = gui_add_label(s_scr, "--", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_hex, 40, 236);

    add_caption(s_scr, "ASC", PAD, 256);
    s_lbl_ascii = gui_add_label(s_scr, "--", &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_ascii, 40, 256);

    /* 最近事件 + 安全标注（RST 不驱动 / 3.3V / 先装天线），动态刷新 */
    s_lbl_tag = gui_add_label(s_scr, "WAIT  VCC3V3 ANT",
                              &lv_font_montserrat_14, C_DIM);
    lv_obj_set_pos(s_lbl_tag, PAD, 276);
    add_rule(s_scr, 294);
    add_caption(s_scr, "GPIO4 DBL: ENTER / EXIT", PAD, 302);

    /* 把动态行挂进差分表（顺序必须与 ui_row_t 一致）。 */
    s_row[R_BAUD] = s_lbl_baud;
    s_row[R_STATE] = s_lbl_state;
    s_row[R_LINK] = s_lbl_link;
    s_row[R_LB] = s_lbl_lb;
    s_row[R_ROUND] = s_lbl_probe;
    s_row[R_TX] = s_lbl_reply;
    s_row[R_ACK] = s_lbl_bytes;
    s_row[R_THIS] = s_lbl_last;
    s_row[R_RT] = s_lbl_rt;
    s_row[R_CRC] = s_lbl_crc;
    s_row[R_RSSI] = s_lbl_rssi;
    s_row[R_TAG] = s_lbl_tag;
    s_row[R_HEX] = s_lbl_hex;
    s_row[R_ASC] = s_lbl_ascii;
    lora_ui_cache_reset();

    ESP_LOGI(TAG, "④ LoRa 信息屏已创建（240x320，ASCII 终端风格）");
}

lv_obj_t *gui_lora_screen(void) { return s_scr; }

void gui_lora_on_show(void) {
    s_has_last = false;
    lora_ui_cache_reset(); /* 进屏首帧重新写满，避免差分缓存与屏面不一致 */
}

/** 时间量只按秒比较 ⇒ 20 Hz 调用里静止状态每秒最多重画一次。
 *
 *  🔴 2026-11-16 闪烁修复：这里**只比对屏上真正显示的字段**。
 *     旧版把 `rx_bytes` / `probe_count` / `reply_frames` / `seq` / `rx_ack` /
 *     `rx_dup` / `seq_gap` / `last_seq` / `timeouts` / `locked` 也纳进来了，
 *     而它们全都**不上屏**：`rx_bytes` 每收到一个字节就 +1（AT 回显、`+SEND:OK`、
 *     `+NNMI` 都算），20 Hz 采样下几乎每拍都不同 ⇒ 早退分支永远不生效，
 *     整页被拖着以 20 Hz 全量刷新。显示正确性由 row_text()/row_color() 的
 *     逐行差分兜底，因此这里只保留"会改变画面"的字段。 */
static bool same_snapshot(const lora_snapshot_t *a,
                          const lora_snapshot_t *b) {
    return a->uart_ready == b->uart_ready &&
           a->loopback_ok == b->loopback_ok && a->baud == b->baud &&
           a->last_len == b->last_len &&
           (a->last_reply_ms / 1000U) == (b->last_reply_ms / 1000U) &&
           a->round == b->round && a->slot == b->slot &&
           a->tx_frames == b->tx_frames && a->rx_hit == b->rx_hit &&
           a->round_hit == b->round_hit && a->tx_retry == b->tx_retry &&
           a->crc_err == b->crc_err && a->local_addr == b->local_addr &&
           a->peer_addr == b->peer_addr &&
           a->addr_unicast == b->addr_unicast &&
           a->last_rssi == b->last_rssi && a->rssi_valid == b->rssi_valid &&
           strcmp(a->last_tag, b->last_tag) == 0 &&
           memcmp(a->last_hex, b->last_hex, LORA_PROBE_HEX_N) == 0 &&
           memcmp(a->last_ascii, b->last_ascii, LORA_PROBE_HEX_N + 1) == 0;
}

void gui_lora_update(const lora_snapshot_t *snap) {
    if (s_scr == NULL || snap == NULL) {
        return;
    }
    if (s_has_last && same_snapshot(&s_last, snap)) {
        return;
    }
    if (!lvgl_port_lock(100)) {
        ESP_LOGW(TAG, "LVGL 锁超时，LoRa 页刷新未生效");
        return; /* 不更新缓存 ⇒ 下一拍重试 */
    }

    char buf[40];
    char num[16];   /* fmt_count 的暂存，给 "RT:" / "CRC:" 拼前缀用 */

    /* 首行同时给出「本机地址>对端地址」：定向生效时可核对是不是点对点 */
    snprintf(buf, sizeof(buf), "UART1 %u  A%u>%u", (unsigned)snap->baud,
             (unsigned)snap->local_addr, (unsigned)snap->peer_addr);
    row_text(R_BAUD, buf);

    /* 状态判据：驱动未起 > 从未收到对端帧 > 回显陈旧 > 链路通。
       🔴 用 rx_hit 而非 reply_frames：本端 `SENT OK` 也会让 reply_frames 增长，
          只有 CRC 校验通过的合法 ACK（rx_hit）才证明对端真的回了数据。 */
    const char *link_txt = "LINK OK";
    lv_color_t link_color = C_OK;
    if (!snap->uart_ready) {
        link_txt = "UART FAIL";
        link_color = C_ALERT;
    } else if (snap->rx_hit == 0) {
        link_txt = "NO PEER";
        link_color = C_WARN;
    } else if (snap->last_reply_ms > STALE_AFTER_MS) {
        link_txt = "STALE";
        link_color = C_WARN;
    }
    row_text(R_STATE, link_txt);
    row_color(R_STATE, link_color);

    /* 大字：当前轮次 + 本轮第几帧（1..10） */
    snprintf(buf, sizeof(buf), "R%u %u/10", (unsigned)snap->round,
             (unsigned)snap->slot);
    row_text(R_LINK, buf);
    row_color(R_LINK, link_color);

    snprintf(buf, sizeof(buf), "LB:%s", snap->loopback_ok ? "PASS" : "FAIL");
    row_text(R_LB, buf);
    row_color(R_LB, snap->loopback_ok ? C_OK : C_ALERT);

    snprintf(buf, sizeof(buf), "%u", (unsigned)snap->round);
    row_text(R_ROUND, buf);
    /* TX / ACK 是累计值，跑两天就过 5 位；缩写到 K/M 才不会顶到右列 */
    fmt_count(buf, sizeof(buf), snap->tx_frames);
    row_text(R_TX, buf);
    fmt_count(buf, sizeof(buf), snap->rx_hit);
    row_text(R_ACK, buf);

    /* 本轮收到次数 / 10 —— 用户要的「显示 10 次并计数」 */
    snprintf(buf, sizeof(buf), "%u/10", (unsigned)snap->round_hit);
    row_text(R_THIS, buf);

    /* 协议层三列：重传 / CRC 错误 / RSSI。CRC>0 说明空口有误码或被截断，
       这是旧版「子串命中」永远看不见的一类问题。 */
    fmt_count(num, sizeof(num), snap->tx_retry);
    snprintf(buf, sizeof(buf), "RT:%s", num);
    row_text(R_RT, buf);
    fmt_count(num, sizeof(num), snap->crc_err);
    snprintf(buf, sizeof(buf), "CRC:%s", num);
    row_text(R_CRC, buf);
    row_color(R_CRC, snap->crc_err ? C_ALERT : C_DIM);
    if (snap->rssi_valid) {
        snprintf(buf, sizeof(buf), "RSSI:%d", (int)snap->last_rssi);
    } else {
        snprintf(buf, sizeof(buf), "RSSI:--");
    }
    row_text(R_RSSI, buf);

    /* 事件行：先过稳压器，再上屏 ⇒ 不再被每帧必现的 SEND OK 顶成闪烁 */
    tag_offer(snap->last_tag[0] ? snap->last_tag : "WAIT", lv_tick_get());
    snprintf(buf, sizeof(buf), "%-9s %s", s_tag_shown,
             snap->addr_unicast ? "P2P" : "BCAST");
    row_text(R_TAG, buf);
    row_color(R_TAG, snap->addr_unicast ? C_OK : C_WARN);

    if (snap->last_len == 0) {
        row_text(R_HEX, "--");
        row_text(R_ASC, "--");
        row_color(R_HEX, C_DIM);
        row_color(R_ASC, C_DIM);
    } else {
        int p = 0;
        for (int i = 0; i < snap->last_len; ++i) {
            p += snprintf(buf + p, sizeof(buf) - (size_t)p, "%02X ",
                          snap->last_hex[i]);
        }
        buf[p] = '\0';
        row_text(R_HEX, buf);

        snprintf(buf, sizeof(buf), "'%s'", snap->last_ascii);
        row_text(R_ASC, buf);
        row_color(R_HEX, C_SENSOR_GREEN);
        row_color(R_ASC, C_TEXT);
    }

    s_last = *snap;
    s_has_last = true;
    lvgl_port_unlock();
}

#else /* !APP_LORA_TEST —— 默认构建：不建屏、不链接 LoRa UI 逻辑 */

void gui_lora_create(void) {}
lv_obj_t *gui_lora_screen(void) { return NULL; }
void gui_lora_update(const lora_snapshot_t *snap) { (void)snap; }
void gui_lora_on_show(void) {}

#endif
