/*
 * test helper: pretend the regular test input file is an evdev node whose
 * ABS_X/ABS_Y ranges are 0..N. Only used to validate touch.c auto calibration:
 *
 *   gcc -shared -fPIC -O2 -o /tmp/fake_abs_range.so tools/fake_abs_range.c -ldl
 *   LD_PRELOAD=/tmp/fake_abs_range.so \
 *   SH_FAKE_ABS_XMAX=4095 SH_FAKE_ABS_YMAX=4095 \
 *   python3 tools/smoke_test.py ./smarthome_host --raw-w 4096 --raw-h 4096
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/ioctl.h>

static int env_int(const char *name, int fallback)
{
    const char *value = getenv(name);
    return (value != NULL && value[0] != '\0') ? atoi(value) : fallback;
}

static int fill_abs(struct input_absinfo *info, const char *max_env)
{
    int minimum = env_int("SH_FAKE_ABS_MIN", 0);
    int maximum = env_int(max_env, 4095);

    if (info == NULL) {
        return -1;
    }
    info->value = (minimum + maximum) / 2;
    info->minimum = minimum;
    info->maximum = maximum;
    info->fuzz = 0;
    info->flat = 0;
    info->resolution = 0;
    return 0;
}

int ioctl(int fd, unsigned long request, ...)
{
    static int (*real_ioctl)(int, unsigned long, ...) = NULL;
    va_list ap;
    void *arg;

    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);

    if (request == EVIOCGABS(ABS_X)) {
        return fill_abs((struct input_absinfo *)arg, "SH_FAKE_ABS_XMAX");
    }
    if (request == EVIOCGABS(ABS_Y)) {
        return fill_abs((struct input_absinfo *)arg, "SH_FAKE_ABS_YMAX");
    }
    if (real_ioctl == NULL) {
        real_ioctl = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    }
    if (real_ioctl == NULL) {
        return -1;
    }
    return real_ioctl(fd, request, arg);
}
