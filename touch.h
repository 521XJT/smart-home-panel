#ifndef TOUCH_H
#define TOUCH_H

/* 中文说明：触摸模块负责解析 evdev 事件、把原始坐标映射到 800×480，并识别点击和滑动。 */
/* GEC6818 touch screen module with tap / swipe recognition.
 *
 * LCD resolution : 800 x 480
 * touch_open() reads the panel's ABS_X / ABS_Y range with EVIOCGABS and
 * scales it to 800 x 480 automatically, so both the black 1024 x 600 panel
 * and the blue 800 x 480 panel work without recompiling.
 * TOUCH_RAW_W / TOUCH_RAW_H are only the fallback when that query fails, or
 * when built with -DTOUCH_AUTO_RANGE=0.
 *
 * Two ways to use the module:
 *   1. touch_poll_event() for live press / move / release feedback:
 *        TouchEvent ev;
 *        while (touch_poll_event(&touch, &ev) == 1) {
 *            if (ev.type == TOUCH_EVENT_DOWN) { ... }
 *            else if (ev.type == TOUCH_EVENT_MOVE) { ... }
 *            else if (ev.type == TOUCH_EVENT_UP && ev.gesture.kind ==
 *                     TOUCH_GESTURE_TAP) { ... }
 *        }
 *   2. touch_wait_gesture() for a simple "gesture after release" loop.
 * Both are non-blocking and keep partial input between calls.
 */

/* 目标屏幕分辨率；原始量程缺省值仅用于查询失败或关闭自动量程时。 */
#define TOUCH_SCREEN_W 800
#define TOUCH_SCREEN_H 480
#ifndef TOUCH_RAW_W
#define TOUCH_RAW_W    1024
#endif
#ifndef TOUCH_RAW_H
#define TOUCH_RAW_H    600
#endif
/* TOUCH_AUTO_RANGE=1 时用 EVIOCGABS 查询实际量程，兼容 1024×600 与 800×480 两种底板。 */
#ifndef TOUCH_AUTO_RANGE
#define TOUCH_AUTO_RANGE 1
#endif

/* 手势阈值（像素）：两轴位移都小于 28 才判为点击；主方向位移不小于 52 才判为滑动。 */
/* A press/release that moves less than TOUCH_TAP_SLOP in both axes is a
 * tap.  A swipe must move at least TOUCH_SWIPE_MIN along its main axis.
 * Releases in between are reported as TOUCH_GESTURE_NONE and ignored. */
#define TOUCH_TAP_SLOP  28
#define TOUCH_SWIPE_MIN 52

/* 触摸输入状态：保存文件描述符、原始坐标、量程和一次按压的中间状态。 */
typedef struct Touch {
    /* 非阻塞的输入设备文件描述符。 */
    int fd;          /* /dev/input/event0 file descriptor (non-blocking) */
    /* BTN_TOUCH 为按下状态时置 1。 */
    int pressed;     /* 1 while BTN_TOUCH is down */
    /* 最近一次上报的原始 ABS_X/ABS_Y 坐标。 */
    int raw_x;       /* raw ABS_X from the controller */
    int raw_y;       /* raw ABS_Y from the controller */
    /* 用于坐标映射的原始量程（由 EVIOCGABS 得到，或使用默认回退值）。 */
    int raw_min_x;   /* raw-ABS range used for scaling (from EVIOCGABS) */
    int raw_max_x;
    int raw_min_y;
    int raw_max_y;
    /* 映射到 LCD 的屏幕坐标，范围分别为 0～799、0～479。 */
    int x;           /* calibrated LCD x of the last event (0..799) */
    int y;           /* calibrated LCD y of the last event (0..479) */
    /* 收到按下的 SYN_REPORT 后置 1，表示起点已经可用。 */
    int start_ready; /* 1 after the press SYN_REPORT was seen */
    /* 记录按下瞬间的原始坐标，跨多次 read 保留。 */
    int start_raw_x; /* raw press position, kept across partial reads */
    int start_raw_y;
    /* 本次按压是否已输出 DOWN，防止重复上报。 */
    int down_sent;   /* DOWN event already emitted for this press */
    /* 上一次报告给调用者的屏幕坐标，用于过滤重复移动。 */
    int last_x;      /* last screen point reported to the caller */
    int last_y;
    /* 已收到 BTN_TOUCH 抬起，等待下一个 SYN_REPORT 完成手势分类。 */
    int release_pending; /* release seen, UP waits for the next SYN_REPORT */
} Touch;

/* 手势分类：无有效手势、点击、左滑、右滑、上滑、下滑。 */
typedef enum TouchGestureKind {
    TOUCH_GESTURE_NONE = 0,
    TOUCH_GESTURE_TAP,
    TOUCH_GESTURE_LEFT,
    TOUCH_GESTURE_RIGHT,
    TOUCH_GESTURE_UP,
    TOUCH_GESTURE_DOWN
} TouchGestureKind;

/* 一次完整按压的起止坐标、位移与分类结果。 */
typedef struct TouchGesture {
    TouchGestureKind kind;
    int start_x;
    int start_y;
    int end_x;
    int end_y;
    int dx;          /* end_x - start_x */
    int dy;          /* end_y - start_y */
} TouchGesture;

/* 应用层可见的事件类型：无事件、按下、移动、抬起。 */
typedef enum TouchEventType {
    TOUCH_EVENT_NONE = 0,
    TOUCH_EVENT_DOWN,
    TOUCH_EVENT_MOVE,
    TOUCH_EVENT_UP
} TouchEventType;

/* 单次触摸事件：包含当前屏幕坐标、按压起点及抬手时的完整手势。 */
typedef struct TouchEvent {
    TouchEventType type;
    int x;           /* current calibrated screen position */
    int y;
    int start_x;     /* calibrated position where the press began */
    int start_y;
    TouchGesture gesture; /* valid for TOUCH_EVENT_UP */
} TouchEvent;

/* 打开触摸设备并查询量程；成功返回 0，失败返回 -1。 */
/* Open the input device. Returns 0 on success, -1 on failure. */
/* 初始化设备，返回 0 表示成功。 */
int touch_open(Touch *touch, const char *dev_path);

/* 根据按下与抬起坐标判断点击或滑动方向。 */
/* Classify a completed press/release from its start and end points. */
TouchGestureKind touch_classify_gesture(int start_x, int start_y,
                                        int end_x, int end_y);

/* 非阻塞读取事件：产生事件返回 1，需继续读取返回 0，设备错误返回 -1。 */
/* Non-blocking live pointer events.  Returns 1 when an event is produced,
 * 0 when more input is needed, or -1 when the device cannot be read. */
int touch_poll_event(Touch *touch, TouchEvent *event);

/* 非阻塞等待一次完整手势：取得手势返回 1，否则返回 0；设备错误返回 -1。 */
/* Non-blocking gesture read: consume available events until a release is
 * classified.  Returns 1 when a gesture is produced (fills gesture if
 * non-NULL and stores the release point in touch->x / touch->y), 0 when more
 * events are needed, or -1 when the device cannot be read. */
int touch_wait_gesture(Touch *touch, TouchGesture *gesture);

/* 兼容接口：等待一次抬起并在成功时返回 1。 */
/* Compatibility helper: waits for one release and stores its position in
 * touch->x / touch->y.  Returns 1 on success, -1 on failure. */
int touch_wait_click(Touch *touch);

/* 关闭文件描述符并重置按压状态。 */
/* Close the input device and reset the structure. */
void touch_close(Touch *touch);

#endif /* TOUCH_H */
