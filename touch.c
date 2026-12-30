/* touch.c — 触摸输入模块：evdev 事件解析、坐标量程映射、点击与滑动识别；所有读取均为非阻塞。 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "touch.h"

/* 将原始触摸坐标线性映射到目标屏幕范围，并限制在有效索引内。 */
static int scale_coord(int value, int raw_min, int raw_max, int screen_max)
{
    long scaled;

    /* 非法量程不能作除数，直接返回 0 避免除零。 */
    if (raw_max <= raw_min) {
        return 0;
    }
    if (value <= raw_min) {
        return 0;
    }
    if (value >= raw_max) {
        return screen_max - 1;
    }
    scaled = ((long)value - (long)raw_min) * (long)screen_max /
             ((long)raw_max - (long)raw_min);
    if (scaled < 0) {
        return 0;
    }
    if (scaled > screen_max - 1) {
        return screen_max - 1;
    }
    return (int)scaled;
}

#if TOUCH_AUTO_RANGE
/* 检查 EVIOCGABS 返回的量程差是否落在合理范围内。 */
static int abs_range_valid(const struct input_absinfo *info)
{
    /* 有效原始量程必须大于 32 且不超过 65535，异常范围回退到默认值。 */
    long range = (long)info->maximum - (long)info->minimum;

    /* Reject missing or unreasonable ranges: use the compile-time fallback. */
    return range >= 32 && range <= 65535;
}

/* 用 EVIOCGABS 查询 X/Y 轴的最小值和最大值，失败时保留编译期回退量程。 */
static void query_abs_range(int fd, int code, int fallback_width,
                            int *raw_min, int *raw_max)
{
    struct input_absinfo info;

    *raw_min = 0;
    *raw_max = fallback_width > 1 ? fallback_width - 1 : 1;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, EVIOCGABS(code), &info) == 0 && abs_range_valid(&info)) {
        *raw_min = info.minimum;
        *raw_max = info.maximum;
    }
}
#endif

/* 根据按下到抬起的位移区分点击、左/右/上/下滑动或无效动作。 */
TouchGestureKind touch_classify_gesture(int start_x, int start_y,
                                        int end_x, int end_y)
{
    int dx = end_x - start_x;
    int dy = end_y - start_y;
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;

    if (adx < TOUCH_TAP_SLOP && ady < TOUCH_TAP_SLOP) {
        return TOUCH_GESTURE_TAP;
    }
    if (adx < TOUCH_SWIPE_MIN && ady < TOUCH_SWIPE_MIN) {
        return TOUCH_GESTURE_NONE;
    }
    if (adx >= ady) {
        return dx < 0 ? TOUCH_GESTURE_LEFT : TOUCH_GESTURE_RIGHT;
    }
    return dy < 0 ? TOUCH_GESTURE_UP : TOUCH_GESTURE_DOWN;
}

/* 打开触摸设备，查询量程、初始化坐标，并将文件描述符设为非阻塞。 */
int touch_open(Touch *touch, const char *dev_path)
{
    if (touch == NULL) {
        return -1;
    }
    memset(touch, 0, sizeof(*touch));
    touch->fd = -1;

    if (dev_path == NULL) {
        fprintf(stderr, "TOUCH: device path is NULL\n");
        return -1;
    }

    touch->fd = open(dev_path, O_RDONLY);
    if (touch->fd < 0) {
        fprintf(stderr, "TOUCH: open %s failed: %s\n", dev_path,
                strerror(errno));
        return -1;
    }

#if TOUCH_AUTO_RANGE
    query_abs_range(touch->fd, ABS_X, TOUCH_RAW_W,
                    &touch->raw_min_x, &touch->raw_max_x);
    query_abs_range(touch->fd, ABS_Y, TOUCH_RAW_H,
                    &touch->raw_min_y, &touch->raw_max_y);
#else
    touch->raw_min_x = 0;
    touch->raw_max_x = TOUCH_RAW_W > 1 ? TOUCH_RAW_W - 1 : 1;
    touch->raw_min_y = 0;
    touch->raw_max_y = TOUCH_RAW_H > 1 ? TOUCH_RAW_H - 1 : 1;
#endif
    /* Keep the center as a sane default until the first ABS event. */
    touch->raw_x = (touch->raw_min_x + touch->raw_max_x) / 2;
    touch->raw_y = (touch->raw_min_y + touch->raw_max_y) / 2;
    touch->start_raw_x = touch->raw_x;
    touch->start_raw_y = touch->raw_y;
    touch->last_x = scale_coord(touch->raw_x, touch->raw_min_x,
                                touch->raw_max_x, TOUCH_SCREEN_W);
    touch->last_y = scale_coord(touch->raw_y, touch->raw_min_y,
                                touch->raw_max_y, TOUCH_SCREEN_H);

    /* The main loop polls the fd; never block inside the read loop. */
    {
        int flags = fcntl(touch->fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(touch->fd, F_SETFL, flags | O_NONBLOCK);
        }
    }
    return 0;
}

/* 用按下位置初始化一次 DOWN 事件，记录本次手势起点。 */
static void fill_press_event(const Touch *touch, TouchEvent *event,
                             TouchEventType type)
{
    event->type = type;
    event->start_x = scale_coord(touch->start_raw_x, touch->raw_min_x,
                                 touch->raw_max_x, TOUCH_SCREEN_W);
    event->start_y = scale_coord(touch->start_raw_y, touch->raw_min_y,
                                 touch->raw_max_y, TOUCH_SCREEN_H);
    event->x = scale_coord(touch->raw_x, touch->raw_min_x,
                           touch->raw_max_x, TOUCH_SCREEN_W);
    event->y = scale_coord(touch->raw_y, touch->raw_min_y,
                           touch->raw_max_y, TOUCH_SCREEN_H);
    memset(&event->gesture, 0, sizeof(event->gesture));
}

/* 根据一次按压的起止坐标生成抬手事件并复位按压状态。 */
static int finish_release(Touch *touch, TouchEvent *event)
{
    TouchGesture result;
    int sx = touch->start_ready ? touch->start_raw_x : touch->raw_x;
    int sy = touch->start_ready ? touch->start_raw_y : touch->raw_y;

    touch->pressed = 0;
    touch->start_ready = 0;
    touch->down_sent = 0;
    touch->release_pending = 0;
    result.start_x = scale_coord(sx, touch->raw_min_x, touch->raw_max_x,
                                 TOUCH_SCREEN_W);
    result.start_y = scale_coord(sy, touch->raw_min_y, touch->raw_max_y,
                                 TOUCH_SCREEN_H);
    result.end_x = scale_coord(touch->raw_x, touch->raw_min_x,
                               touch->raw_max_x, TOUCH_SCREEN_W);
    result.end_y = scale_coord(touch->raw_y, touch->raw_min_y,
                               touch->raw_max_y, TOUCH_SCREEN_H);
    result.dx = result.end_x - result.start_x;
    result.dy = result.end_y - result.start_y;
    result.kind = touch_classify_gesture(result.start_x, result.start_y,
                                         result.end_x, result.end_y);

    touch->x = result.end_x;
    touch->y = result.end_y;
    event->type = TOUCH_EVENT_UP;
    event->x = result.end_x;
    event->y = result.end_y;
    event->start_x = result.start_x;
    event->start_y = result.start_y;
    event->gesture = result;
    return 1;
}

/* 非阻塞解析 evdev 的坐标、按压与同步事件，输出归一化的 DOWN/MOVE/UP。 */
int touch_poll_event(Touch *touch, TouchEvent *event)
{
    struct input_event ev;
    TouchEvent local;
    TouchEvent *out = event != NULL ? event : &local;

    if (touch == NULL || touch->fd < 0) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->type = TOUCH_EVENT_NONE;

    /* 循环读取输入事件，直到事件队列被读空（EAGAIN）或设备出错。 */
    for (;;) {
        ssize_t n = read(touch->fd, &ev, sizeof(ev));

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            fprintf(stderr, "TOUCH: read failed: %s\n", strerror(errno));
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        if (n != (ssize_t)sizeof(ev)) {
            continue;
        }

        /* 记录当前 ABS 坐标；按下后的首个坐标同时作为手势起点。 */
        if (ev.type == EV_ABS) {
            if (ev.code == ABS_X) {
                touch->raw_x = ev.value;
                if (touch->pressed && !touch->start_ready) {
                    touch->start_raw_x = ev.value;
                }
            } else if (ev.code == ABS_Y) {
                touch->raw_y = ev.value;
                if (touch->pressed && !touch->start_ready) {
                    touch->start_raw_y = ev.value;
                }
            }
        /* BTN_TOUCH 表示接触状态；抬起时延迟到下一个 SYN_REPORT 再上报 UP。 */
        } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
            if (ev.value > 0) {
                if (!touch->pressed) {
                    touch->pressed = 1;
                    touch->start_ready = 0;
                    touch->down_sent = 0;
                    touch->release_pending = 0;
                    touch->start_raw_x = touch->raw_x;
                    touch->start_raw_y = touch->raw_y;
                }
            } else if (touch->pressed) {
                touch->release_pending = 1;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            /* 优先处理待上报的抬手事件，并确保每个按压只上报一次 UP。 */
            if (touch->pressed && touch->release_pending) {
                return finish_release(touch, out);
            }
            /* 首次看到按下状态时只上报 DOWN，后续坐标变化才生成 MOVE。 */
            if (touch->pressed && !touch->start_ready) {
                touch->start_ready = 1;
                touch->down_sent = 1;
                fill_press_event(touch, out, TOUCH_EVENT_DOWN);
                touch->x = out->x;
                touch->y = out->y;
                touch->last_x = out->x;
                touch->last_y = out->y;
                return 1;
            }
            /* 仅在坐标确实变化时上报 MOVE，合并无位移的重复采样。 */
            if (touch->pressed && touch->down_sent) {
                TouchEvent probe;
                fill_press_event(touch, &probe, TOUCH_EVENT_MOVE);
                if (probe.x != touch->last_x || probe.y != touch->last_y) {
                    touch->last_x = probe.x;
                    touch->last_y = probe.y;
                    touch->x = probe.x;
                    touch->y = probe.y;
                    *out = probe;
                    return 1;
                }
            }
        }
    }
}

/* 阻塞等待并持续消费事件，直到获得一次完整抬手的识别结果。 */
int touch_wait_gesture(Touch *touch, TouchGesture *gesture)
{
    TouchEvent event;

    if (touch == NULL || touch->fd < 0) {
        return -1;
    }
    for (;;) {
        int ret = touch_poll_event(touch, &event);
        if (ret <= 0) {
            return ret;
        }
        if (event.type == TOUCH_EVENT_UP) {
            if (gesture != NULL) {
                *gesture = event.gesture;
            }
            return 1;
        }
    }
}

/* 兼容旧接口：等待一次抬手并返回是否成功。 */
int touch_wait_click(Touch *touch)
{
    TouchGesture gesture;

    return touch_wait_gesture(touch, &gesture);
}

/* 关闭触摸设备描述符并清除按压与缓存状态。 */
void touch_close(Touch *touch)
{
    if (touch == NULL) {
        return;
    }
    if (touch->fd >= 0) {
        close(touch->fd);
    }
    touch->fd = -1;
    touch->pressed = 0;
    touch->release_pending = 0;
}
