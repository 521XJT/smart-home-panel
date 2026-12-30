/* canvas.c — 800×480 离屏软件画布，实现带抗锯齿的矩形、圆角、圆、线段、圆弧和 UTF-8 文本绘制。 */
/* canvas.c - small software renderer for the 800x480 smart-home panel.
 *
 * All colours are 0xRRGGBB.  Shapes are anti-aliased with per-pixel
 * coverage.  The canvas is converted to the board's framebuffer format by
 * smarthome.c. */
#include "canvas.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

/* 离屏 RGB 画布（800×480）：一帧的全部图形先画在这里，再整体输出到帧缓冲。 */
static uint32_t canvas[CV_W * CV_H];

/* 视图状态：平移量、裁剪框与全局透明度，由 cv_save_view/cv_restore_view 保存恢复。 */
static int view_tx = 0;
static int view_ty = 0;
static int clip_x0 = 0;
static int clip_y0 = 0;
static int clip_x1 = CV_W;
static int clip_y1 = CV_H;
static int view_alpha = 255;

/* 将平移量、裁剪框和全局透明度恢复到默认值。 */
/* 每帧开始时复位视图，防止上一帧的裁剪、平移或透明度残留。 */
void cv_reset_view(void)
{
    view_tx = 0;
    view_ty = 0;
    clip_x0 = 0;
    clip_y0 = 0;
    clip_x1 = CV_W;
    clip_y1 = CV_H;
    view_alpha = 255;
}

/* 设置整像素平移量，使绘制函数可以用相对坐标作画。 */
void cv_set_translate(int dx, int dy)
{
    view_tx = dx;
    view_ty = dy;
}

/* 设置并规范化裁剪矩形，将范围限制在 800×480 画布内。 */
void cv_set_clip(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        clip_x0 = 0;
        clip_y0 = 0;
        clip_x1 = 0;
        clip_y1 = 0;
        return;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > CV_W) w = CV_W - x;
    if (y + h > CV_H) h = CV_H - y;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    clip_x0 = x;
    clip_y0 = y;
    clip_x1 = x + w;
    clip_y1 = y + h;
}

/* 设置视图级透明度（0～255），对内嵌页面和淡入效果生效。 */
void cv_set_alpha(int alpha)
{
    if (alpha < 0) alpha = 0;
    if (alpha > 255) alpha = 255;
    view_alpha = alpha;
}

/* 保存当前视图状态，供渐入渐出或嵌套绘制恢复现场。 */
void cv_save_view(CvViewState *state)
{
    if (state == NULL) return;
    state->tx = view_tx;
    state->ty = view_ty;
    state->x0 = clip_x0;
    state->y0 = clip_y0;
    state->x1 = clip_x1;
    state->y1 = clip_y1;
    state->alpha = view_alpha;
}

/* 恢复最近一次保存的视图状态。 */
void cv_restore_view(const CvViewState *state)
{
    if (state == NULL) return;
    view_tx = state->tx;
    view_ty = state->ty;
    clip_x0 = state->x0;
    clip_y0 = state->y0;
    clip_x1 = state->x1;
    clip_y1 = state->y1;
    view_alpha = state->alpha;
}

/* 计算像素局部透明度与视图透明度的乘积。 */
static int eff_alpha(int alpha)
{
    if (alpha <= 0 || view_alpha <= 0) return 0;
    if (alpha > 255) alpha = 255;
    if (view_alpha >= 255) return alpha;
    return (alpha * view_alpha + 127) / 255;
}

/* 按整数权重将前景色与背景色混合，避免依赖浮点运算。 */
static uint32_t alpha_blend(uint32_t dst, uint32_t src, int alpha)
{
    int a;
    int dr, dg, db;
    int sr, sg, sb;

    if (alpha <= 0) return dst;
    if (alpha >= 255) return src;
    a = alpha;
    dr = (int)((dst >> 16) & 0xFFu);
    dg = (int)((dst >> 8) & 0xFFu);
    db = (int)(dst & 0xFFu);
    sr = (int)((src >> 16) & 0xFFu);
    sg = (int)((src >> 8) & 0xFFu);
    sb = (int)(src & 0xFFu);
    return ((uint32_t)((dr * (255 - a) + sr * a + 127) / 255) << 16) |
           ((uint32_t)((dg * (255 - a) + sg * a + 127) / 255) << 8) |
           (uint32_t)((db * (255 - a) + sb * a + 127) / 255);
}

/* 裁剪到视图和裁剪框后，向离屏画布写入或混合一个像素。 */
static void put_px(int x, int y, uint32_t src, int alpha)
{
    uint32_t *p;

    if (x < clip_x0 || x >= clip_x1 || y < clip_y0 || y >= clip_y1 ||
        alpha <= 0) {
        return;
    }
    p = &canvas[y * CV_W + x];
    *p = alpha_blend(*p, src, alpha);
}

/* 判断坐标是否落在当前裁剪区域内。 */
static int clip_manual(int *x0, int *y0, int *x1, int *y1)
{
    if (*x0 < clip_x0) *x0 = clip_x0;
    if (*y0 < clip_y0) *y0 = clip_y0;
    if (*x1 > clip_x1) *x1 = clip_x1;
    if (*y1 > clip_y1) *y1 = clip_y1;
    return *x0 < *x1 && *y0 < *y1;
}

/* 按比例在两个 RGB 颜色之间做线性插值。 */
static uint32_t mix_color(uint32_t a, uint32_t b, float t)
{
    int ar = (int)((a >> 16) & 0xFFu);
    int ag = (int)((a >> 8) & 0xFFu);
    int ab = (int)(a & 0xFFu);
    int br = (int)((b >> 16) & 0xFFu);
    int bg = (int)((b >> 8) & 0xFFu);
    int bb = (int)(b & 0xFFu);
    int r = ar + (int)((br - ar) * t + (br >= ar ? 0.5f : -0.5f));
    int g = ag + (int)((bg - ag) * t + (bg >= ag ? 0.5f : -0.5f));
    int bl = ab + (int)((bb - ab) * t + (bb >= ab ? 0.5f : -0.5f));

    if (r < 0) r = 0;
    if (r > 255) r = 255;
    if (g < 0) g = 0;
    if (g > 255) g = 255;
    if (bl < 0) bl = 0;
    if (bl > 255) bl = 255;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

/* 用指定颜色清空整个离屏画布。 */
void cv_clear(uint32_t color)
{
    size_t i;

    for (i = 0; i < (size_t)CV_W * CV_H; i++) {
        canvas[i] = color;
    }
}

/* 把可能含负宽高的矩形规范化为坐标有序的裁剪框。 */
static int clip_box(float x, float y, float w, float h,
                    int *x0, int *y0, int *x1, int *y1)
{
    float fx0 = x;
    float fy0 = y;
    float fx1 = x + w;
    float fy1 = y + h;

    if (fx0 > fx1) {
        float t = fx0; fx0 = fx1; fx1 = t;
    }
    if (fy0 > fy1) {
        float t = fy0; fy0 = fy1; fy1 = t;
    }
    *x0 = (int)floorf(fx0);
    *y0 = (int)floorf(fy0);
    *x1 = (int)ceilf(fx1);
    *y1 = (int)ceilf(fy1);
    return clip_manual(x0, y0, x1, y1);
}

/* 填充轴对齐矩形；完全不透明时按整行写入。 */
void cv_fill_rect(float x, float y, float w, float h,
                  uint32_t color, int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    int a;

    x += (float)view_tx;
    y += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || w <= 0 || h <= 0) return;
    if (!clip_box(x, y, w, h, &x0, &y0, &x1, &y1)) return;

    if (a == 255) {
        for (yy = y0; yy < y1; yy++) {
            uint32_t *row = &canvas[yy * CV_W];
            for (xx = x0; xx < x1; xx++) row[xx] = color;
        }
    } else {
        for (yy = y0; yy < y1; yy++) {
            uint32_t *row = &canvas[yy * CV_W];
            for (xx = x0; xx < x1; xx++) {
                row[xx] = alpha_blend(row[xx], color, a);
            }
        }
    }
}

/* 计算圆角矩形的有符号距离场，为抗锯齿和轮廓提供依据。 */
static float sd_round_rect(float px, float py, float x, float y,
                           float w, float h, float r)
{
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float qx = fabsf(px - cx) - (w * 0.5f - r);
    float qy = fabsf(py - cy) - (h * 0.5f - r);
    float ax = qx > 0.0f ? qx : 0.0f;
    float ay = qy > 0.0f ? qy : 0.0f;
    float m = qx > qy ? qx : qy;

    if (m > 0.0f) m = 0.0f;
    return sqrtf(ax * ax + ay * ay) + m - r;
}

/* 绘制圆角矩形并同时应用纵向颜色渐变。 */
void cv_fill_round_rect_gradient(float x, float y, float w, float h,
                                 float r, uint32_t top, uint32_t bottom,
                                 int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    int a;

    x += (float)view_tx;
    y += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || w <= 0 || h <= 0) return;
    if (r < 0.0f) r = 0.0f;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;

    x0 = (int)floorf(x) - 2;
    y0 = (int)floorf(y) - 2;
    x1 = (int)ceilf(x + w) + 2;
    y1 = (int)ceilf(y + h) + 2;
    if (!clip_manual(&x0, &y0, &x1, &y1)) return;

    for (yy = y0; yy < y1; yy++) {
        float py = (float)yy + 0.5f;
        for (xx = x0; xx < x1; xx++) {
            float px = (float)xx + 0.5f;
            float d = sd_round_rect(px, py, x, y, w, h, r);
            float cov = 0.5f - d;
            float t;
            int aa;
            uint32_t c;

            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            t = (py - y) / h;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            aa = (int)(cov * (float)a + 0.5f);
            c = mix_color(top, bottom, t);
            canvas[yy * CV_W + xx] =
                alpha_blend(canvas[yy * CV_W + xx], c, aa);
        }
    }
}

/* 绘制带抗锯齿边缘的圆角矩形，内部走快速填充路径。 */
void cv_fill_round_rect(float x, float y, float w, float h, float r,
                        uint32_t color, int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    int a;
    int core_x0, core_x1, core_y0, core_y1;

    x += (float)view_tx;
    y += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || w <= 0 || h <= 0) return;
    if (r <= 0.5f) {
        cv_fill_rect(x, y, w, h, color, a);
        return;
    }
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;

    x0 = (int)floorf(x) - 2;
    y0 = (int)floorf(y) - 2;
    x1 = (int)ceilf(x + w) + 2;
    y1 = (int)ceilf(y + h) + 2;
    if (!clip_manual(&x0, &y0, &x1, &y1)) return;

    core_x0 = (int)ceilf(x + r);
    core_x1 = (int)floorf(x + w - r);
    core_y0 = (int)ceilf(y + r);
    core_y1 = (int)floorf(y + h - r);

    for (yy = y0; yy < y1; yy++) {
        float py = (float)yy + 0.5f;
        uint32_t *row = &canvas[yy * CV_W];
        int core_row = yy >= core_y0 && yy < core_y1;

        for (xx = x0; xx < x1; xx++) {
            if (core_row && xx >= core_x0 && xx < core_x1) {
                row[xx] = (a == 255) ? color : alpha_blend(row[xx], color, a);
                continue;
            }
            {
                float d = sd_round_rect((float)xx + 0.5f, py, x, y, w, h, r);
                float cov = 0.5f - d;
                if (cov > 0.0f) {
                    int aa = (int)(cov * (float)a + 0.5f);
                    row[xx] = alpha_blend(row[xx], color, aa);
                }
            }
        }
    }
}

/* 按到圆角矩形边界的距离绘制均匀描边。 */
void cv_round_rect_outline(float x, float y, float w, float h, float r,
                           float thickness, uint32_t color, int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    float half = thickness * 0.5f;
    int a;

    x += (float)view_tx;
    y += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || w <= 0 || h <= 0 || thickness <= 0.0f) return;
    if (r < 0.0f) r = 0.0f;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;

    x0 = (int)floorf(x) - 2;
    y0 = (int)floorf(y) - 2;
    x1 = (int)ceilf(x + w) + 2;
    y1 = (int)ceilf(y + h) + 2;
    if (!clip_manual(&x0, &y0, &x1, &y1)) return;

    for (yy = y0; yy < y1; yy++) {
        for (xx = x0; xx < x1; xx++) {
            float d = fabsf(sd_round_rect((float)xx + 0.5f,
                                          (float)yy + 0.5f, x, y, w, h, r));
            float cov = 0.5f + half - d;
            int aa;

            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            aa = (int)(cov * (float)a + 0.5f);
            if (aa > 0) {
                uint32_t *p = &canvas[yy * CV_W + xx];
                *p = alpha_blend(*p, color, aa);
            }
        }
    }
}

/* 用圆的有符号距离绘制抗锯齿实心圆。 */
void cv_fill_circle(float cx, float cy, float r, uint32_t color, int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    int a;

    cx += (float)view_tx;
    cy += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || r <= 0.0f) return;
    x0 = (int)floorf(cx - r) - 1;
    y0 = (int)floorf(cy - r) - 1;
    x1 = (int)ceilf(cx + r) + 1;
    y1 = (int)ceilf(cy + r) + 1;
    if (!clip_manual(&x0, &y0, &x1, &y1)) return;

    for (yy = y0; yy < y1; yy++) {
        float dy = (float)yy + 0.5f - cy;
        float dy2 = dy * dy;
        float inner = r - 1.0f;
        uint32_t *row = &canvas[yy * CV_W];
        for (xx = x0; xx < x1; xx++) {
            float dx = (float)xx + 0.5f - cx;
            float dx2 = dx * dx;
            float cov;

            if (inner > 0.0f && dx2 + dy2 <= inner * inner) {
                row[xx] = (a == 255) ? color : alpha_blend(row[xx], color, a);
                continue;
            }
            cov = r + 0.5f - sqrtf(dx2 + dy2);
            if (cov > 0.0f) {
                int aa;
                if (cov > 1.0f) cov = 1.0f;
                aa = (int)(cov * (float)a + 0.5f);
                row[xx] = alpha_blend(row[xx], color, aa);
            }
        }
    }
}

/* 绘制圆形轮廓，用于按钮和图标。 */
void cv_circle_outline(float cx, float cy, float r, float thickness,
                       uint32_t color, int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    float half = thickness * 0.5f;
    int a;

    cx += (float)view_tx;
    cy += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || r <= 0.0f || thickness <= 0.0f) return;
    x0 = (int)floorf(cx - r - half) - 1;
    y0 = (int)floorf(cy - r - half) - 1;
    x1 = (int)ceilf(cx + r + half) + 1;
    y1 = (int)ceilf(cy + r + half) + 1;
    if (!clip_manual(&x0, &y0, &x1, &y1)) return;

    for (yy = y0; yy < y1; yy++) {
        float dy = (float)yy + 0.5f - cy;
        for (xx = x0; xx < x1; xx++) {
            float dx = (float)xx + 0.5f - cx;
            float d = fabsf(sqrtf(dx * dx + dy * dy) - r);
            float cov = 0.5f + half - d;
            int aa;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            aa = (int)(cov * (float)a + 0.5f);
            if (aa > 0) {
                uint32_t *p = &canvas[yy * CV_W + xx];
                *p = alpha_blend(*p, color, aa);
            }
        }
    }
}

/* 用步进方式绘制线段，用于图标与连接线。 */
void cv_line(float x0, float y0, float x1, float y1, float thickness,
             uint32_t color, int alpha)
{
    float vx, vy, len2, half, pad;
    int bx0, by0, bx1, by1;
    int xx, yy;
    int a;

    x0 += (float)view_tx;
    y0 += (float)view_ty;
    x1 += (float)view_tx;
    y1 += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || thickness <= 0.0f) return;
    vx = x1 - x0;
    vy = y1 - y0;
    len2 = vx * vx + vy * vy;
    half = thickness * 0.5f;
    pad = half + 1.5f;
    bx0 = (int)floorf(fminf(x0, x1) - pad);
    by0 = (int)floorf(fminf(y0, y1) - pad);
    bx1 = (int)ceilf(fmaxf(x0, x1) + pad);
    by1 = (int)ceilf(fmaxf(y0, y1) + pad);
    if (!clip_manual(&bx0, &by0, &bx1, &by1)) return;

    for (yy = by0; yy < by1; yy++) {
        for (xx = bx0; xx < bx1; xx++) {
            float px = (float)xx + 0.5f;
            float py = (float)yy + 0.5f;
            float t = 0.0f;
            float dx, dy, d, cov;

            if (len2 > 0.0001f) {
                t = ((px - x0) * vx + (py - y0) * vy) / len2;
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
            }
            dx = px - (x0 + vx * t);
            dy = py - (y0 + vy * t);
            d = sqrtf(dx * dx + dy * dy);
            cov = 0.5f + half - d;
            if (cov > 0.0f) {
                int aa;
                if (cov > 1.0f) cov = 1.0f;
                aa = (int)(cov * (float)a + 0.5f);
                put_px(xx, yy, color, aa);
            }
        }
    }
}

/* 按角度范围绘制圆弧，用于门铃进度环等图形。 */
void cv_arc(float cx, float cy, float r, float a0_deg, float a1_deg,
            float thickness, uint32_t color, int alpha)
{
    const float pi = 3.14159265358979f;
    float a0 = a0_deg * pi / 180.0f;
    float a1 = a1_deg * pi / 180.0f;
    int steps = (int)(fabsf(a1_deg - a0_deg) / 6.0f) + 1;
    int i;

    if (steps < 2) steps = 2;
    if (steps > 120) steps = 120;
    for (i = 0; i < steps; i++) {
        float t0 = (float)i / (float)steps;
        float t1 = (float)(i + 1) / (float)steps;
        float x0 = cx + cosf(a0 + (a1 - a0) * t0) * r;
        float y0 = cy + sinf(a0 + (a1 - a0) * t0) * r;
        float x1 = cx + cosf(a0 + (a1 - a0) * t1) * r;
        float y1 = cy + sinf(a0 + (a1 - a0) * t1) * r;

        cv_line(x0, y0, x1, y1, thickness, color, alpha);
    }
}

/* 生成矩形的纵向渐变背景。 */
void cv_vertical_gradient(float x, float y, float w, float h,
                          uint32_t top, uint32_t bottom, int alpha)
{
    int x0, y0, x1, y1;
    int xx, yy;
    int a;

    x += (float)view_tx;
    y += (float)view_ty;
    a = eff_alpha(alpha);
    if (a <= 0 || w <= 0 || h <= 0) return;
    if (!clip_box(x, y, w, h, &x0, &y0, &x1, &y1)) return;

    for (yy = y0; yy < y1; yy++) {
        float t = ((float)yy + 0.5f - y) / h;
        uint32_t c;
        uint32_t *row = &canvas[yy * CV_W];

        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        c = mix_color(top, bottom, t);
        if (a == 255) {
            for (xx = x0; xx < x1; xx++) row[xx] = c;
        } else {
            for (xx = x0; xx < x1; xx++) {
                row[xx] = alpha_blend(row[xx], c, a);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* UTF-8 text using the generated glyph atlas.                         */
/* ------------------------------------------------------------------ */

/* 从 UTF-8 字符串中解析下一个 Unicode 码点并推进指针。 */
static unsigned int next_codepoint(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    unsigned int c = *p++;

    if (c < 0x80u) {
        *pp = p;
        return c;
    }
    if ((c & 0xE0u) == 0xC0u && p[0] != 0) {
        c = ((c & 0x1Fu) << 6) | (p[0] & 0x3Fu);
        *pp = p + 1;
        return c;
    }
    if ((c & 0xF0u) == 0xE0u && p[0] != 0 && p[1] != 0) {
        c = ((c & 0x0Fu) << 12) | ((unsigned int)(p[0] & 0x3Fu) << 6) |
            (p[1] & 0x3Fu);
        *pp = p + 2;
        return c;
    }
    if ((c & 0xF8u) == 0xF0u && p[0] != 0 && p[1] != 0 && p[2] != 0) {
        c = ((c & 0x07u) << 18) | ((unsigned int)(p[0] & 0x3Fu) << 12) |
            ((unsigned int)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
        *pp = p + 3;
        return c;
    }
    *pp = p;
    return '?';
}

/* 在字库的码点索引中二分查找字形。 */
static const UiGlyph *find_glyph(const UiFont *font, unsigned int cp)
{
    int lo = 0;
    int hi = font->count - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        unsigned int c = font->glyphs[mid].cp;
        if (c == cp) return &font->glyphs[mid];
        if (c < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

/* 返回字体的行高。 */
int cv_font_height(const UiFont *font)
{
    return font->height;
}

/* 计算 UTF-8 字符串在指定字体下的像素宽度，供对齐与布局使用。 */
int cv_text_width(const UiFont *font, const char *utf8)
{
    const unsigned char *p = (const unsigned char *)utf8;
    int width = 0;

    while (*p != 0) {
        unsigned int cp = next_codepoint(&p);
        const UiGlyph *g = find_glyph(font, cp);
        if (g == NULL) {
            width += font->height / 2;
        } else {
            width += g->advance;
        }
    }
    return width;
}

/* 按字形位图逐像素混合绘制文本，支持裁剪、平移和透明度。 */
void cv_text(const UiFont *font, int x, int y, const char *utf8,
             uint32_t color, int alpha)
{
    const unsigned char *p = (const unsigned char *)utf8;
    int pen;
    int a = eff_alpha(alpha);

    if (a <= 0) return;
    x += view_tx;
    y += view_ty;
    pen = x;

    while (*p != 0) {
        unsigned int cp = next_codepoint(&p);
        const UiGlyph *g = find_glyph(font, cp);
        int row, col;

        if (g == NULL) {
            pen += font->height / 2;
            continue;
        }
        for (row = 0; row < font->height; row++) {
            int yy = y + row;
            const unsigned char *line;
            if (yy < clip_y0 || yy >= clip_y1) continue;
            line = font->bitmap + g->offset + (size_t)row * g->width;
            for (col = 0; col < g->width; col++) {
                unsigned int ga = line[col];
                int xx = pen + col;
                if (ga == 0 || xx < clip_x0 || xx >= clip_x1) continue;
                {
                    int aa = (int)(ga * (unsigned int)a / 255u);
                    if (aa > 0) {
                        uint32_t *dst = &canvas[yy * CV_W + xx];
                        *dst = alpha_blend(*dst, color, aa);
                    }
                }
            }
        }
        pen += g->advance;
    }
}

/* 以右边界为基准绘制文本。 */
void cv_text_right(const UiFont *font, int right_x, int y, const char *utf8,
                   uint32_t color, int alpha)
{
    cv_text(font, right_x - cv_text_width(font, utf8), y, utf8, color,
            alpha);
}

/* 以中心横坐标为基准绘制文本。 */
void cv_text_center(const UiFont *font, int center_x, int y,
                    const char *utf8, uint32_t color, int alpha)
{
    cv_text(font, center_x - cv_text_width(font, utf8) / 2, y, utf8, color,
            alpha);
}

/* 返回离屏画布的只读像素指针，供帧缓冲输出层读取。 */
const uint32_t *cv_pixels(void)
{
    return canvas;
}
