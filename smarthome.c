/* smarthome.c - 智能家居控制面板 (GEC6818, 800x480 framebuffer)
 *
 * 第01组 计科实训项目
 *
 * 功能概览:
 *   - 首页: 客厅/卧室/厨房/浴室四个房间卡片, 侧边四路灯组, 门铃, 智能场景
 *   - 房间页: 灯光开关, 空调/窗帘入口 (厨房和浴室为换气扇/环境信息)
 *   - 空调页: 电源, 制冷/制热/送风, 16~30 度温度, 低/中/高风速
 *   - 窗帘页: 关闭程度 0~100% (100% 完全关闭, 50% 半开, 0% 全开)
 *   - 门铃: 全屏提示, 可联动蜂鸣器, 3 秒自动关闭或轻触关闭
 *
 * 真机编译:
 *   arm-linux-gcc -O2 -Wall -Wextra -std=gnu99 smarthome.c canvas.c \
 *       ui_fonts.c touch.c -o smarthome -lm
 *
 * 主机测试编译: 额外加 -DSH_HOST_TEST
 *
 * 可选硬件联动: 默认尝试 GEC6818 常见 sysfs 节点
 *   /sys/class/leds/led1..led4/brightness          客厅~浴室四路灯
 *   /sys/kernel/gec_ctrl/beep                     课程 Drive_led_beep.ko
 *   /sys/class/leds/beep/brightness               其他板载蜂鸣器
 * 可用环境变量 SH_HW=0 关闭硬件联动, 或 SH_LED1_PATH.../SH_BEEP_PATH
 * 指定自定义节点. 节点不存在时界面仍可完整使用.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <linux/fb.h>

#include "canvas.h"
#include "touch.h"

#define SCREEN_W CV_W
#define SCREEN_H CV_H

#define BELL_DURATION_MS 3000
#define BELL_BUZZER_MS 2000
#define BELL_FRAME_MS 40
#define TOAST_DURATION_MS 2600
#define POLL_BASE_MS 500
#define PAGE_ANIM_MS 180
#define STAGGER_MS 25
#define ICON_FLIGHT_MS 200
#define NUMBER_ANIM_MS 180
#define ANIM_FRAME_MS 40

#define PATH_MAX_LEN 256

/* ------------------------------------------------------------------ */
/* 配色: neutral surfaces + one accent, following de-ai-ui              */
/* ------------------------------------------------------------------ */

#define C_BG          0x0F1115u
#define C_PANEL       0x171A20u
#define C_PANEL2      0x1E222Au
#define C_PANEL_EDGE  0x2B303Au
#define C_TEXT        0xF2F4F7u
#define C_TEXT2       0xA7B0BEu
#define C_TEXT3       0x6F7887u
#define C_DISABLED    0x4A5260u
#define C_ACCENT      0x5BB8D6u
#define C_ACCENT_SOFT 0x20323Bu
#define C_GREEN       0x6DBE9Au
#define C_ORANGE      0xD6A15Bu
#define C_RED         0xC98383u
#define C_WHITE       0xFFFFFFu

/* Compatibility aliases for the neutral theme. */
#define C_BG_TOP      C_BG
#define C_BG_BOTTOM   C_BG
#define C_PANEL_TOP   C_PANEL
#define C_PANEL_BOT   C_PANEL
#define C_CYAN        C_ACCENT
#define C_TEAL        C_ACCENT
#define C_PURPLE      C_ACCENT

#define ICON_ROOM_ID   0
#define ICON_AC_ID     1
#define ICON_CURTAIN_ID 2
#define ICON_HOME_ID   3

#define NUM_AC_TEMP       0
#define NUM_CURTAIN_PCT   1

static int anim_enabled = 1;

/* ------------------------------------------------------------------ */
/* 数据结构                                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    PAGE_HOME = 0,
    PAGE_ROOM,
    PAGE_AC,
    PAGE_CURTAIN
} Page;

typedef enum {
    ROOM_LIVING = 0,
    ROOM_BEDROOM,
    ROOM_KITCHEN,
    ROOM_BATHROOM,
    ROOM_COUNT
} RoomId;

typedef enum {
    AC_COOL = 0,
    AC_HEAT,
    AC_FAN
} AcMode;

typedef struct {
    int x;
    int y;
    int w;
    int h;
} Rect;

typedef struct {
    const char *name;
    const char *english;
    uint32_t accent;
    int has_ac;
    int has_curtain;
    int has_exhaust;
    int humidity;
    int ambient_temp;
} RoomDef;

typedef struct {
    int light_on;
    int ac_on;
    int ac_mode;              /* AcMode */
    int ac_temp;              /* 16..30 */
    int ac_fan;               /* 0 low, 1 mid, 2 high */
    int exhaust_on;
    int curtain_closed;       /* 0 open .. 100 closed */
} RoomState;

typedef struct {
    Page page;
    int active_room;
    RoomState rooms[ROOM_COUNT];
    int bell_active;
    uint64_t bell_start_ms;
    char toast[160];
    uint64_t toast_until_ms;
    int needs_render;

    /* Page enter animation (staggered card groups). */
    int anim_active;
    uint64_t anim_start_ms;
    uint64_t anim_end_ms;

    /* Shared element: icon flying to the header tile. */
    int icon_flight_active;
    uint64_t icon_flight_start_ms;
    int icon_flight_kind;
    int icon_flight_room;
    float icon_from_x;
    float icon_from_y;
    float icon_from_size;

    /* Rolling number animation. */
    int number_anim_active;
    uint64_t number_anim_start_ms;
    int number_anim_room;
    int number_anim_kind;
    int number_anim_old;
    int number_anim_new;

    /* Press feedback / slider state. */
    int press_active;
    Rect press_rect;
    int press_on_slider;
    int slider_dragging;
    int ignore_touch_until_up;
} App;

typedef struct {
    int hour;
    int minute;
    int second;
    char date[40];
    int total_seconds;
} ClockText;

static const RoomDef rooms_def[ROOM_COUNT] = {
    { "客厅", "LIVING ROOM",  C_ACCENT, 1, 1, 0, 55, 25 },
    { "卧室", "BEDROOM",      C_ACCENT, 1, 1, 0, 50, 24 },
    { "厨房", "KITCHEN",      C_ACCENT, 0, 0, 1, 62, 27 },
    { "浴室", "BATHROOM",     C_ACCENT, 0, 0, 1, 78, 26 }
};

static const char *const ac_mode_short[3] = { "制冷", "制热", "送风" };
static const char *const ac_mode_long[3] = { "制冷模式", "制热模式", "送风模式" };
static const char *const fan_short[3] = { "低速", "中速", "高速" };
static const char *const fan_long[3] = { "低风", "中风", "高风" };

enum {
    SCENE_LEAVE = 0,
    SCENE_SLEEP,
    SCENE_COUNT
};

static const char *const scene_names[SCENE_COUNT] = {
    "离家模式", "睡眠模式"
};

static const char *const week_names[7] = {
    "周日", "周一", "周二", "周三", "周四", "周五", "周六"
};

/* 首页布局: 8px grid */
static const Rect room_card_rects[ROOM_COUNT] = {
    { 24, 80, 260, 184 },
    { 300, 80, 260, 184 },
    { 24, 280, 260, 184 },
    { 300, 280, 260, 184 }
};
static const Rect led_panel_rect = { 576, 80, 200, 144 };
static const Rect doorbell_rect = { 576, 240, 200, 72 };
static const Rect scenes_rect = { 576, 328, 200, 136 };
static const Rect scene_button_rects[SCENE_COUNT] = {
    { 592, 372, 168, 34 },
    { 592, 416, 168, 34 }
};

/* 房间页布局 */
static const Rect back_button_rect = { 24, 16, 32, 32 };
static const Rect back_hit_rect = { 16, 8, 48, 48 };
static const Rect light_card_rect = { 24, 80, 752, 104 };
static const Rect room_left_card_rect = { 24, 200, 368, 256 };
static const Rect room_right_card_rect = { 408, 200, 368, 256 };

/* 空调页布局 */
static const Rect ac_left_card_rect = { 24, 80, 368, 376 };
static const Rect ac_right_card_rect = { 408, 80, 368, 376 };
static const Rect ac_power_rect = { 424, 112, 336, 56 };
static const Rect ac_mode_rects[3] = {
    { 424, 208, 104, 56 },
    { 540, 208, 104, 56 },
    { 656, 208, 104, 56 }
};
static const Rect ac_fan_rects[3] = {
    { 424, 296, 104, 56 },
    { 540, 296, 104, 56 },
    { 656, 296, 104, 56 }
};
static const Rect ac_minus_rect = { 72, 296, 64, 64 };
static const Rect ac_plus_rect = { 264, 296, 64, 64 };

/* 窗帘页布局 */
static const Rect curtain_left_card_rect = { 24, 80, 288, 376 };
static const Rect curtain_right_card_rect = { 328, 80, 448, 376 };
static const Rect curtain_slider_hit = { 336, 200, 432, 64 };
static const float curtain_track_x = 352.0f;
static const float curtain_track_w = 400.0f;
static const float curtain_track_y = 240.0f;
static const Rect curtain_preset_rects[3] = {
    { 352, 296, 128, 48 },
    { 488, 296, 128, 48 },
    { 624, 296, 128, 48 }
};

/* 返回按钮的宽裕点击区 */
/* 判断点 (px, py) 是否位于矩形 r 内。 */
static int rect_contains(const Rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

/* 带外扩边距的矩形命中测试，用于扩大触摸判定范围。 */
static int rect_contains_pad(const Rect *r, int x, int y, int pad)
{
    return x >= r->x - pad && x < r->x + r->w + pad &&
           y >= r->y - pad && y < r->y + r->h + pad;
}

/* ------------------------------------------------------------------ */
/* 时间                                                                */
/* ------------------------------------------------------------------ */

/* 读取 CLOCK_MONOTONIC 的毫秒数，为动画、Toast 和蜂鸣器提供不受系统校时影响的单调时基。 */
static uint64_t now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)(tv.tv_usec / 1000);
}

/* 获取本地时间并格式化时、分、秒、日期和中文星期，供顶部状态栏显示。 */
static void get_clock_text(ClockText *out)
{
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    const char *fake_time = getenv("SH_FAKE_TIME");
    const char *fake_date = getenv("SH_FAKE_DATE");

    memset(out, 0, sizeof(*out));
    if (tm != NULL) {
        out->hour = tm->tm_hour;
        out->minute = tm->tm_min;
        out->second = tm->tm_sec;
        snprintf(out->date, sizeof(out->date), "%d月%d日 %s",
                 tm->tm_mon + 1, tm->tm_mday, week_names[tm->tm_wday % 7]);
    } else {
        out->hour = 12;
        out->minute = 0;
        out->second = 0;
        snprintf(out->date, sizeof(out->date), "智能家居");
    }
    if (fake_time != NULL && fake_time[0] != '\0') {
        int h = 0, m = 0, s = 0;
        if (sscanf(fake_time, "%d:%d:%d", &h, &m, &s) == 3) {
            out->hour = h;
            out->minute = m;
            out->second = s;
        } else if (sscanf(fake_time, "%d:%d", &h, &m) == 2) {
            out->hour = h;
            out->minute = m;
            out->second = 0;
        }
    }
    if (fake_date != NULL && fake_date[0] != '\0') {
        snprintf(out->date, sizeof(out->date), "%s", fake_date);
    }
    out->total_seconds = out->hour * 3600 + out->minute * 60 + out->second;
}

/* ------------------------------------------------------------------ */
/* 动画与缓动                                                          */
/* ------------------------------------------------------------------ */

/* 将浮点值限制到 [0.0, 1.0] 区间。 */
static float clamp01(float v)
{
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

/* 三次缓出插值，用于让入场动画由快变慢地停下。 */
static float ease_out_cubic(float t)
{
    float u = 1.0f - clamp01(t);

    return 1.0f - u * u * u;
}

/* 返回指定页面参与错峰入场动画的控件组数。 */
static int page_group_count(Page page)
{
    if (page == PAGE_HOME) return 7;
    if (page == PAGE_ROOM) return 3;
    return 2;
}

/* 记录本次入场动画的起止时间；动画关闭时直接标记结束。 */
static void start_page_animation(App *a)
{
    uint64_t now = now_ms();

    if (!anim_enabled) {
        a->anim_active = 0;
        return;
    }
    a->anim_active = 1;
    a->anim_start_ms = now;
    a->anim_end_ms = now + (uint64_t)PAGE_ANIM_MS +
                     (uint64_t)(page_group_count(a->page) - 1) *
                     (uint64_t)STAGGER_MS;
}

/* 记录共享图标飞向标题栏前的起始位置、尺寸和图标类型。 */
static void start_icon_flight(App *a, int kind, int room,
                              float from_x, float from_y, float from_size)
{
    if (!anim_enabled) return;
    a->icon_flight_active = 1;
    a->icon_flight_start_ms = now_ms();
    a->icon_flight_kind = kind;
    a->icon_flight_room = room;
    a->icon_from_x = from_x;
    a->icon_from_y = from_y;
    a->icon_from_size = from_size;
}

/* 记录温度或百分比变化前后的数值和时间戳，触发数字滚动动画。 */
static void begin_number_anim(App *a, int kind, int room,
                              int old_value, int new_value)
{
    if (!anim_enabled || old_value == new_value) return;
    a->number_anim_active = 1;
    a->number_anim_start_ms = now_ms();
    a->number_anim_kind = kind;
    a->number_anim_room = room;
    a->number_anim_old = old_value;
    a->number_anim_new = new_value;
}

/* 检查是否仍有图标飞行或数字滚动等动画未结束。 */
static int animations_running(const App *a)
{
    uint64_t now = now_ms();

    if (!anim_enabled) return 0;
    if (a->anim_active && now < a->anim_end_ms) return 1;
    if (a->icon_flight_active &&
        now < a->icon_flight_start_ms + (uint64_t)ICON_FLIGHT_MS) {
        return 1;
    }
    if (a->number_anim_active &&
        now < a->number_anim_start_ms + (uint64_t)NUMBER_ANIM_MS) {
        return 1;
    }
    return 0;
}

/* 检查各动画的截止时间，将到期状态复位并标记需要重绘。 */
static void expire_animations(App *a, uint64_t now)
{
    if (a->anim_active && now >= a->anim_end_ms) {
        a->anim_active = 0;
        a->needs_render = 1;
    }
    if (a->icon_flight_active &&
        now >= a->icon_flight_start_ms + (uint64_t)ICON_FLIGHT_MS) {
        a->icon_flight_active = 0;
        a->needs_render = 1;
    }
    if (a->number_anim_active &&
        now >= a->number_anim_start_ms + (uint64_t)NUMBER_ANIM_MS) {
        a->number_anim_active = 0;
        a->needs_render = 1;
    }
}

/* Ease one staggered group in: a short upward move plus fade. */
/* 按分组序号和错峰间隔计算当前动画进度，设置画布透明度和纵向位移。 */
static void stage_begin(const App *a, int stage)
{
    uint64_t now = now_ms();
    int elapsed;
    float t;

    cv_reset_view();
    if (!anim_enabled || !a->anim_active || now >= a->anim_end_ms) return;
    elapsed = (int)(now - a->anim_start_ms) - stage * STAGGER_MS;
    if (elapsed <= 0) {
        cv_set_alpha(0);
        return;
    }
    t = ease_out_cubic((float)elapsed / (float)PAGE_ANIM_MS);
    if (t >= 1.0f) return;
    cv_set_translate(0, (int)((1.0f - t) * 12.0f + 0.5f));
    cv_set_alpha((int)(t * 255.0f + 0.5f));
}

/* 恢复入场动画前的画布视图状态，避免平移和透明度影响后续控件。 */
static void stage_end(void)
{
    cv_reset_view();
}

/* 在数字滚动过程中按进度插值，将中间数值居中绘制。 */
static void draw_number_value(const App *a, int kind, int room,
                              int x, int y, int value, const char *suffix,
                              const UiFont *font, uint32_t color)
{
    char newbuf[32];
    char oldbuf[32];

    snprintf(newbuf, sizeof(newbuf), "%d%s", value, suffix);
    if (!anim_enabled || !a->number_anim_active ||
        a->number_anim_kind != kind || a->number_anim_room != room) {
        cv_text(font, x, y, newbuf, color, 255);
        return;
    }
    {
        uint64_t now = now_ms();
        float t = clamp01((float)(now - a->number_anim_start_ms) /
                          (float)NUMBER_ANIM_MS);
        float e = ease_out_cubic(t);
        int h = cv_font_height(font);
        CvViewState saved;

        if (t >= 1.0f) {
            cv_text(font, x, y, newbuf, color, 255);
            return;
        }
        snprintf(oldbuf, sizeof(oldbuf), "%d%s", a->number_anim_old, suffix);
        cv_save_view(&saved);
        cv_set_clip(x - 4, y - 2, 300, h + 4);
        cv_set_translate(0, -(int)(e * (float)h));
        cv_text(font, x, y, oldbuf, color, 255);
        cv_set_translate(0, (int)((1.0f - e) * (float)h));
        cv_text(font, x, y, newbuf, color, 255);
        cv_restore_view(&saved);
    }
}

/* ------------------------------------------------------------------ */
/* 硬件联动 (sysfs LED / 蜂鸣器)                                        */
/* ------------------------------------------------------------------ */

#ifndef SH_HOST_TEST
#define GEC_BEEP_PATH "/sys/kernel/gec_ctrl/beep"
static int hw_enabled = 0;
static char hw_led_path[ROOM_COUNT][PATH_MAX_LEN];
static char hw_beep_path[PATH_MAX_LEN];
static int hw_led_last[ROOM_COUNT] = { -1, -1, -1, -1 };
static int hw_notice_done = 0;
static int hw_beep_active = 0;
static uint64_t hw_beep_until_ms = 0;

/* 检查当前进程是否对指定路径具有写权限。 */
static int file_writable(const char *path)
{
    return path != NULL && path[0] != '\0' && access(path, W_OK) == 0;
}

/* 以文本方式向 sysfs 节点写入字符串，写完立即关闭文件描述符。 */
static int write_text_file(const char *path, const char *value)
{
    FILE *fp;

    if (path == NULL || path[0] == '\0') return -1;
    fp = fopen(path, "w");
    if (fp == NULL) return -1;
    fputs(value, fp);
    fclose(fp);
    return 0;
}

/* 探测 LED 与蜂鸣器节点：环境变量可覆盖默认路径，SH_HW=0 时关闭硬件联动。 */
static void hw_init(void)
{
    static const char *const led_bases[] = {
        "/sys/class/leds",
        "/sys/devices/platform/leds/leds",
        "/sys/devices/platform/s5p6818-leds/leds",
        "/sys/devices/platform/leds-gpio/leds"
    };
    static const char *const beep_candidates[] = {
        GEC_BEEP_PATH,
        "/sys/class/leds/beep/brightness",
        "/sys/devices/platform/leds/leds/beep/brightness",
        "/sys/class/leds/buzzer/brightness",
        "/sys/devices/platform/leds/leds/buzzer/brightness",
        "/sys/class/leds/pwm-beeper/brightness",
        "/sys/devices/platform/pwm-beeper/brightness",
        "/sys/devices/platform/beep/brightness",
        "/sys/class/misc/beep/brightness"
    };
    const char *env;
    size_t i;
    int j;

    memset(hw_led_path, 0, sizeof(hw_led_path));
    memset(hw_beep_path, 0, sizeof(hw_beep_path));

    env = getenv("SH_HW");
    if (env != NULL && strcmp(env, "0") == 0) {
        printf("硬件联动已关闭 (SH_HW=0)\n");
        return;
    }
    hw_enabled = 1;

    for (i = 0; i < ROOM_COUNT; i++) {
        char env_name[32];
        snprintf(env_name, sizeof(env_name), "SH_LED%d_PATH", (int)i + 1);
        env = getenv(env_name);
        if (env != NULL && env[0] != '\0') {
            snprintf(hw_led_path[i], sizeof(hw_led_path[i]), "%s", env);
            continue;
        }
        for (j = 0; j < (int)(sizeof(led_bases) / sizeof(led_bases[0])); j++) {
            char candidate[PATH_MAX_LEN];
            snprintf(candidate, sizeof(candidate), "%s/led%d/brightness",
                     led_bases[j], (int)i + 1);
            if (file_writable(candidate)) {
                snprintf(hw_led_path[i], sizeof(hw_led_path[i]), "%s",
                         candidate);
                break;
            }
            snprintf(candidate, sizeof(candidate), "%s/LED%d/brightness",
                     led_bases[j], (int)i + 1);
            if (file_writable(candidate)) {
                snprintf(hw_led_path[i], sizeof(hw_led_path[i]), "%s",
                         candidate);
                break;
            }
        }
    }

    env = getenv("SH_BEEP_PATH");
    if (env != NULL && env[0] != '\0') {
        snprintf(hw_beep_path, sizeof(hw_beep_path), "%s", env);
    } else {
        for (j = 0; j < (int)(sizeof(beep_candidates) / sizeof(beep_candidates[0]));
             j++) {
            if (file_writable(beep_candidates[j])) {
                snprintf(hw_beep_path, sizeof(hw_beep_path), "%s",
                         beep_candidates[j]);
                break;
            }
        }
    }

    if (hw_notice_done == 0) {
        printf("硬件联动: LED=%s%s%s%s, 蜂鸣器=%s\n",
               hw_led_path[0][0] ? hw_led_path[0] : "(未找到)",
               hw_led_path[1][0] ? " " : "",
               hw_led_path[1][0] ? hw_led_path[1] : "",
               hw_led_path[2][0] || hw_led_path[3][0] ? " (其余见 sysfs)" : "",
               hw_beep_path[0] ? hw_beep_path : "(未找到)");
        hw_notice_done = 1;
    }
}

/* 将四个房间的灯光状态映射到四路 LED，仅在输出变化时写 sysfs。 */
static void hw_apply_lights(const App *a)
{
    int i;

    if (!hw_enabled) return;
    for (i = 0; i < ROOM_COUNT; i++) {
        int want = a->rooms[i].light_on ? 1 : 0;
        if (hw_led_path[i][0] == '\0') continue;
        if (hw_led_last[i] == want) continue;
        if (write_text_file(hw_led_path[i], want ? "1" : "0") == 0) {
            hw_led_last[i] = want;
        }
    }
}

/* 课程驱动读取整数的首字节。普通 brightness 节点则需要 ASCII 数字。 */
/* 按节点类型写入蜂鸣器状态：课程驱动写 4 字节整数，普通属性写 ASCII 字符。 */
static int hw_beep_write(int on)
{
    int binary = strcmp(hw_beep_path, GEC_BEEP_PATH) == 0;
    const void *data = binary ? (const void *)&on : (on ? "1" : "0");
    size_t len = binary ? sizeof(on) : 1u;
    int fd = open(hw_beep_path, O_WRONLY);
    ssize_t n;

    if (fd < 0) {
        perror(hw_beep_path);
        return -1;
    }
    do {
        n = write(fd, data, len);
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)len) {
        if (n >= 0) errno = EIO;
        perror(hw_beep_path);
    }
    close(fd);
    return n == (ssize_t)len ? 0 : -1;
}

/* 门铃蜂鸣器: 单次连续鸣响, 最长 BELL_BUZZER_MS=2 秒; 非阻塞关闭. */
/* 启动蜂鸣器并设置最长 2 秒的截止时间，调用本身不等待。 */
static void hw_beep_start(void)
{
    if (!hw_enabled) return;
    if (!hw_beep_path[0]) {
        fprintf(stderr, "未找到蜂鸣器，请加载 Drive_led_beep.ko 后重新启动程序\n");
        return;
    }
    if (hw_beep_write(1) < 0) return;
    hw_beep_active = 1;
    hw_beep_until_ms = now_ms() + (uint64_t)BELL_BUZZER_MS;
}

/* 关闭蜂鸣器并清除尚未到期的截止时间。 */
static void hw_beep_stop(void)
{
    if (!hw_beep_active) return;
    if (hw_beep_write(0) < 0) {
        hw_beep_until_ms = now_ms() + 100u;
        return;
    }
    hw_beep_active = 0;
    hw_beep_until_ms = 0u;
}

/* 主循环轮询调用，发现蜂鸣器到期时立即写入关闭状态。 */
static void hw_beep_poll(void)
{
    if (!hw_beep_active) return;
    if (now_ms() >= hw_beep_until_ms) {
        hw_beep_stop();
    }
}

/* 返回距蜂鸣器截止还有多少毫秒；无有效截止时间时返回负值。 */
static uint64_t hw_beep_wait_ms(void)
{
    return hw_beep_active ? hw_beep_until_ms : 0u;
}
#else
static void hw_init(void) { }
static void hw_apply_lights(const App *a) { (void)a; }
static void hw_beep_start(void) { }
static void hw_beep_stop(void) { }
static void hw_beep_poll(void) { }
static uint64_t hw_beep_wait_ms(void) { return 0u; }
#endif

/* ------------------------------------------------------------------ */
/* 绘图小工具与矢量图标                                                 */
/* ------------------------------------------------------------------ */

/* 绘制全屏渐变背景，并在顶部叠加柔和的装饰光晕。 */
static void draw_background(void)
{
    cv_clear(C_BG);
    cv_fill_rect(0, 63, SCREEN_W, 1, C_PANEL_EDGE, 255);
}

/* 以给定字体在 (x, cy) 处按垂直中心绘制文本。 */
static void draw_text_vcenter(const UiFont *font, int x, int cy,
                              const char *text, uint32_t color, int alpha)
{
    int h = cv_font_height(font);

    cv_text(font, x, cy - h / 2, text, color, alpha);
}

/* 在指定矩形内按水平和垂直中心对齐绘制文本。 */
static void draw_text_center_vcenter(const UiFont *font, int cx, int cy,
                                     const char *text, uint32_t color,
                                     int alpha)
{
    int h = cv_font_height(font);
    int w = cv_text_width(font, text);

    cv_text(font, cx - w / 2, cy - h / 2, text, color, alpha);
}

/* 绘制带纵向渐变、圆角和细边框的通用面板。 */
static void draw_panel(float x, float y, float w, float h, float r,
                       uint32_t accent)
{
    (void)accent;
    cv_fill_round_rect(x, y, w, h, r, C_PANEL, 255);
}

/* 绘制胶囊形的小号状态标签。 */
static void draw_pill(float x, float y, float w, float h, const UiFont *font,
                      const char *text, uint32_t fg,
                      uint32_t bg, int bg_alpha,
                      uint32_t edge, int edge_alpha)
{
    float r = h * 0.5f;

    cv_fill_round_rect(x, y, w, h, r, bg, bg_alpha);
    if (edge_alpha > 0) {
        cv_round_rect_outline(x, y, w, h, r, 1.0f, edge, edge_alpha);
    }
    draw_text_center_vcenter(font, (int)(x + w * 0.5f),
                             (int)(y + h * 0.5f), text, fg, 255);
}

/* 绘制开关的轨道和滑块，按开启状态切换颜色。 */
static void draw_switch(int x, int y, int w, int h, int on, uint32_t accent)
{
    int cy = y + h / 2;
    float kr = (float)h * 0.5f - 3.0f;
    float kx = on ? (float)(x + w - h / 2) : (float)(x + h / 2);
    const char *label = on ? "开" : "关";
    uint32_t label_color = on ? 0x10161Au : C_TEXT2;
    int label_x = on ? x + h / 2 : x + w - h / 2;

    cv_fill_round_rect((float)x, (float)y, (float)w, (float)h,
                       (float)h * 0.5f, on ? accent : 0x2A2F38u, 255);
    cv_fill_circle(kx, (float)cy, kr, on ? C_WHITE : C_TEXT2, 255);
    draw_text_center_vcenter(&ui_font_11, label_x, cy, label, label_color,
                             240);
}

/* 绘制表示灯光状态的小圆点。 */
static void draw_led(int cx, int cy, int on, uint32_t accent, float r)
{
    if (on) {
        cv_fill_circle((float)cx, (float)cy, r, accent, 255);
    } else {
        cv_fill_circle((float)cx, (float)cy, r, 0x2A2F38u, 255);
    }
}

/* -------------------------- 图标 ---------------------------------- */

/* 绘制首页（房屋）图标。 */
static void icon_home(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;
    float t = 2.2f * s;

    cv_line(cx - 11.0f * s, cy - 1.0f * s, cx, cy - 11.5f * s, t, color, alpha);
    cv_line(cx, cy - 11.5f * s, cx + 11.0f * s, cy - 1.0f * s, t, color, alpha);
    cv_line(cx - 8.0f * s, cy - 2.5f * s, cx - 8.0f * s, cy + 10.0f * s, t, color, alpha);
    cv_line(cx + 8.0f * s, cy - 2.5f * s, cx + 8.0f * s, cy + 10.0f * s, t, color, alpha);
    cv_line(cx - 8.0f * s, cy + 10.0f * s, cx - 2.7f * s, cy + 10.0f * s, t, color, alpha);
    cv_line(cx + 2.7f * s, cy + 10.0f * s, cx + 8.0f * s, cy + 10.0f * s, t, color, alpha);
    cv_line(cx - 2.7f * s, cy + 10.0f * s, cx - 2.7f * s, cy + 3.5f * s, t, color, alpha);
    cv_line(cx - 2.7f * s, cy + 3.5f * s, cx + 2.7f * s, cy + 3.5f * s, t, color, alpha);
    cv_line(cx + 2.7f * s, cy + 3.5f * s, cx + 2.7f * s, cy + 10.0f * s, t, color, alpha);
}

/* 绘制客厅灯泡图标。 */
static void icon_bulb(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;
    float t = 2.1f * s;

    cv_fill_circle(cx, cy - 3.0f * s, 7.0f * s, color, alpha / 5);
    cv_circle_outline(cx, cy - 3.0f * s, 6.6f * s, t, color, alpha);
    cv_line(cx - 3.6f * s, cy + 5.0f * s, cx - 3.6f * s, cy + 7.4f * s, t, color, alpha);
    cv_line(cx + 3.6f * s, cy + 5.0f * s, cx + 3.6f * s, cy + 7.4f * s, t, color, alpha);
    cv_line(cx - 3.6f * s, cy + 7.4f * s, cx + 3.6f * s, cy + 7.4f * s, t, color, alpha);
    cv_line(cx - 2.0f * s, cy + 9.6f * s, cx + 2.0f * s, cy + 9.6f * s, t, color, alpha);
}

/* 绘制空调制冷模式的雪花图标。 */
static void icon_snowflake(float cx, float cy, float size, uint32_t color,
                           int alpha)
{
    const float pi = 3.14159265f;
    float s = size / 24.0f;
    float R = 11.0f * s;
    float t = 1.9f * s;
    int k;

    for (k = 0; k < 6; k++) {
        float a = (float)k * pi / 3.0f;
        float ex = cx + cosf(a) * R;
        float ey = cy + sinf(a) * R;
        float bx = cx + cosf(a) * R * 0.62f;
        float by = cy + sinf(a) * R * 0.62f;
        float ba1 = a + 0.72f;
        float ba2 = a - 0.72f;

        cv_line(cx, cy, ex, ey, t, color, alpha);
        cv_line(bx, by, bx + cosf(ba1) * R * 0.30f,
                by + sinf(ba1) * R * 0.30f, t * 0.85f, color, alpha);
        cv_line(bx, by, bx + cosf(ba2) * R * 0.30f,
                by + sinf(ba2) * R * 0.30f, t * 0.85f, color, alpha);
    }
}

/* 绘制空调制热模式的太阳图标。 */
static void icon_sun(float cx, float cy, float size, uint32_t color, int alpha)
{
    const float pi = 3.14159265f;
    float s = size / 24.0f;
    int k;

    cv_circle_outline(cx, cy, 5.0f * s, 2.0f * s, color, alpha);
    for (k = 0; k < 8; k++) {
        float a = (float)k * pi / 4.0f;
        cv_line(cx + cosf(a) * 7.6f * s, cy + sinf(a) * 7.6f * s,
                cx + cosf(a) * 10.7f * s, cy + sinf(a) * 10.7f * s,
                2.0f * s, color, alpha);
    }
}

/* 绘制送风或换气扇图标。 */
static void icon_fan(float cx, float cy, float size, uint32_t color, int alpha)
{
    const float pi = 3.14159265f;
    float s = size / 24.0f;
    int k;

    for (k = 0; k < 3; k++) {
        float a = (float)k * 2.0f * pi / 3.0f - pi / 2.0f;
        cv_line(cx, cy, cx + cosf(a) * 9.5f * s, cy + sinf(a) * 9.5f * s,
                4.6f * s, color, alpha);
    }
    cv_circle_outline(cx, cy, 11.0f * s, 1.5f * s, color, alpha / 2);
    cv_fill_circle(cx, cy, 2.1f * s, color, alpha);
}

/* 绘制窗帘图标。 */
static void icon_curtain(float cx, float cy, float size, uint32_t color,
                         int alpha)
{
    float s = size / 24.0f;

    cv_line(cx - 11.0f * s, cy - 8.0f * s, cx + 11.0f * s, cy - 8.0f * s,
            2.2f * s, color, alpha);
    cv_fill_round_rect(cx - 10.5f * s, cy - 5.0f * s, 8.8f * s, 15.5f * s,
                       3.0f * s, color, alpha);
    cv_fill_round_rect(cx + 1.7f * s, cy - 5.0f * s, 8.8f * s, 15.5f * s,
                       3.0f * s, color, alpha);
}

/* 绘制门铃铃铛图标。 */
static void icon_doorbell(float cx, float cy, float size, uint32_t color,
                          int alpha)
{
    float s = size / 24.0f;

    cv_fill_circle(cx, cy - 9.4f * s, 2.2f * s, color, alpha);
    cv_fill_circle(cx, cy - 2.0f * s, 7.2f * s, color, alpha);
    cv_fill_round_rect(cx - 7.2f * s, cy - 1.0f * s, 14.4f * s, 8.2f * s,
                       4.0f * s, color, alpha);
    cv_fill_rect(cx - 8.8f * s, cy + 5.6f * s, 17.6f * s, 2.4f * s,
                 color, alpha);
    cv_fill_circle(cx, cy + 10.0f * s, 2.3f * s, color, alpha);
}

/* 绘制返回箭头图标。 */
static void icon_back(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;
    float t = 2.3f * s;

    cv_line(cx + 5.5f * s, cy, cx - 5.5f * s, cy, t, color, alpha);
    cv_line(cx - 5.5f * s, cy, cx + 1.0f * s, cy - 6.5f * s, t, color, alpha);
    cv_line(cx - 5.5f * s, cy, cx + 1.0f * s, cy + 6.5f * s, t, color, alpha);
}

/* 绘制表示可进入的右向尖括号图标。 */
static void icon_chevron(float cx, float cy, float size, uint32_t color,
                         int alpha)
{
    float s = size / 24.0f;
    float t = 2.2f * s;

    cv_line(cx - 2.0f * s, cy - 5.5f * s, cx + 3.5f * s, cy, t, color, alpha);
    cv_line(cx + 3.5f * s, cy, cx - 2.0f * s, cy + 5.5f * s, t, color, alpha);
}

/* 绘制温度加号图标。 */
static void icon_plus(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;
    float t = 2.4f * s;

    cv_line(cx - 7.0f * s, cy, cx + 7.0f * s, cy, t, color, alpha);
    cv_line(cx, cy - 7.0f * s, cx, cy + 7.0f * s, t, color, alpha);
}

/* 绘制温度减号图标。 */
static void icon_minus(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;
    float t = 2.4f * s;

    cv_line(cx - 7.0f * s, cy, cx + 7.0f * s, cy, t, color, alpha);
}

/* 绘制空调电源图标。 */
static void icon_power(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;
    float t = 2.2f * s;

    cv_arc(cx, cy + 1.0f * s, 7.2f * s, 300.0f, 600.0f, t, color, alpha);
    cv_line(cx, cy - 9.5f * s, cx, cy - 1.0f * s, t, color, alpha);
}

/* 绘制睡眠模式的月牙图标。 */
static void icon_moon(float cx, float cy, float size, uint32_t color,
                      uint32_t bg, int alpha)
{
    float s = size / 24.0f;

    cv_fill_circle(cx - 1.5f * s, cy + 0.5f * s, 8.4f * s, color, alpha);
    cv_fill_circle(cx + 3.2f * s, cy - 2.4f * s, 7.1f * s, bg, 255);
}

/* 绘制离家模式的出门图标。 */
static void icon_door_exit(float cx, float cy, float size, uint32_t color,
                           int alpha)
{
    float s = size / 24.0f;
    float t = 2.0f * s;

    cv_round_rect_outline(cx - 8.0f * s, cy - 9.0f * s, 10.0f * s, 18.0f * s,
                          2.0f * s, t, color, alpha);
    cv_line(cx - 3.0f * s, cy, cx + 9.0f * s, cy, t, color, alpha);
    cv_line(cx + 9.0f * s, cy, cx + 4.5f * s, cy - 4.5f * s, t, color, alpha);
    cv_line(cx + 9.0f * s, cy, cx + 4.5f * s, cy + 4.5f * s, t, color, alpha);
}

/* 绘制湿度水滴图标。 */
static void icon_drop(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;

    cv_line(cx, cy - 9.0f * s, cx, cy + 1.0f * s, 4.2f * s, color, alpha);
    cv_fill_circle(cx, cy + 3.5f * s, 6.4f * s, color, alpha);
}

/* 绘制客厅沙发图标。 */
static void icon_sofa(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;

    cv_fill_round_rect(cx - 9.0f * s, cy - 8.0f * s, 18.0f * s, 10.0f * s,
                       3.4f * s, color, alpha);
    cv_fill_round_rect(cx - 10.0f * s, cy + 0.5f * s, 20.0f * s, 7.0f * s,
                       3.0f * s, color, alpha);
    cv_fill_round_rect(cx - 12.0f * s, cy - 3.0f * s, 5.0f * s, 12.0f * s,
                       2.5f * s, color, alpha);
    cv_fill_round_rect(cx + 7.0f * s, cy - 3.0f * s, 5.0f * s, 12.0f * s,
                       2.5f * s, color, alpha);
    cv_line(cx - 7.0f * s, cy + 8.0f * s, cx - 7.0f * s, cy + 11.0f * s,
            2.0f * s, color, alpha);
    cv_line(cx + 7.0f * s, cy + 8.0f * s, cx + 7.0f * s, cy + 11.0f * s,
            2.0f * s, color, alpha);
}

/* 绘制卧室床铺图标。 */
static void icon_bed(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;

    cv_fill_round_rect(cx - 11.5f * s, cy - 8.0f * s, 4.0f * s, 16.0f * s,
                       2.0f * s, color, alpha);
    cv_fill_round_rect(cx - 8.5f * s, cy - 1.0f * s, 19.5f * s, 7.0f * s,
                       2.4f * s, color, alpha);
    cv_fill_round_rect(cx - 7.5f * s, cy - 6.0f * s, 8.0f * s, 4.8f * s,
                       2.0f * s, color, alpha);
    cv_line(cx - 7.5f * s, cy + 6.5f * s, cx - 7.5f * s, cy + 10.0f * s,
            2.0f * s, color, alpha);
    cv_line(cx + 8.5f * s, cy + 6.5f * s, cx + 8.5f * s, cy + 10.0f * s,
            2.0f * s, color, alpha);
}

/* 绘制厨房锅具图标。 */
static void icon_pot(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;

    cv_fill_round_rect(cx - 8.5f * s, cy - 0.5f * s, 17.0f * s, 10.5f * s,
                       3.6f * s, color, alpha);
    cv_line(cx - 10.0f * s, cy - 3.0f * s, cx + 10.0f * s, cy - 3.0f * s,
            2.2f * s, color, alpha);
    cv_line(cx - 2.2f * s, cy - 5.8f * s, cx + 2.2f * s, cy - 5.8f * s,
            2.0f * s, color, alpha);
    cv_line(cx - 10.0f * s, cy + 3.0f * s, cx - 13.0f * s, cy + 3.0f * s,
            2.0f * s, color, alpha);
    cv_line(cx + 10.0f * s, cy + 3.0f * s, cx + 13.0f * s, cy + 3.0f * s,
            2.0f * s, color, alpha);
    cv_line(cx - 4.5f * s, cy - 8.2f * s, cx - 5.5f * s, cy - 11.0f * s,
            1.7f * s, color, alpha / 2);
    cv_line(cx + 4.5f * s, cy - 8.2f * s, cx + 5.5f * s, cy - 11.0f * s,
            1.7f * s, color, alpha / 2);
}

/* 绘制浴室淋浴图标。 */
static void icon_shower(float cx, float cy, float size, uint32_t color, int alpha)
{
    float s = size / 24.0f;

    cv_line(cx - 7.0f * s, cy - 10.0f * s, cx - 7.0f * s, cy - 6.0f * s,
            2.1f * s, color, alpha);
    cv_line(cx - 7.0f * s, cy - 6.0f * s, cx + 4.0f * s, cy - 6.0f * s,
            2.1f * s, color, alpha);
    cv_fill_circle(cx + 5.2f * s, cy - 3.6f * s, 4.0f * s, color, alpha);
    cv_line(cx - 2.0f * s, cy + 1.0f * s, cx - 4.0f * s, cy + 7.0f * s,
            1.6f * s, color, alpha);
    cv_line(cx + 2.0f * s, cy + 1.0f * s, cx + 1.0f * s, cy + 8.0f * s,
            1.6f * s, color, alpha);
    cv_line(cx + 6.5f * s, cy + 1.0f * s, cx + 8.5f * s, cy + 7.0f * s,
            1.6f * s, color, alpha);
}

/* 根据房间编号选择房间图标。 */
static void icon_for_room(float cx, float cy, float size, uint32_t color,
                          int alpha, int room)
{
    switch (room) {
    case ROOM_LIVING:   icon_sofa(cx, cy, size, color, alpha); break;
    case ROOM_BEDROOM:  icon_bed(cx, cy, size, color, alpha); break;
    case ROOM_KITCHEN:  icon_pot(cx, cy, size, color, alpha); break;
    default:            icon_shower(cx, cy, size, color, alpha); break;
    }
}

/* 根据场景编号选择离家或睡眠图标。 */
static void icon_for_scene(float cx, float cy, float size, uint32_t color,
                           int alpha, int scene)
{
    if (scene == SCENE_LEAVE) {
        icon_door_exit(cx, cy, size, color, alpha);
    } else {
        icon_moon(cx, cy, size, color, C_PANEL2, alpha);
    }
}

/* 根据空调运行模式选择制冷、制热或送风图标。 */
static void icon_for_mode(float cx, float cy, float size, uint32_t color,
                          int alpha, int mode)
{
    if (mode == AC_COOL) {
        icon_snowflake(cx, cy, size, color, alpha);
    } else if (mode == AC_HEAT) {
        icon_sun(cx, cy, size, color, alpha);
    } else {
        icon_fan(cx, cy, size, color, alpha);
    }
}

/* 绘制圆角底座并按图标类型绘制主图标。 */
static void draw_icon_tile(int x, int y, int size, uint32_t accent,
                           int room)
{
    float cx = (float)x + (float)size * 0.5f;
    float cy = (float)y + (float)size * 0.5f;

    (void)accent;
    cv_fill_round_rect((float)x, (float)y, (float)size, (float)size,
                       (float)size * 0.28f, C_PANEL2, 255);
    icon_for_room(cx, cy, (float)size * 0.58f, C_ACCENT, 255, room);
}

/* 根据当前页面和房间，返回标题栏应显示的图标类型。 */
static int page_icon_kind(const App *a)
{
    if (a->page == PAGE_HOME) return ICON_HOME_ID;
    if (a->page == PAGE_ROOM) return ICON_ROOM_ID;
    if (a->page == PAGE_AC) return ICON_AC_ID;
    return ICON_CURTAIN_ID;
}

/* 按图标类型编号分发到对应的图标绘制函数。 */
static void draw_kind_icon(int kind, int room, int mode, float cx, float cy,
                           float size, uint32_t color)
{
    if (kind == ICON_HOME_ID) {
        icon_home(cx, cy, size, color, 255);
    } else if (kind == ICON_ROOM_ID) {
        icon_for_room(cx, cy, size, color, 255, room);
    } else if (kind == ICON_AC_ID) {
        icon_for_mode(cx, cy, size, color, 255, mode);
    } else {
        icon_curtain(cx, cy, size, color, 255);
    }
}

/* 绘制标题栏左侧的小图标底座。 */
static void draw_header_icon_tile(const App *a, int kind, int room, int mode,
                                  int x, int y, int size)
{
    float cx = (float)x + (float)size * 0.5f;
    float cy = (float)y + (float)size * 0.5f;

    (void)a;
    cv_fill_round_rect((float)x, (float)y, (float)size, (float)size,
                       (float)size * 0.28f, C_PANEL2, 255);
    draw_kind_icon(kind, room, mode, cx, cy, (float)size * 0.58f, C_ACCENT);
}

/* 绘制页面切换过程中从原卡片飞向标题栏的共享图标。 */
static void draw_icon_flight(const App *a)
{
    uint64_t now;
    float t, x, y, size;
    int mode;

    if (!a->icon_flight_active) return;
    now = now_ms();
    t = clamp01((float)(now - a->icon_flight_start_ms) /
                (float)ICON_FLIGHT_MS);
    t = ease_out_cubic(t);
    x = a->icon_from_x + (72.0f - a->icon_from_x) * t;
    y = a->icon_from_y + (16.0f - a->icon_from_y) * t;
    size = a->icon_from_size + (32.0f - a->icon_from_size) * t;
    mode = a->rooms[a->icon_flight_room].ac_mode;
    cv_reset_view();
    draw_header_icon_tile(a, a->icon_flight_kind, a->icon_flight_room,
                          mode, (int)x, (int)y, (int)(size + 0.5f));
}

/* 顶部标题栏: 首页显示 Logo, 子页面显示返回按钮和页面图标. */
/* 绘制顶部栏，包括返回按钮、页面标题、图标及日期和时间。 */
static void draw_header(const App *a, const ClockText *clock)
{
    char title[64];
    char timebuf[32];
    const UiFont *title_font = &ui_font_20b;
    int title_x = 72;
    int room = a->active_room;
    int mode = a->rooms[room].ac_mode;

    if (a->page == PAGE_HOME) {
        snprintf(title, sizeof(title), "智能家居");
    } else {
        size_t len;

        snprintf(title, sizeof(title), "%s", rooms_def[room].name);
        len = strlen(title);
        if (a->page == PAGE_AC) {
            snprintf(title + len, sizeof(title) - len, "空调");
        } else if (a->page == PAGE_CURTAIN) {
            snprintf(title + len, sizeof(title) - len, "窗帘");
        }
        title_x = 116;

        cv_fill_round_rect((float)back_button_rect.x,
                           (float)back_button_rect.y,
                           (float)back_button_rect.w,
                           (float)back_button_rect.h, 9.0f, C_PANEL2, 255);
        icon_back((float)back_button_rect.x +
                      (float)back_button_rect.w * 0.5f,
                  (float)back_button_rect.y +
                      (float)back_button_rect.h * 0.5f,
                  18.0f, C_TEXT2, 255);
        if (!a->icon_flight_active) {
            draw_header_icon_tile(a, page_icon_kind(a), room, mode,
                                  72, 16, 32);
        }
    }
    if (a->page == PAGE_HOME) {
        draw_header_icon_tile(a, ICON_HOME_ID, room, mode, 24, 16, 32);
    }

    cv_text(title_font, title_x, 12, title, C_TEXT, 255);
    cv_text_right(&ui_font_11, SCREEN_W - 24, 12, clock->date, C_TEXT2, 235);
    snprintf(timebuf, sizeof(timebuf), "%02d:%02d:%02d",
             clock->hour, clock->minute, clock->second);
    cv_text_right(&ui_font_11, SCREEN_W - 24, 34, timebuf, C_ACCENT, 255);
}

/* 绘制带短文本的临时提示条。 */
static void draw_toast(const App *a)
{
    uint64_t now = now_ms();
    int width;
    float x;
    /* 顶部标题栏中部空白区域, 避免遮挡页面底部提示与卡片. */
    float y = 12.0f;
    float h = 32.0f;
    int text_w;

    if (a->toast[0] == '\0' || now >= a->toast_until_ms) return;
    text_w = cv_text_width(&ui_font_14, a->toast);
    width = text_w + 42;
    if (width > 448) width = 448;
    x = (float)(SCREEN_W - width) / 2.0f;

    cv_fill_round_rect(x, y, (float)width, h, 10.0f, C_PANEL2, 255);
    cv_round_rect_outline(x, y, (float)width, h, 10.0f, 1.0f,
                          C_PANEL_EDGE, 255);
    cv_fill_circle(x + 14.0f, y + h * 0.5f, 3.0f, C_ACCENT, 255);
    draw_text_vcenter(&ui_font_14, (int)x + 24, (int)(y + h * 0.5f),
                      a->toast, C_TEXT, 255);
}

/* ------------------------------------------------------------------ */
/* 帧缓冲输出                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    int fd;
    unsigned char *fb;
    size_t map_size;
    int host_mode;
    int width;
    int height;
    int bits_per_pixel;
    int line_length;
    struct fb_var_screeninfo var;
    uint32_t lut[3][256];
    uint32_t transp_bits;
    int fast32;
} Screen;

#ifndef SH_HOST_TEST
/* 把 8 位颜色通道值缩放到 framebuffer 指定长度的位域，并移到对应偏移位置。 */
static uint32_t channel_to_bits(uint32_t v, const struct fb_bitfield *bf)
{
    uint32_t max;

    if (bf->length == 0 || bf->length > 32) return 0;
    max = (1u << bf->length) - 1u;
    return (uint32_t)(((uint64_t)v * max / 255u) << bf->offset);
}

/* 解析 framebuffer 的位域并建立颜色转换表，同时判断是否可采用 32 位快速写入。 */
static void screen_build_format(Screen *s)
{
    int i;

    for (i = 0; i < 256; i++) {
        s->lut[0][i] = channel_to_bits((uint32_t)i, &s->var.red);
        s->lut[1][i] = channel_to_bits((uint32_t)i, &s->var.green);
        s->lut[2][i] = channel_to_bits((uint32_t)i, &s->var.blue);
    }
    s->transp_bits = channel_to_bits(255u, &s->var.transp);
    s->fast32 = s->bits_per_pixel == 32 &&
                s->var.red.offset == 16 && s->var.red.length == 8 &&
                s->var.green.offset == 8 && s->var.green.length == 8 &&
                s->var.blue.offset == 0 && s->var.blue.length == 8;
}
#endif

#ifdef SH_HOST_TEST
/* 在主机测试模式下，将内存画布保存为 PPM 帧文件。 */
static void host_save_ppm(const uint32_t *pixels)
{
    static int frame_no = 0;
    const char *dir = getenv("SH_FRAME_DIR");
    char path[600];
    FILE *fp;
    int x, y;

    if (dir == NULL || dir[0] == '\0') return;
    snprintf(path, sizeof(path), "%s/frame_%04d.ppm", dir, frame_no++);
    fp = fopen(path, "wb");
    if (fp == NULL) {
        fprintf(stderr, "无法写入截图 %s\n", path);
        return;
    }
    fprintf(fp, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    for (y = 0; y < SCREEN_H; y++) {
        for (x = 0; x < SCREEN_W; x++) {
            uint32_t c = pixels[y * SCREEN_W + x];
            unsigned char rgb[3];
            rgb[0] = (unsigned char)((c >> 16) & 0xFFu);
            rgb[1] = (unsigned char)((c >> 8) & 0xFFu);
            rgb[2] = (unsigned char)(c & 0xFFu);
            fwrite(rgb, 1, sizeof(rgb), fp);
        }
    }
    fclose(fp);
    printf("CAPTURE %s\n", path);
    fflush(stdout);
}
#endif

/* 打开 /dev/fb0，查询屏幕参数并用 mmap 映射显存；主机模式下跳过该步骤。 */
static int screen_open(Screen *s)
{
    memset(s, 0, sizeof(*s));
    s->fd = -1;

#ifdef SH_HOST_TEST
    s->host_mode = 1;
    s->width = SCREEN_W;
    s->height = SCREEN_H;
    s->bits_per_pixel = 32;
    s->line_length = SCREEN_W * 4;
    s->map_size = (size_t)s->line_length * (size_t)s->height;
    s->fb = (unsigned char *)calloc(1, s->map_size);
    if (s->fb == NULL) {
        perror("calloc framebuffer");
        return -1;
    }
    s->fd = open("/tmp/smarthome_fb.raw", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (s->fd < 0) {
        perror("open /tmp/smarthome_fb.raw");
        free(s->fb);
        s->fb = NULL;
        return -1;
    }
    return 0;
#else
    {
        struct fb_fix_screeninfo fix;
        uint32_t size;

        s->fd = open("/dev/fb0", O_RDWR);
        if (s->fd < 0) {
            perror("open /dev/fb0");
            return -1;
        }
        memset(&s->var, 0, sizeof(s->var));
        memset(&fix, 0, sizeof(fix));
        if (ioctl(s->fd, FBIOGET_VSCREENINFO, &s->var) < 0 ||
            ioctl(s->fd, FBIOGET_FSCREENINFO, &fix) < 0) {
            perror("framebuffer ioctl");
            close(s->fd);
            s->fd = -1;
            return -1;
        }
        s->width = (int)s->var.xres;
        s->height = (int)s->var.yres;
        s->bits_per_pixel = (int)s->var.bits_per_pixel;
        s->line_length = (int)fix.line_length;
        if (s->bits_per_pixel != 16 && s->bits_per_pixel != 32) {
            fprintf(stderr, "不支持的帧缓冲色深: %d bpp\n", s->bits_per_pixel);
            close(s->fd);
            s->fd = -1;
            return -1;
        }
        size = (uint32_t)fix.line_length * (uint32_t)s->var.yres;
        s->map_size = size;
        s->fb = (unsigned char *)mmap(NULL, size, PROT_READ | PROT_WRITE,
                                      MAP_SHARED, s->fd, 0);
        if (s->fb == MAP_FAILED) {
            perror("mmap /dev/fb0");
            s->fb = NULL;
            close(s->fd);
            s->fd = -1;
            return -1;
        }
        if (s->width != SCREEN_W || s->height != SCREEN_H) {
            fprintf(stderr, "注意: 帧缓冲为 %dx%d, 界面按 %dx%d 输出\n",
                    s->width, s->height, SCREEN_W, SCREEN_H);
        }
        screen_build_format(s);
        return 0;
    }
#endif
}

/* 解除帧缓冲映射并关闭文件描述符。 */
static void screen_close(Screen *s)
{
#ifdef SH_HOST_TEST
    if (s->fb != NULL) free(s->fb);
#else
    if (s->fb != NULL) munmap(s->fb, s->map_size);
#endif
    if (s->fd >= 0) close(s->fd);
    s->fb = NULL;
    s->fd = -1;
}

/* 将软件画布转换为目标像素格式并写入 framebuffer，或由主机模式导出帧文件。 */
static void screen_present(Screen *s, const uint32_t *pixels)
{
    int x, y;
    int w = s->width < SCREEN_W ? s->width : SCREEN_W;
    int h = s->height < SCREEN_H ? s->height : SCREEN_H;

#ifdef SH_HOST_TEST
    host_save_ppm(pixels);
    {
        uint32_t *dst = (uint32_t *)s->fb;
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                dst[y * w + x] = 0xFF000000u | (pixels[y * SCREEN_W + x] & 0xFFFFFFu);
            }
        }
        if (s->fd >= 0) {
            ssize_t written = pwrite(s->fd, s->fb,
                                     (size_t)s->line_length * (size_t)s->height,
                                     0);
            if (written < 0) {
                perror("pwrite /tmp/smarthome_fb.raw");
            }
        }
    }
#else
    if (s->fast32) {
        for (y = 0; y < h; y++) {
            const uint32_t *src = &pixels[y * SCREEN_W];
            uint32_t *dst = (uint32_t *)(s->fb +
                                         (size_t)y *
                                         (size_t)s->line_length);
            if (s->transp_bits == 0u) {
                memcpy(dst, src, (size_t)w * sizeof(uint32_t));
            } else {
                for (x = 0; x < w; x++) {
                    dst[x] = src[x] | s->transp_bits;
                }
            }
        }
    } else if (s->bits_per_pixel == 32) {
        for (y = 0; y < h; y++) {
            const uint32_t *src = &pixels[y * SCREEN_W];
            uint32_t *row = (uint32_t *)(s->fb +
                                         (size_t)y *
                                         (size_t)s->line_length);
            for (x = 0; x < w; x++) {
                uint32_t c = src[x];
                row[x] = s->lut[0][(c >> 16) & 0xFFu] |
                         s->lut[1][(c >> 8) & 0xFFu] |
                         s->lut[2][c & 0xFFu] |
                         s->transp_bits;
            }
        }
    } else {
        for (y = 0; y < h; y++) {
            const uint32_t *src = &pixels[y * SCREEN_W];
            uint16_t *row = (uint16_t *)(s->fb +
                                         (size_t)y *
                                         (size_t)s->line_length);
            for (x = 0; x < w; x++) {
                uint32_t c = src[x];
                row[x] = (uint16_t)(s->lut[0][(c >> 16) & 0xFFu] |
                                    s->lut[1][(c >> 8) & 0xFFu] |
                                    s->lut[2][c & 0xFFu] |
                                    s->transp_bits);
            }
        }
    }
#endif
}

/* ------------------------------------------------------------------ */
/* 应用状态                                                            */
/* ------------------------------------------------------------------ */

/* 设置顶部提示文本及其自动消失的截止时间，并请求重绘。 */
static void app_toast(App *a, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(a->toast, sizeof(a->toast), fmt, ap);
    va_end(ap);
    a->toast_until_ms = now_ms() + TOAST_DURATION_MS;
    a->needs_render = 1;
}

/* 初始化默认页面、房间参数和各功能开关，并读取动画环境变量。 */
static void app_init(App *a)
{
    int i;

    /* 先清零全部业务字段，再设置首屏默认状态。 */
    memset(a, 0, sizeof(*a));
    a->page = PAGE_HOME;
    a->active_room = ROOM_LIVING;
    a->bell_active = 0;
    a->bell_start_ms = 0;
    a->toast[0] = '\0';
    a->toast_until_ms = 0;
    a->needs_render = 1;

    /* 先让所有房间处于关闭状态；有窗帘的房间默认全关。 */
    for (i = 0; i < ROOM_COUNT; i++) {
        RoomState *st = &a->rooms[i];
        st->light_on = 0;
        st->ac_on = 0;
        st->ac_mode = AC_COOL;
        st->ac_temp = 26;
        st->ac_fan = 0;
        st->exhaust_on = 0;
        st->curtain_closed = (rooms_def[i].has_curtain ? 100 : 0);
    }

    /* 客厅设为使用状态：灯和空调开启，制冷 26℃、中风，窗帘关闭 50%。 */
    /* 初始状态: 客厅有人, 开着灯和空调, 窗帘半开; 其余房间待机. */
    a->rooms[ROOM_LIVING].light_on = 1;
    a->rooms[ROOM_LIVING].ac_on = 1;
    a->rooms[ROOM_LIVING].ac_mode = AC_COOL;
    a->rooms[ROOM_LIVING].ac_temp = 26;
    a->rooms[ROOM_LIVING].ac_fan = 1;
    a->rooms[ROOM_LIVING].curtain_closed = 50;
}

/* 把窗帘关闭百分比归类为“全开”“半开”或“全关”等状态文字。 */
static void curtain_state_short(int closed, char *buf, size_t size)
{
    if (closed <= 0) {
        snprintf(buf, size, "全开");
    } else if (closed >= 100) {
        snprintf(buf, size, "全关");
    } else {
        snprintf(buf, size, "关闭 %d%%", closed);
    }
}

/* ------------------------------------------------------------------ */
/* 首页                                                                */
/* ------------------------------------------------------------------ */

/* 以右边界 right_x 为基准，按垂直中心右对齐绘制文本。 */
static void draw_text_right_vcenter(const UiFont *font, int right_x, int cy,
                                    const char *text, uint32_t color, int alpha)
{
    int h = cv_font_height(font);
    int w = cv_text_width(font, text);

    cv_text(font, right_x - w, cy - h / 2, text, color, alpha);
}

/* 绘制首页单个房间卡片，包括图标、名称、室温及灯光、空调、窗帘或换气扇摘要。 */
static void draw_home_room_card(const App *a, int room)
{
    const Rect *r = &room_card_rects[room];
    const RoomDef *def = &rooms_def[room];
    const RoomState *st = &a->rooms[room];
    char buf[64];
    int x = r->x;
    int y = r->y;
    int row1 = y + 92;
    int row2 = y + 124;
    int row3 = y + 156;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 18.0f, C_ACCENT);
    draw_icon_tile(x + 16, y + 16, 40, def->accent, room);
    cv_text(&ui_font_20b, x + 68, y + 12, def->name, C_TEXT, 255);
    snprintf(buf, sizeof(buf), "%d°C", def->ambient_temp);
    draw_pill((float)(x + r->w - 16 - 64), (float)(y + 16), 64.0f, 24.0f,
              &ui_font_11, buf, C_TEXT2, C_PANEL2, 255, C_PANEL_EDGE, 0);

    cv_fill_rect((float)(x + 16), (float)(y + 64), (float)(r->w - 32), 1.0f,
                 C_PANEL_EDGE, 180);

    draw_led(x + 30, row1, st->light_on, C_ACCENT, 4.5f);
    draw_text_vcenter(&ui_font_14, x + 52, row1, "灯光", C_TEXT2, 255);
    draw_text_right_vcenter(&ui_font_14, x + r->w - 20, row1,
                            st->light_on ? "已开启" : "已关闭",
                            st->light_on ? C_ACCENT : C_DISABLED, 255);

    if (def->has_ac) {
        if (st->ac_on) {
            snprintf(buf, sizeof(buf), "%s %d°C %s",
                     ac_mode_short[st->ac_mode], st->ac_temp,
                     fan_short[st->ac_fan]);
        } else {
            snprintf(buf, sizeof(buf), "已关闭");
        }
        icon_for_mode((float)(x + 30), (float)row2, 18.0f,
                      st->ac_on ? C_ACCENT : C_DISABLED, 255, st->ac_mode);
        draw_text_vcenter(&ui_font_14, x + 52, row2, "空调", C_TEXT2, 255);
        draw_text_right_vcenter(&ui_font_14, x + r->w - 20, row2, buf,
                                st->ac_on ? C_ACCENT : C_DISABLED, 255);

        curtain_state_short(st->curtain_closed, buf, sizeof(buf));
        icon_curtain((float)(x + 30), (float)row3, 17.0f, C_TEXT2, 255);
        draw_text_vcenter(&ui_font_14, x + 52, row3, "窗帘", C_TEXT2, 255);
        draw_text_right_vcenter(&ui_font_14, x + r->w - 20, row3, buf,
                                C_TEXT, 255);
    } else {
        icon_fan((float)(x + 30), (float)row2, 18.0f,
                 st->exhaust_on ? C_ACCENT : C_DISABLED, 255);
        draw_text_vcenter(&ui_font_14, x + 52, row2, "换气扇", C_TEXT2, 255);
        draw_text_right_vcenter(&ui_font_14, x + r->w - 20, row2,
                                st->exhaust_on ? "已开启" : "已关闭",
                                st->exhaust_on ? C_ACCENT : C_DISABLED, 255);

        snprintf(buf, sizeof(buf), "%d%%", def->humidity);
        icon_drop((float)(x + 30), (float)row3, 17.0f, C_TEXT2, 255);
        draw_text_vcenter(&ui_font_14, x + 52, row3, "湿度", C_TEXT2, 255);
        draw_text_right_vcenter(&ui_font_14, x + r->w - 20, row3, buf,
                                C_TEXT, 255);
    }
}

/* 绘制首页右上角的四路灯组状态面板。 */
static void draw_home_led_panel(const App *a)
{
    const Rect *r = &led_panel_rect;
    int x = r->x;
    int y = r->y;
    int on_count = 0;
    int i;
    char buf[24];

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 16.0f,
               C_PANEL_EDGE);
    for (i = 0; i < ROOM_COUNT; i++) {
        if (a->rooms[i].light_on) on_count++;
    }
    cv_text(&ui_font_14, x + 16, y + 12, "四路灯组", C_TEXT, 255);
    snprintf(buf, sizeof(buf), "%d/4 开", on_count);
    cv_text_right(&ui_font_11, x + r->w - 16, y + 12, buf, C_TEXT3, 255);

    for (i = 0; i < ROOM_COUNT; i++) {
        int cy = y + 48 + i * 24;
        int on = a->rooms[i].light_on;

        draw_led(x + 28, cy, on, C_ACCENT, 4.2f);
        draw_text_vcenter(&ui_font_14, x + 48, cy, rooms_def[i].name,
                          on ? C_TEXT : C_TEXT2, 255);
        draw_text_right_vcenter(&ui_font_11, x + r->w - 16, cy,
                                on ? "开" : "关",
                                on ? C_ACCENT : C_DISABLED, 255);
    }
}

/* 绘制首页右侧的门铃入口卡片。 */
static void draw_home_doorbell_panel(void)
{
    const Rect *r = &doorbell_rect;
    int x = r->x;
    int y = r->y;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 16.0f,
               C_ORANGE);
    icon_doorbell((float)(x + 42), (float)(y + 36), 24.0f, C_ACCENT, 255);
    cv_text(&ui_font_20b, x + 70, y + 10, "门铃", C_TEXT, 255);
    cv_text(&ui_font_11, x + 71, y + 42, "轻触模拟访客", C_TEXT3, 255);
    icon_chevron((float)(x + r->w - 24), (float)(y + 36), 14.0f,
                 C_TEXT3, 255);
}

/* 绘制首页右下角的离家、睡眠场景入口。 */
static void draw_home_scenes_panel(void)
{
    const Rect *r = &scenes_rect;
    int x = r->x;
    int y = r->y;
    int i;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 16.0f,
               C_PANEL_EDGE);
    cv_text(&ui_font_14, x + 16, y + 12, "智能场景", C_TEXT, 255);

    for (i = 0; i < SCENE_COUNT; i++) {
        const Rect *b = &scene_button_rects[i];

        cv_fill_round_rect((float)b->x, (float)b->y, (float)b->w,
                           (float)b->h, 10.0f, C_PANEL2, 255);
        icon_for_scene((float)(b->x + 22), (float)(b->y + b->h / 2),
                       16.0f, C_TEXT2, 255, i);
        draw_text_vcenter(&ui_font_14, b->x + 38, b->y + b->h / 2,
                          scene_names[i], C_TEXT2, 255);
        icon_chevron((float)(b->x + b->w - 16), (float)(b->y + b->h / 2),
                     12.0f, C_TEXT3, 255);
    }
}

/* 绘制首页全部内容，并按错峰进度为各控件应用入场动画。 */
static void render_home(const App *a)
{
    int i;

    for (i = 0; i < ROOM_COUNT; i++) {
        stage_begin(a, i);
        draw_home_room_card(a, i);
        stage_end();
    }
    stage_begin(a, 4);
    draw_home_led_panel(a);
    stage_end();
    stage_begin(a, 5);
    draw_home_doorbell_panel();
    stage_end();
    stage_begin(a, 6);
    draw_home_scenes_panel();
    stage_end();
}

/* ------------------------------------------------------------------ */
/* 房间页                                                              */
/* ------------------------------------------------------------------ */

/* 为灯光卡片绘制灯泡图标底座。 */
static void draw_bulb_tile(int x, int y, int size, uint32_t accent)
{
    (void)accent;
    cv_fill_round_rect((float)x, (float)y, (float)size, (float)size,
                       (float)size * 0.28f, C_PANEL2, 255);
    icon_bulb((float)x + (float)size * 0.5f,
              (float)y + (float)size * 0.5f,
              (float)size * 0.56f, C_ACCENT, 255);
}

/* 为空调运行模式按钮绘制对应图标。 */
static void draw_mode_tile(int x, int y, int size, uint32_t accent,
                           int mode, int enabled)
{
    (void)accent;
    cv_fill_round_rect((float)x, (float)y, (float)size, (float)size,
                       (float)size * 0.28f, C_PANEL2, 255);
    icon_for_mode((float)x + (float)size * 0.5f,
                  (float)y + (float)size * 0.5f,
                  (float)size * 0.56f,
                  enabled ? C_ACCENT : C_DISABLED, 255, mode);
}

/* 为窗帘卡片绘制窗户图标底座。 */
static void draw_curtain_tile(int x, int y, int size, uint32_t accent)
{
    (void)accent;
    cv_fill_round_rect((float)x, (float)y, (float)size, (float)size,
                       (float)size * 0.28f, C_PANEL2, 255);
    icon_curtain((float)x + (float)size * 0.5f,
                 (float)y + (float)size * 0.5f,
                 (float)size * 0.58f, C_ACCENT, 255);
}

/* 为环境信息卡片绘制水滴图标底座。 */
static void draw_drop_tile(int x, int y, int size, uint32_t accent)
{
    (void)accent;
    cv_fill_round_rect((float)x, (float)y, (float)size, (float)size,
                       (float)size * 0.28f, C_PANEL2, 255);
    icon_drop((float)x + (float)size * 0.5f,
              (float)y + (float)size * 0.5f,
              (float)size * 0.55f, C_ACCENT, 255);
}

/* 绘制房间页顶部的灯光开关卡片。 */
static void draw_room_light_card(const App *a)
{
    const Rect *r = &light_card_rect;
    const RoomDef *def = &rooms_def[a->active_room];
    const RoomState *st = &a->rooms[a->active_room];
    char sub[80];
    int x = r->x;
    int y = r->y;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 18.0f,
               C_ACCENT);
    draw_bulb_tile(x + 16, y + 24, 56, C_ACCENT);
    cv_text(&ui_font_20b, x + 88, y + 14, "灯光控制", C_TEXT, 255);
    snprintf(sub, sizeof(sub), "%s · 当前%s", def->name,
             st->light_on ? "已开启" : "已关闭");
    cv_text(&ui_font_11, x + 89, y + 50, sub, C_TEXT3, 255);

    draw_switch(x + r->w - 16 - 74, y + (r->h - 36) / 2, 74, 36,
                st->light_on, C_ACCENT);
}

/* 绘制房间页左侧的空调状态摘要卡片。 */
static void draw_room_ac_card(const App *a)
{
    const Rect *r = &room_left_card_rect;
    const RoomState *st = &a->rooms[a->active_room];
    char buf[64];
    const char *status;
    int x = r->x;
    int y = r->y;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 18.0f,
               C_ACCENT);
    draw_mode_tile(x + 16, y + 16, 40, C_ACCENT, st->ac_mode, st->ac_on);
    cv_text(&ui_font_20b, x + 68, y + 14, "空调", C_TEXT, 255);
    status = st->ac_on ? "运行中" : "已关闭";
    draw_pill((float)(x + r->w - 16 - 68), (float)(y + 16), 68.0f, 24.0f,
              &ui_font_11, status,
              st->ac_on ? C_ACCENT : C_TEXT3,
              C_PANEL2, 255, C_PANEL_EDGE, 0);

    snprintf(buf, sizeof(buf), "%d°C", st->ac_temp);
    cv_text(&ui_font_48b, x + 20, y + 52, buf,
            st->ac_on ? C_TEXT : C_DISABLED, 255);

    if (st->ac_on) {
        snprintf(buf, sizeof(buf), "%s · %s", ac_mode_long[st->ac_mode],
                 fan_long[st->ac_fan]);
    } else {
        snprintf(buf, sizeof(buf), "已关闭，点击进入开启");
    }
    cv_text(&ui_font_14, x + 22, y + 128, buf,
            st->ac_on ? C_TEXT2 : C_DISABLED, 255);

    cv_text(&ui_font_11, x + 20, y + 216, "点击进入空调控制", C_TEXT3, 255);
    icon_chevron((float)(x + r->w - 24), (float)(y + 228), 15.0f,
                 C_TEXT3, 255);
}

/* 绘制房间页右侧的窗帘状态与关闭程度卡片。 */
static void draw_room_curtain_card(const App *a)
{
    const Rect *r = &room_right_card_rect;
    const RoomState *st = &a->rooms[a->active_room];
    char buf[64];
    const char *state_text;
    int x = r->x;
    int y = r->y;
    int track_w = r->w - 44;
    int fill_w = track_w * st->curtain_closed / 100;
    int filled;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 18.0f,
               C_ACCENT);
    draw_curtain_tile(x + 16, y + 16, 40, C_ACCENT);
    cv_text(&ui_font_20b, x + 68, y + 14, "窗帘", C_TEXT, 255);

    if (st->curtain_closed <= 0) state_text = "全开";
    else if (st->curtain_closed >= 100) state_text = "全关";
    else state_text = "半开";
    draw_pill((float)(x + r->w - 16 - 68), (float)(y + 16), 68.0f, 24.0f,
              &ui_font_11, state_text,
              st->curtain_closed > 0 ? C_ACCENT : C_TEXT3,
              C_PANEL2, 255, C_PANEL_EDGE, 0);

    snprintf(buf, sizeof(buf), "%d%%", st->curtain_closed);
    cv_text(&ui_font_48b, x + 20, y + 52, buf, C_TEXT, 255);
    cv_text(&ui_font_14, x + 22, y + 128, "关闭程度", C_TEXT2, 255);

    cv_fill_round_rect((float)(x + 22), (float)(y + 160),
                       (float)track_w, 10.0f, 5.0f, C_PANEL2, 255);
    if (fill_w > 0) {
        cv_fill_round_rect((float)(x + 22), (float)(y + 160),
                           (float)fill_w, 10.0f, 5.0f, C_ACCENT, 255);
    }
    cv_text(&ui_font_11, x + 22, y + 176, "全开 0%", C_TEXT3, 255);
    cv_text_right(&ui_font_11, x + r->w - 22, y + 176, "全关 100%",
                  C_TEXT3, 255);

    cv_text(&ui_font_11, x + 20, y + 216, "点击进入窗帘设置", C_TEXT3, 255);
    icon_chevron((float)(x + r->w - 24), (float)(y + 228), 15.0f,
                 C_TEXT3, 255);

    filled = fill_w;
    (void)filled;
}

/* 绘制厨房、浴室房间页中的换气扇卡片。 */
static void draw_room_exhaust_card(const App *a)
{
    const Rect *r = &room_left_card_rect;
    const RoomState *st = &a->rooms[a->active_room];
    int x = r->x;
    int y = r->y;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 18.0f,
               C_ACCENT);
    cv_fill_round_rect((float)(x + 16), (float)(y + 16), 40.0f, 40.0f,
                       11.2f, C_PANEL2, 255);
    icon_fan((float)(x + 36), (float)(y + 36), 22.0f,
             st->exhaust_on ? C_ACCENT : C_DISABLED, 255);
    cv_text(&ui_font_20b, x + 68, y + 14, "换气扇", C_TEXT, 255);
    draw_pill((float)(x + r->w - 16 - 68), (float)(y + 16), 68.0f, 24.0f,
              &ui_font_11, st->exhaust_on ? "运行中" : "已关闭",
              st->exhaust_on ? C_ACCENT : C_TEXT3,
              C_PANEL2, 255, C_PANEL_EDGE, 0);

    icon_fan((float)(x + r->w / 2), (float)(y + 132), 96.0f,
             st->exhaust_on ? C_ACCENT : C_DISABLED,
             st->exhaust_on ? 255 : 220);

    draw_switch(x + 20, y + 196, 74, 36, st->exhaust_on, C_ACCENT);
    cv_text(&ui_font_11, x + 108, y + 206, "轻触卡片切换换气扇",
            C_TEXT3, 255);
}

/* 绘制厨房、浴室房间页中的湿度与室温环境信息卡片。 */
static void draw_room_environment_card(const App *a)
{
    const Rect *r = &room_right_card_rect;
    const RoomDef *def = &rooms_def[a->active_room];
    char buf[32];
    int x = r->x;
    int y = r->y;

    draw_panel((float)x, (float)y, (float)r->w, (float)r->h, 18.0f,
               C_ACCENT);
    draw_drop_tile(x + 16, y + 16, 40, C_ACCENT);
    cv_text(&ui_font_20b, x + 68, y + 14, "环境信息", C_TEXT, 255);

    snprintf(buf, sizeof(buf), "%d%%", def->humidity);
    cv_text(&ui_font_48b, x + 20, y + 52, buf, C_TEXT, 255);
    cv_text(&ui_font_14, x + 22, y + 128, "相对湿度", C_TEXT2, 255);

    cv_fill_rect((float)(x + 22), (float)(y + 160),
                 (float)(r->w - 44), 1.0f, C_PANEL_EDGE, 255);
    draw_text_vcenter(&ui_font_14, x + 22, y + 184, "环境温度", C_TEXT2, 255);
    snprintf(buf, sizeof(buf), "%d°C", def->ambient_temp);
    draw_text_right_vcenter(&ui_font_20b, x + r->w - 22, y + 184,
                            buf, C_TEXT, 255);

    cv_text(&ui_font_11, x + 20, y + 216, "厨房与浴室保持通风，不设空调和窗帘",
            C_TEXT3, 255);
}

/* 绘制当前房间的房间页：灯光卡片及对应的空调/窗帘或换气扇/环境卡片。 */
static void render_room(const App *a)
{
    const RoomDef *def = &rooms_def[a->active_room];

    stage_begin(a, 0);
    draw_room_light_card(a);
    stage_end();
    stage_begin(a, 1);
    if (def->has_ac) {
        draw_room_ac_card(a);
    } else {
        draw_room_exhaust_card(a);
    }
    stage_end();
    stage_begin(a, 2);
    if (def->has_curtain) {
        draw_room_curtain_card(a);
    } else {
        draw_room_environment_card(a);
    }
    stage_end();
}

/* ------------------------------------------------------------------ */
/* 空调详情页                                                          */
/* ------------------------------------------------------------------ */

/* 绘制当前房间的空调详情页，包括温度、电源、模式、风速和禁用状态提示。 */
static void render_ac(const App *a)
{
    const RoomState *st = &a->rooms[a->active_room];
    const Rect *left = &ac_left_card_rect;
    const Rect *right = &ac_right_card_rect;
    int i;

    /* 左侧: 温度 */
    draw_panel((float)left->x, (float)left->y, (float)left->w,
               (float)left->h, 20.0f, C_ACCENT);
    cv_text(&ui_font_14, left->x + 20, left->y + 16, "目标温度", C_TEXT2, 255);
    draw_pill((float)(left->x + left->w - 16 - 76), (float)(left->y + 16),
              76.0f, 24.0f, &ui_font_11,
              st->ac_on ? ac_mode_short[st->ac_mode] : "已关闭",
              st->ac_on ? C_ACCENT : C_TEXT3,
              C_PANEL2, 255, C_PANEL_EDGE, 0);

    draw_number_value(a, NUM_AC_TEMP, a->active_room, left->x + 20,
                      left->y + 56, st->ac_temp, "°C", &ui_font_48b,
                      st->ac_on ? C_TEXT : C_DISABLED);
    cv_text(&ui_font_11, left->x + 20, left->y + 136,
            "16°C ~ 30°C · 每步 1°C", C_TEXT3, 255);

    /* 温度 - 和 + */
    for (i = 0; i < 2; i++) {
        const Rect *b = i == 0 ? &ac_minus_rect : &ac_plus_rect;
        int enabled = st->ac_on && st->ac_mode != AC_FAN;
        uint32_t fg = enabled ? C_ACCENT : C_DISABLED;
        uint32_t bg = C_PANEL2;

        cv_fill_round_rect((float)b->x, (float)b->y, (float)b->w,
                           (float)b->h, (float)b->w * 0.5f, bg, 255);
        if (i == 0) {
            icon_minus((float)(b->x + b->w / 2), (float)(b->y + b->h / 2),
                       24.0f, fg, 255);
        } else {
            icon_plus((float)(b->x + b->w / 2), (float)(b->y + b->h / 2),
                      24.0f, fg, 255);
        }
    }

    if (!st->ac_on) {
        cv_text(&ui_font_14, left->x + 20, left->y + 300, "请先开启空调",
                C_TEXT3, 255);
    } else if (st->ac_mode == AC_FAN) {
        cv_text(&ui_font_14, left->x + 20, left->y + 300, "送风模式不调节温度",
                C_TEXT3, 255);
    } else {
        cv_text(&ui_font_14, left->x + 20, left->y + 300,
                ac_mode_long[st->ac_mode], C_TEXT2, 255);
    }

    /* 右侧: 控制 */
    draw_panel((float)right->x, (float)right->y, (float)right->w,
               (float)right->h, 20.0f, C_ACCENT);
    {
        /* 电源按钮 */
        uint32_t pbg = st->ac_on ? C_ACCENT_SOFT : C_PANEL2;
        uint32_t pfg = st->ac_on ? C_ACCENT : C_TEXT2;
        int cy = ac_power_rect.y + ac_power_rect.h / 2;

        cv_fill_round_rect((float)ac_power_rect.x, (float)ac_power_rect.y,
                           (float)ac_power_rect.w, (float)ac_power_rect.h,
                           14.0f, pbg, 255);
        icon_power((float)(ac_power_rect.x + 32), (float)cy,
                   20.0f, pfg, 255);
        draw_text_vcenter(&ui_font_17, ac_power_rect.x + 56, cy,
                          st->ac_on ? "空调已开启" : "开启空调",
                          st->ac_on ? C_TEXT : C_TEXT2, 255);
        if (st->ac_on) {
            cv_fill_circle((float)(ac_power_rect.x + ac_power_rect.w - 28),
                           (float)cy, 4.0f, C_GREEN, 255);
        }
    }

    cv_text(&ui_font_11, right->x + 16, right->y + 100, "运行模式",
            C_TEXT3, 255);
    for (i = 0; i < 3; i++) {
        const Rect *b = &ac_mode_rects[i];
        int selected = (st->ac_mode == i);
        int enabled = st->ac_on;
        uint32_t fg = selected ? (enabled ? C_ACCENT : C_TEXT3) :
                               (enabled ? C_TEXT : C_DISABLED);
        uint32_t bg = selected && enabled ? C_ACCENT_SOFT : C_PANEL2;

        cv_fill_round_rect((float)b->x, (float)b->y, (float)b->w,
                           (float)b->h, 12.0f, bg, 255);
        icon_for_mode((float)(b->x + b->w / 2), (float)(b->y + 18),
                      16.0f, fg, 255, i);
        draw_text_center_vcenter(&ui_font_11, b->x + b->w / 2, b->y + 40,
                                 ac_mode_short[i], fg, 255);
    }

    cv_text(&ui_font_11, right->x + 16, right->y + 192, "风速档位",
            C_TEXT3, 255);
    for (i = 0; i < 3; i++) {
        const Rect *b = &ac_fan_rects[i];
        int selected = (st->ac_fan == i);
        int enabled = st->ac_on;
        uint32_t fg = selected ? (enabled ? C_ACCENT : C_TEXT3) :
                               (enabled ? C_TEXT : C_DISABLED);
        uint32_t bg = selected && enabled ? C_ACCENT_SOFT : C_PANEL2;

        cv_fill_round_rect((float)b->x, (float)b->y, (float)b->w,
                           (float)b->h, 12.0f, bg, 255);
        draw_text_center_vcenter(&ui_font_14, b->x + b->w / 2,
                                 b->y + b->h / 2, fan_short[i], fg, 255);
    }

    if (!st->ac_on) {
        cv_text(&ui_font_11, right->x + 16, right->y + 344,
                "空调已关闭，请先点击上方按钮开启", C_TEXT3, 255);
    } else if (st->ac_mode == AC_FAN) {
        cv_text(&ui_font_11, right->x + 16, right->y + 344,
                "送风模式仅调节风速", C_TEXT3, 255);
    } else {
        cv_text(&ui_font_11, right->x + 16, right->y + 344,
                "设定温度 16°C ~ 30°C", C_TEXT3, 255);
    }
}

/* ------------------------------------------------------------------ */
/* 窗帘详情页                                                          */
/* ------------------------------------------------------------------ */

/* 绘制当前房间的窗帘详情页，包括窗户示意图、关闭百分比、滑条和预设按钮。 */
static void render_curtain(const App *a)
{
    const RoomState *st = &a->rooms[a->active_room];
    const Rect *left = &curtain_left_card_rect;
    const Rect *right = &curtain_right_card_rect;
    const float track_x = curtain_track_x;
    const float track_y = curtain_track_y;
    const float track_w = curtain_track_w;
    int i;
    int closed = st->curtain_closed;
    float fill_w = track_w * (float)closed / 100.0f;

    /* 左侧: 窗户 + 窗帘示意 */
    draw_panel((float)left->x, (float)left->y, (float)left->w,
               (float)left->h, 20.0f, C_ACCENT);
    cv_text(&ui_font_14, left->x + 20, left->y + 18, "窗户示意", C_TEXT2, 255);

    {
        float wx = (float)(left->x + 32);
        float wy = (float)(left->y + 88);
        float ww = (float)(left->w - 64);
        float wh = 150.0f;

        cv_fill_round_rect(wx, wy, ww, wh, 12.0f, C_PANEL2, 255);
        cv_fill_round_rect(wx + 8.0f, wy + 8.0f, ww - 16.0f, wh - 16.0f,
                           8.0f, C_PANEL, 255);
        cv_fill_circle(wx + ww * 0.36f, wy + 56.0f, 20.0f, C_ACCENT, 150);
        cv_fill_circle(wx + ww * 0.72f, wy + 96.0f, 26.0f, C_ACCENT, 70);
        cv_fill_rect(wx + 8.0f, wy + wh * 0.55f, ww - 16.0f, wh * 0.45f - 8.0f,
                     C_PANEL_EDGE, 255);

        {
            float panel_w = (ww - 16.0f) * 0.5f;
            float curtain_w = panel_w * (float)closed / 100.0f;
            float cy = wy + 8.0f;
            float ch = wh - 16.0f;

            if (curtain_w > 0.0f) {
                cv_fill_round_rect(wx + 8.0f, cy, curtain_w, ch, 4.0f,
                                   C_ACCENT, 200);
                cv_fill_round_rect(wx + ww - 8.0f - curtain_w, cy,
                                   curtain_w, ch, 4.0f, C_ACCENT, 200);
            }
            cv_line(wx + 6.0f, wy + 3.0f, wx + ww - 6.0f, wy + 3.0f,
                    3.0f, C_TEXT2, 230);
            cv_line(wx + 6.0f, wy + 3.0f, wx + 6.0f, wy - 4.0f,
                    3.0f, C_TEXT2, 230);
            cv_line(wx + ww - 6.0f, wy + 3.0f, wx + ww - 6.0f, wy - 4.0f,
                    3.0f, C_TEXT2, 230);
        }
    }

    cv_text(&ui_font_11, left->x + 20, left->y + 344,
            closed <= 0 ? "完全打开，视野通透" :
            (closed >= 100 ? "完全关闭，保护隐私" : "部分遮光，兼顾采光"),
            C_TEXT3, 255);

    /* 右侧: 控制区 */
    draw_panel((float)right->x, (float)right->y, (float)right->w,
               (float)right->h, 20.0f, C_ACCENT);
    cv_text(&ui_font_14, right->x + 24, right->y + 18, "关闭程度", C_TEXT2, 255);

    draw_number_value(a, NUM_CURTAIN_PCT, a->active_room, right->x + 24,
                      right->y + 50, closed, "%", &ui_font_48b, C_TEXT);

    cv_text(&ui_font_11, right->x + 24, right->y + 132,
            "100% = 完全关闭    50% = 打开一半", C_TEXT3, 255);

    /* 滑条 */
    cv_fill_round_rect(track_x, track_y, track_w, 12.0f, 6.0f,
                       C_PANEL2, 255);
    if (fill_w > 0.0f) {
        cv_fill_round_rect(track_x, track_y, fill_w, 12.0f, 6.0f,
                           C_ACCENT, 255);
    }
    {
        float knob_x = track_x + track_w * (float)closed / 100.0f;
        float knob_r = a->slider_dragging || a->press_on_slider ? 14.0f : 12.0f;

        cv_fill_circle(knob_x, track_y + 6.0f, knob_r, C_TEXT, 255);
        cv_fill_circle(knob_x, track_y + 6.0f, knob_r * 0.45f, C_BG, 255);
        cv_circle_outline(knob_x, track_y + 6.0f, knob_r, 1.5f, C_ACCENT, 255);
    }

    cv_text(&ui_font_11, right->x + 24, right->y + 188,
            "拖动滑条，或点选下方预设", C_TEXT3, 255);

    for (i = 0; i < 3; i++) {
        const Rect *b = &curtain_preset_rects[i];
        static const char *const labels[3] = { "全开", "半开", "全关" };
        static const int values[3] = { 0, 50, 100 };
        int selected = (closed == values[i]);
        uint32_t fg = selected ? C_ACCENT : C_TEXT;
        uint32_t bg = selected ? C_ACCENT_SOFT : C_PANEL2;

        cv_fill_round_rect((float)b->x, (float)b->y, (float)b->w,
                           (float)b->h, 12.0f, bg, 255);
        draw_text_center_vcenter(&ui_font_14, b->x + b->w / 2,
                                 b->y + b->h / 2, labels[i], fg, 255);
    }

    cv_text(&ui_font_11, right->x + 24, right->y + 348,
            "关闭比例越高，遮挡越多", C_TEXT3, 255);
}

/* ------------------------------------------------------------------ */
/* 门铃遮罩层                                                          */
/* ------------------------------------------------------------------ */

/* 绘制门铃提示遮罩，包括铃铛图标、提示文字和剩余时间进度条。 */
static void draw_bell_overlay(const App *a)
{
    uint64_t now = now_ms();
    uint64_t elapsed_ms = now >= a->bell_start_ms ? now - a->bell_start_ms : 0;
    int remaining = (int)(elapsed_ms < (uint64_t)BELL_DURATION_MS
                              ? (uint64_t)BELL_DURATION_MS - elapsed_ms : 0);
    float cx = 400.0f;
    float cy = 146.0f;
    float elapsed = (float)elapsed_ms;
    float first = fmodf(elapsed, 1260.0f) / 1260.0f;
    float second = fmodf(elapsed + 420.0f, 1260.0f) / 1260.0f;
    float third = fmodf(elapsed + 840.0f, 1260.0f) / 1260.0f;
    float bar_w = 220.0f;

    cv_fill_rect(0.0f, 0.0f, (float)SCREEN_W, (float)SCREEN_H,
                 0x000000, 150);
    draw_panel(210.0f, 88.0f, 380.0f, 270.0f, 20.0f, C_ORANGE);

    cv_circle_outline(cx, cy, 38.0f + 18.0f * first, 2.0f, C_ORANGE,
                      (int)((1.0f - first) * 70.0f));
    cv_circle_outline(cx, cy, 38.0f + 18.0f * second, 2.0f, C_ORANGE,
                      (int)((1.0f - second) * 70.0f));
    cv_circle_outline(cx, cy, 38.0f + 18.0f * third, 2.0f, C_ORANGE,
                      (int)((1.0f - third) * 70.0f));

    cv_fill_circle(cx, cy, 38.0f, C_PANEL2, 255);
    icon_doorbell(cx, cy, 40.0f, C_ORANGE, 255);

    draw_text_center_vcenter(&ui_font_26b, 400, 224, "叮咚", C_TEXT, 255);
    draw_text_center_vcenter(&ui_font_14, 400, 260, "访客按响了门铃", C_TEXT2, 255);
    cv_fill_rect(260.0f, 280.0f, 280.0f, 1.0f, C_PANEL_EDGE, 255);
    draw_text_center_vcenter(&ui_font_11, 400, 300, "轻触任意位置关闭", C_TEXT3, 235);

    cv_fill_round_rect(290.0f, 326.0f, bar_w, 5.0f, 2.5f, C_PANEL2, 255);
    cv_fill_round_rect(290.0f, 326.0f,
                       bar_w * (float)remaining / (float)BELL_DURATION_MS,
                       5.0f, 2.5f, C_ORANGE, 245);
}

/* 在按下的控件外绘制高亮边框，提供触觉式的视觉反馈。 */
static void draw_press_overlay(const App *a)
{
    CvViewState saved;
    float r;
    int circle_button = 0;

    if (!a->press_active || a->bell_active) return;
    /* The slider already enlarges its knob while pressed. */
    if (a->press_on_slider) return;

    if (a->page == PAGE_AC &&
        ((a->press_rect.x == ac_minus_rect.x &&
          a->press_rect.y == ac_minus_rect.y &&
          a->press_rect.w == ac_minus_rect.w &&
          a->press_rect.h == ac_minus_rect.h) ||
         (a->press_rect.x == ac_plus_rect.x &&
          a->press_rect.y == ac_plus_rect.y &&
          a->press_rect.w == ac_plus_rect.w &&
          a->press_rect.h == ac_plus_rect.h))) {
        circle_button = 1;
    }

    cv_save_view(&saved);
    cv_reset_view();
    if (circle_button) {
        float cx = (float)a->press_rect.x + (float)a->press_rect.w * 0.5f;
        float cy = (float)a->press_rect.y + (float)a->press_rect.h * 0.5f;
        float radius = (float)a->press_rect.w * 0.5f;

        cv_fill_circle(cx, cy, radius, C_ACCENT, 26);
        cv_circle_outline(cx, cy, radius - 0.75f, 1.5f, C_ACCENT, 110);
    } else {
        r = a->press_rect.h >= 64 ? 16.0f : 12.0f;
        cv_fill_round_rect((float)a->press_rect.x, (float)a->press_rect.y,
                           (float)a->press_rect.w, (float)a->press_rect.h,
                           r, C_ACCENT, 26);
        cv_round_rect_outline((float)a->press_rect.x, (float)a->press_rect.y,
                              (float)a->press_rect.w, (float)a->press_rect.h,
                              r, 1.5f, C_ACCENT, 110);
    }
    cv_restore_view(&saved);
}

/* 清空画布并重设视图后，按当前 Page 调用对应页面的渲染函数，再叠加提示或遮罩。 */
static void render_app(App *a, Screen *screen)
{
    ClockText clock;

    get_clock_text(&clock);
    draw_background();
    draw_header(a, &clock);
    switch (a->page) {
    case PAGE_HOME:    render_home(a); break;
    case PAGE_ROOM:    render_room(a); break;
    case PAGE_AC:      render_ac(a); break;
    case PAGE_CURTAIN: render_curtain(a); break;
    default: break;
    }
    draw_press_overlay(a);
    draw_icon_flight(a);
    draw_toast(a);
    if (a->bell_active) {
        draw_bell_overlay(a);
    }
    screen_present(screen, cv_pixels());
    a->needs_render = 0;
}

/* ------------------------------------------------------------------ */
/* 交互                                                                */
/* ------------------------------------------------------------------ */

/* 清除当前 Toast 文本及其截止时间。 */
static void app_clear_toast(App *a)
{
    a->toast[0] = '\0';
    a->toast_until_ms = 0;
}

/* 切换当前页面，清除按压、Toast 等瞬时状态并启动新页面的入场动画。 */
static void goto_page(App *a, Page page)
{
    a->page = page;
    app_clear_toast(a);
    a->needs_render = 1;
    a->icon_flight_active = 0;
    a->number_anim_active = 0;
    a->press_active = 0;
    a->press_on_slider = 0;
    a->slider_dragging = 0;
    start_page_animation(a);
}

/* 设置当前房间编号并进入该房间的房间页。 */
static void enter_room(App *a, int room)
{
    a->active_room = room;
    goto_page(a, PAGE_ROOM);
}

/* 根据当前页面返回上一级：详情页回房间页，房间页回首页。 */
static void go_back(App *a)
{
    if (a->page == PAGE_ROOM) {
        goto_page(a, PAGE_HOME);
    } else if (a->page == PAGE_AC || a->page == PAGE_CURTAIN) {
        goto_page(a, PAGE_ROOM);
    }
}

/* 切换当前房间的灯光开关状态并请求重绘。 */
static void toggle_room_light(App *a, int room)
{
    RoomState *st = &a->rooms[room];

    st->light_on = !st->light_on;
    hw_apply_lights(a);
    app_toast(a, "%s灯光已%s", rooms_def[room].name,
              st->light_on ? "开启" : "关闭");
    a->needs_render = 1;
}

/* 切换当前房间的换气扇开关状态并请求重绘。 */
static void toggle_room_exhaust(App *a, int room)
{
    RoomState *st = &a->rooms[room];

    st->exhaust_on = !st->exhaust_on;
    app_toast(a, "%s换气扇已%s", rooms_def[room].name,
              st->exhaust_on ? "开启" : "关闭");
    a->needs_render = 1;
}

/* 启动门铃：记录开始时间、清除 Toast、开始蜂鸣并触发遮罩重绘。 */
static void start_doorbell(App *a)
{
    a->bell_active = 1;
    a->bell_start_ms = now_ms();
    app_clear_toast(a);
    a->needs_render = 1;
    printf("门铃: 叮咚（蜂鸣器最长 %d 秒）\n", BELL_BUZZER_MS / 1000);
    fflush(stdout);
    hw_beep_start();
}

/* 按离家或睡眠场景批量设置各房间状态，并显示顶部提示。 */
static void apply_scene(App *a, int scene)
{
    int i;

    if (scene == SCENE_LEAVE) {
        for (i = 0; i < ROOM_COUNT; i++) {
            a->rooms[i].light_on = 0;
            a->rooms[i].ac_on = 0;
            a->rooms[i].exhaust_on = 0;
            if (rooms_def[i].has_curtain) a->rooms[i].curtain_closed = 100;
        }
        app_toast(a, "离家模式：灯光/空调/换气扇已关闭，窗帘全关");
    } else {
        for (i = 0; i < ROOM_COUNT; i++) {
            a->rooms[i].light_on = 0;
            a->rooms[i].exhaust_on = 0;
            if (rooms_def[i].has_curtain) a->rooms[i].curtain_closed = 100;
        }
        a->rooms[ROOM_LIVING].ac_on = 0;
        a->rooms[ROOM_BEDROOM].ac_on = 1;
        a->rooms[ROOM_BEDROOM].ac_mode = AC_COOL;
        a->rooms[ROOM_BEDROOM].ac_temp = 26;
        a->rooms[ROOM_BEDROOM].ac_fan = 0;
        app_toast(a, "睡眠模式：卧室空调 26°C 低风，其余关闭");
    }
    hw_apply_lights(a);
    a->needs_render = 1;
}

/* 切换当前房间空调的电源状态。 */
static void ac_toggle_power(App *a)
{
    RoomState *st = &a->rooms[a->active_room];

    st->ac_on = !st->ac_on;
    app_toast(a, "%s空调已%s", rooms_def[a->active_room].name,
              st->ac_on ? "开启" : "关闭");
    a->needs_render = 1;
}

/* 选择空调运行模式；关机时拒绝操作并给出提示。 */
static void ac_select_mode(App *a, int mode)
{
    RoomState *st = &a->rooms[a->active_room];

    if (!st->ac_on) {
        app_toast(a, "请先开启空调");
        return;
    }
    st->ac_mode = mode;
    app_toast(a, "已切换至%s", ac_mode_long[mode]);
    a->needs_render = 1;
}

/* 选择空调风速档位；关机时拒绝操作并给出提示。 */
static void ac_select_fan(App *a, int fan)
{
    RoomState *st = &a->rooms[a->active_room];

    if (!st->ac_on) {
        app_toast(a, "请先开启空调");
        return;
    }
    st->ac_fan = fan;
    app_toast(a, "风速已设为%s", fan_short[fan]);
    a->needs_render = 1;
}

/* 调整目标温度：检查电源、送风模式和 16～30 ℃ 边界，成功后启动数字动画并提示。 */
static void ac_change_temp(App *a, int delta)
{
    RoomState *st = &a->rooms[a->active_room];
    int next;

    if (!st->ac_on) {
        app_toast(a, "请先开启空调");
        return;
    }
    if (st->ac_mode == AC_FAN) {
        app_toast(a, "送风模式无需调节温度");
        return;
    }
    next = st->ac_temp + delta;
    if (next < 16 || next > 30) {
        app_toast(a, "温度范围为 16°C ~ 30°C");
        return;
    }
    {
        int old_temp = st->ac_temp;
        st->ac_temp = next;
        begin_number_anim(a, NUM_AC_TEMP, a->active_room, old_temp, next);
    }
    app_toast(a, "目标温度 %d°C", st->ac_temp);
    a->needs_render = 1;
}

/* 将滑条上的横坐标换算为 0～100 的关闭百分比，并四舍五入到 5% 的步长。 */
static int curtain_pct_from_x(int x)
{
    float ratio = ((float)x - curtain_track_x) / curtain_track_w;
    int pct;

    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;
    pct = (int)(ratio * 100.0f + 0.5f);
    pct = ((pct + 2) / 5) * 5;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

/* 写入窗帘关闭百分比，按需触发数字动画并显示提示。 */
static void curtain_set_percent(App *a, int closed)
{
    RoomState *st = &a->rooms[a->active_room];
    int old;

    if (closed < 0) closed = 0;
    if (closed > 100) closed = 100;
    old = st->curtain_closed;
    st->curtain_closed = closed;
    if (old != closed) {
        begin_number_anim(a, NUM_CURTAIN_PCT, a->active_room, old, closed);
    }
    if (closed == 0) {
        app_toast(a, "窗帘已全开 (关闭程度 0%%)");
    } else if (closed == 100) {
        app_toast(a, "窗帘已全关 (关闭程度 100%%)");
    } else {
        app_toast(a, "窗帘关闭程度 %d%%", closed);
    }
    a->needs_render = 1;
}

/* 处理滑条拖动，根据当前触点横坐标实时更新窗帘状态。 */
static void curtain_drag_to_x(App *a, int x)
{
    RoomState *st = &a->rooms[a->active_room];
    int pct = curtain_pct_from_x(x);

    if (pct != st->curtain_closed) {
        st->curtain_closed = pct;
        a->needs_render = 1;
    }
}

/* 判断点击坐标是否落在给定矩形内。 */
static int gesture_tap_in(const Rect *r, const TouchGesture *g)
{
    return g->kind == TOUCH_GESTURE_TAP &&
           rect_contains(r, g->end_x, g->end_y);
}

/* 处理首页点击：房间卡片、灯光行、门铃和场景按钮。 */
static void handle_home_gesture(App *a, const TouchGesture *g)
{
    int i;

    if (g->kind != TOUCH_GESTURE_TAP) return;

    for (i = 0; i < ROOM_COUNT; i++) {
        if (gesture_tap_in(&room_card_rects[i], g)) {
            const Rect *r = &room_card_rects[i];

            enter_room(a, i);
            start_icon_flight(a, ICON_ROOM_ID, i,
                              (float)(r->x + 16), (float)(r->y + 16), 40.0f);
            return;
        }
    }
    if (gesture_tap_in(&doorbell_rect, g)) {
        start_doorbell(a);
        return;
    }
    for (i = 0; i < SCENE_COUNT; i++) {
        if (gesture_tap_in(&scene_button_rects[i], g)) {
            apply_scene(a, i);
            return;
        }
    }
}

/* 处理房间页点击：返回、灯光开关、空调/窗帘入口或换气扇。 */
static void handle_room_gesture(App *a, const TouchGesture *g)
{
    const RoomDef *def = &rooms_def[a->active_room];

    if (g->kind != TOUCH_GESTURE_TAP) return;

    if (gesture_tap_in(&back_hit_rect, g)) {
        go_back(a);
        return;
    }
    if (gesture_tap_in(&light_card_rect, g)) {
        toggle_room_light(a, a->active_room);
        return;
    }
    if (def->has_ac) {
        if (gesture_tap_in(&room_left_card_rect, g)) {
            goto_page(a, PAGE_AC);
            start_icon_flight(a, ICON_AC_ID, a->active_room,
                              (float)(room_left_card_rect.x + 16),
                              (float)(room_left_card_rect.y + 16), 40.0f);
            return;
        }
        if (gesture_tap_in(&room_right_card_rect, g)) {
            goto_page(a, PAGE_CURTAIN);
            start_icon_flight(a, ICON_CURTAIN_ID, a->active_room,
                              (float)(room_right_card_rect.x + 16),
                              (float)(room_right_card_rect.y + 16), 40.0f);
            return;
        }
    } else {
        if (gesture_tap_in(&room_left_card_rect, g)) {
            toggle_room_exhaust(a, a->active_room);
            return;
        }
    }
}

/* 处理空调页点击：返回、电源、模式、风速及加减温度。 */
static void handle_ac_gesture(App *a, const TouchGesture *g)
{
    int i;

    if (g->kind != TOUCH_GESTURE_TAP) return;

    if (gesture_tap_in(&back_hit_rect, g)) {
        go_back(a);
        return;
    }
    if (gesture_tap_in(&ac_power_rect, g)) {
        ac_toggle_power(a);
        return;
    }
    for (i = 0; i < 3; i++) {
        if (gesture_tap_in(&ac_mode_rects[i], g)) {
            ac_select_mode(a, i);
            return;
        }
    }
    for (i = 0; i < 3; i++) {
        if (gesture_tap_in(&ac_fan_rects[i], g)) {
            ac_select_fan(a, i);
            return;
        }
    }
    if (gesture_tap_in(&ac_minus_rect, g)) {
        ac_change_temp(a, -1);
        return;
    }
    if (gesture_tap_in(&ac_plus_rect, g)) {
        ac_change_temp(a, 1);
        return;
    }
}

/* 处理窗帘页点击：返回、滑条点击和三个预设按钮。 */
static void handle_curtain_gesture(App *a, const TouchGesture *g)
{
    int i;
    int on_slider = 0;

    if (g->kind == TOUCH_GESTURE_TAP) {
        if (gesture_tap_in(&back_hit_rect, g)) {
            go_back(a);
            return;
        }
        on_slider = rect_contains_pad(&curtain_slider_hit,
                                      g->end_x, g->end_y, 8);
    } else if (g->kind == TOUCH_GESTURE_LEFT ||
               g->kind == TOUCH_GESTURE_RIGHT) {
        on_slider = rect_contains_pad(&curtain_slider_hit,
                                      g->start_x, g->start_y, 8);
    }

    if (on_slider) {
        float ratio = ((float)g->end_x - curtain_track_x) / curtain_track_w;
        int pct;

        if (ratio < 0.0f) ratio = 0.0f;
        if (ratio > 1.0f) ratio = 1.0f;
        pct = (int)(ratio * 100.0f + 0.5f);
        pct = ((pct + 2) / 5) * 5;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        curtain_set_percent(a, pct);
        return;
    }

    if (g->kind != TOUCH_GESTURE_TAP) return;
    for (i = 0; i < 3; i++) {
        static const int values[3] = { 0, 50, 100 };
        if (gesture_tap_in(&curtain_preset_rects[i], g)) {
            curtain_set_percent(a, values[i]);
            return;
        }
    }
}

/* 按当前页面把点击手势分发给对应的业务处理函数。 */
static void handle_gesture(App *a, const TouchGesture *g)
{
    if (g->kind == TOUCH_GESTURE_NONE) return;

    if (a->bell_active) {
        if (g->kind == TOUCH_GESTURE_TAP) {
            a->bell_active = 0;
            hw_beep_stop();
            a->needs_render = 1;
        }
        return;
    }

    switch (a->page) {
    case PAGE_HOME:    handle_home_gesture(a, g); break;
    case PAGE_ROOM:    handle_room_gesture(a, g); break;
    case PAGE_AC:      handle_ac_gesture(a, g); break;
    case PAGE_CURTAIN: handle_curtain_gesture(a, g); break;
    default: break;
    }
}

/* 处理按下位置：判断是否命中可交互控件，记录按压高亮区域或进入滑条拖动状态。 */
static int find_press_rect(const App *a, int x, int y, Rect *out,
                           int *is_slider)
{
    int i;

    *is_slider = 0;
    if (a->bell_active) return 0;

    if (a->page == PAGE_HOME) {
        for (i = 0; i < ROOM_COUNT; i++) {
            if (rect_contains(&room_card_rects[i], x, y)) {
                *out = room_card_rects[i];
                return 1;
            }
        }
        if (rect_contains(&doorbell_rect, x, y)) {
            *out = doorbell_rect;
            return 1;
        }
        for (i = 0; i < SCENE_COUNT; i++) {
            if (rect_contains(&scene_button_rects[i], x, y)) {
                *out = scene_button_rects[i];
                return 1;
            }
        }
        return 0;
    }

    if (a->page == PAGE_ROOM) {
        const RoomDef *def = &rooms_def[a->active_room];

        if (rect_contains(&back_hit_rect, x, y)) {
            *out = back_button_rect;
            return 1;
        }
        if (rect_contains(&light_card_rect, x, y)) {
            *out = light_card_rect;
            return 1;
        }
        if (rect_contains(&room_left_card_rect, x, y)) {
            *out = room_left_card_rect;
            return 1;
        }
        if (def->has_ac && rect_contains(&room_right_card_rect, x, y)) {
            *out = room_right_card_rect;
            return 1;
        }
        return 0;
    }

    if (a->page == PAGE_AC) {
        if (rect_contains(&back_hit_rect, x, y)) {
            *out = back_button_rect;
            return 1;
        }
        if (rect_contains(&ac_power_rect, x, y)) {
            *out = ac_power_rect;
            return 1;
        }
        for (i = 0; i < 3; i++) {
            if (rect_contains(&ac_mode_rects[i], x, y)) {
                *out = ac_mode_rects[i];
                return 1;
            }
            if (rect_contains(&ac_fan_rects[i], x, y)) {
                *out = ac_fan_rects[i];
                return 1;
            }
        }
        if (rect_contains(&ac_minus_rect, x, y)) {
            *out = ac_minus_rect;
            return 1;
        }
        if (rect_contains(&ac_plus_rect, x, y)) {
            *out = ac_plus_rect;
            return 1;
        }
        return 0;
    }

    if (a->page == PAGE_CURTAIN) {
        if (rect_contains(&back_hit_rect, x, y)) {
            *out = back_button_rect;
            return 1;
        }
        if (rect_contains_pad(&curtain_slider_hit, x, y, 8)) {
            *out = curtain_slider_hit;
            *is_slider = 1;
            return 1;
        }
        for (i = 0; i < 3; i++) {
            if (rect_contains(&curtain_preset_rects[i], x, y)) {
                *out = curtain_preset_rects[i];
                return 1;
            }
        }
    }
    return 0;
}

/* Pointer events: press feedback and live slider drag; the actual tap is
 * handled on release so swipe/tap classification stays unchanged. */
/* 触摸事件状态机：统一处理 DOWN、MOVE、UP，驱动按钮、滑条和门铃交互。 */
static int handle_touch_event(App *a, const TouchEvent *ev)
{
    if (ev->type == TOUCH_EVENT_NONE) return 0;

    if (ev->type == TOUCH_EVENT_DOWN) {
        Rect hit;
        int is_slider = 0;

        /* 门铃显示期间，任意按下只用于关闭门铃，并吞掉随后的抬手。 */
        if (a->bell_active) {
            a->bell_active = 0;
            hw_beep_stop();
            a->ignore_touch_until_up = 1;
            a->press_active = 0;
            a->press_on_slider = 0;
            a->needs_render = 1;
            return 1;
        }
        a->ignore_touch_until_up = 0;
        /* 记录按下命中的控件，以便抬手时只对同一控件执行点击动作。 */
        if (find_press_rect(a, ev->x, ev->y, &hit, &is_slider)) {
            a->press_active = 1;
            a->press_rect = hit;
            a->press_on_slider = is_slider;
            /* 滑条在按下时即开始拖动，后续 MOVE 事件只更新窗帘。 */
            if (is_slider) {
                a->slider_dragging = 1;
                a->needs_render = 1;
            }
        } else {
            a->press_active = 0;
            a->press_on_slider = 0;
        }
        if (is_slider) {
            curtain_drag_to_x(a, ev->x);
        }
        a->needs_render = 1;
        return 1;
    }

    /* 仅当按住滑条时才处理移动，其余 MOVE 不改变界面状态。 */
    if (ev->type == TOUCH_EVENT_MOVE) {
        if (a->slider_dragging) {
            curtain_drag_to_x(a, ev->x);
            a->needs_render = 1;
            return 1;
        }
        return 0;
    }

    if (ev->type == TOUCH_EVENT_UP) {
        /* 若本次按压被用于关闭门铃，抬手时只清理标志，不再触发下层按钮。 */
        if (a->ignore_touch_until_up) {
            a->ignore_touch_until_up = 0;
            a->press_active = 0;
            a->press_on_slider = 0;
            a->needs_render = 1;
            return 1;
        }
        /* 拖动结束：清除按压状态，并提交最终百分比与提示。 */
        if (a->slider_dragging) {
            RoomState *st = &a->rooms[a->active_room];

            a->slider_dragging = 0;
            a->press_active = 0;
            a->press_on_slider = 0;
            curtain_set_percent(a, st->curtain_closed);
            return 1;
        }
        /* 普通点击在抬手时生效，避免按下后移出仍误触发。 */
        a->press_active = 0;
        a->press_on_slider = 0;
        a->needs_render = 1;
        handle_gesture(a, &ev->gesture);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 主机调试: 输出当前状态 (方便自动测试)                                */
/* ------------------------------------------------------------------ */

#ifdef SH_HOST_TEST
/* 主机测试模式下将当前页面、房间、空调、窗帘和门铃状态输出为单行 JSON。 */
static void host_log_state(const App *a)
{
    int i;

    printf("STATE {\"page\":%d,\"room\":%d,\"bell\":%d,\"rooms\":[",
           (int)a->page, a->active_room, a->bell_active);
    for (i = 0; i < ROOM_COUNT; i++) {
        const RoomState *st = &a->rooms[i];
        printf("%s{\"light\":%d,\"ac\":%d,\"mode\":%d,\"temp\":%d,"
               "\"fan\":%d,\"exhaust\":%d,\"curtain\":%d}",
               i == 0 ? "" : ",", st->light_on, st->ac_on, st->ac_mode,
               st->ac_temp, st->ac_fan, st->exhaust_on,
               st->curtain_closed);
    }
    printf("],\"toast\":\"%s\"}\n", a->toast);
    fflush(stdout);
}
#endif

/* ------------------------------------------------------------------ */
/* 主循环                                                              */
/* ------------------------------------------------------------------ */

/* Ctrl+C 时让主循环走正常清理流程，避免蜂鸣器持续通电。 */
static volatile sig_atomic_t running = 1;

/* SIGINT/SIGTERM 信号处理函数，只设置退出标志，由主循环安全清理资源。 */
static void request_exit(int sig)
{
    (void)sig;
    running = 0;
}

/* 程序入口：初始化业务状态与显示、触摸、硬件资源，进入 poll 事件循环并在退出时统一释放资源。 */
int main(void)
{
    App app;
    Screen screen;
    Touch touch;
    const char *touch_dev;
    const char *anim_env;
    int last_seconds = -1;

    setvbuf(stdout, NULL, _IONBF, 0);

    /* SH_ANIM=0 可关闭入场动画，便于调试和自动化测试。 */
    anim_env = getenv("SH_ANIM");
    if (anim_env != NULL && strcmp(anim_env, "0") == 0) {
        anim_enabled = 0;
    }

    app_init(&app);
    if (screen_open(&screen) < 0) {
        fprintf(stderr, "打开帧缓冲失败\n");
        return 1;
    }

/* 主机测试模式使用 FIFO 注入触摸事件，并可导出 PPM 帧。 */
#ifdef SH_HOST_TEST
    {
        const char *dir = getenv("SH_FRAME_DIR");
        if (dir != NULL && dir[0] != '\0') {
            mkdir(dir, 0755);
        }
        touch_dev = getenv("SH_TOUCH_DEV");
        if (touch_dev == NULL || touch_dev[0] == '\0') {
            touch_dev = "/tmp/smarthome_touch_fifo";
        }
    }
#else
    touch_dev = getenv("SH_TOUCH_DEV");
    if (touch_dev == NULL || touch_dev[0] == '\0') {
        touch_dev = "/dev/input/event0";
    }
#endif

    /* 注册退出信号：仅设置 running=0，由主循环统一清理资源。 */
    signal(SIGINT, request_exit);
    signal(SIGTERM, request_exit);
    hw_init();
    hw_apply_lights(&app);

    if (touch_open(&touch, touch_dev) < 0) {
        fprintf(stderr, "打开触摸设备失败: %s\n", touch_dev);
        screen_close(&screen);
        return 1;
    }
    printf("智能家居控制面板已启动，触摸设备: %s\n", touch_dev);
    start_page_animation(&app);

#ifdef SH_HOST_TEST
    host_log_state(&app);
#endif

    /* 主循环：处理定时事件、触摸输入，并在状态变化后按需重绘。 */
    while (running) {
        ClockText clock;
        uint64_t now = now_ms();
        int timeout;
        int handled = 0;

        /* 每秒只强制重绘一次，用于更新时间；其余重绘由事件或动画触发。 */
        get_clock_text(&clock);
        if (clock.total_seconds != last_seconds) {
            last_seconds = clock.total_seconds;
            app.needs_render = 1;
        }
        /* 门铃遮罩显示满 3 秒后自动关闭，同时停止蜂鸣器。 */
        if (app.bell_active &&
            now >= app.bell_start_ms + (uint64_t)BELL_DURATION_MS) {
            app.bell_active = 0;
            hw_beep_stop();
            app.needs_render = 1;
#ifdef SH_HOST_TEST
            host_log_state(&app);
#endif
        }
        /* Toast 到期后清除文本并请求重绘。 */
        if (app.toast[0] != '\0' && now >= app.toast_until_ms) {
            app.toast[0] = '\0';
            app.toast_until_ms = 0;
            app.needs_render = 1;
#ifdef SH_HOST_TEST
            host_log_state(&app);
#endif
        }
        /* 推进动画时钟、检查蜂鸣器截止时间。 */
        expire_animations(&app, now);
        hw_beep_poll();
        if (app.bell_active) {
            app.needs_render = 1;
        }
        if (animations_running(&app)) {
            app.needs_render = 1;
        }

        /* 只有状态或动画需要时才渲染，避免空转时反复写显存。 */
        if (app.needs_render) {
            render_app(&app, &screen);
            now = now_ms();
            hw_beep_poll();
        }

        /* 计算 poll 的最晚超时：取下一个到期事件与下一次整秒的最早时刻。 */
        timeout = POLL_BASE_MS;
        if (app.bell_active) {
            timeout = BELL_FRAME_MS;
        } else {
            if (animations_running(&app) && timeout > ANIM_FRAME_MS) {
                timeout = ANIM_FRAME_MS;
            }
            /* Toast 到期前需要再次进入循环，以按时清除提示。 */
            if (app.toast[0] != '\0' && app.toast_until_ms > now) {
                uint64_t remain = app.toast_until_ms - now;
                if (remain < (uint64_t)timeout) timeout = (int)remain;
            }
            {
                /* 距离下一次整秒的毫秒数。 */
                uint64_t ms = now % 1000u;
                int to_next_sec = (int)(1000u - ms);
                if (to_next_sec < timeout) timeout = to_next_sec;
            }
        }
        {
            /* 蜂鸣器有独立的截止时间，即使早于门铃遮罩也必须及时停止。 */
            uint64_t beep_at = hw_beep_wait_ms();
            if (beep_at != 0u) {
                uint64_t remain = beep_at > now ? beep_at - now : 1u;
                if (remain < (uint64_t)timeout) timeout = (int)remain;
            }
        }
        if (timeout < 1) timeout = 1;

        /* 等待触摸设备可读或等待超时；EINTR 时重新进入主循环。 */
        {
            struct pollfd pfd;
            int pr;
            int input_error = 0;

            pfd.fd = touch.fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            pr = poll(&pfd, 1, timeout);
            if (pr < 0) {
                if (errno == EINTR) continue;
                perror("poll");
                break;
            }
            if (pr == 0) continue;
            /* 触摸设备发生错误或失效时退出循环，统一执行清理。 */
            if (pfd.revents & (POLLERR | POLLNVAL)) {
                fprintf(stderr, "触摸设备错误\n");
                break;
            }
            if (pfd.revents & (POLLIN | POLLHUP)) {
                /* 一次唤醒后尽可能取完已排队的输入事件。 */
                for (;;) {
                    TouchEvent te;
                    int ret = touch_poll_event(&touch, &te);

                    if (ret < 0) {
                        input_error = 1;
                        break;
                    }
                    if (ret == 0) break;
                    if (handle_touch_event(&app, &te)) {
                        handled = 1;
                    }
                }
            }
            if (input_error) {
#ifdef SH_HOST_TEST
                /* 主机测试输入文件读到 EOF：先渲染并记录最终状态，再退出。 */
                if (app.needs_render) {
                    render_app(&app, &screen);
                }
                host_log_state(&app);
#endif
                break;
            }
        }

        /* 主机测试模式下，每处理一轮输入就输出一次状态快照。 */
        if (handled) {
#ifdef SH_HOST_TEST
            host_log_state(&app);
#endif
        }
    }

    /* 退出时停止蜂鸣器，关闭触摸设备和帧缓冲，避免资源残留。 */
    hw_beep_stop();
    touch_close(&touch);
    screen_close(&screen);
    return 0;
}
