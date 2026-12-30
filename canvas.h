#ifndef CANVAS_H
#define CANVAS_H

#include <stdint.h>

#include "ui_fonts.h"

/* 逻辑画布宽高，与 GEC6818 的 800×480 输出分辨率一致。 */
#define CV_W 800
#define CV_H 480

/* 绘制在 800×480 的离屏 RGB 画布上完成，随后一次性复制到帧缓冲，避免撕裂和闪烁。 */
/* Drawing is done on an off-screen 800x480 RGB canvas and copied to the
 * framebuffer in one go, which keeps the UI free of flicker. */

/* 视图状态：每帧开始时必须调用 cv_reset_view() 复位。 */
/* Per-frame view state.  Reset it at the start of every frame. */
/* 复位平移、裁剪与透明度。 */
void cv_reset_view(void);
/* 设置所有绘制原语共享的整像素平移。 */
/* Integer pixel translation applied to all drawing primitives. */
/* 设置平移量 (dx, dy)。 */
void cv_set_translate(int dx, int dy);
/* 设置屏幕坐标中的裁剪矩形 (x, y, w, h)；宽或高非正时清空裁剪区。 */
/* Clip rectangle in screen coordinates (x/y/w/h).  A non-positive w or h
 * makes the clip empty until it is reset. */
void cv_set_clip(int x, int y, int w, int h);
/* 设置叠加到每个像素的全局透明度。 */
/* Global alpha multiplier (0..255) applied on top of every primitive. */
void cv_set_alpha(int alpha);

/* 保存或恢复完整视图状态，供数字滚动等需要临时裁剪的动画使用。 */
/* Save/restore the complete view state (translate, clip, alpha).  Useful
 * for temporarily clipping a rolling number inside an animated page. */
typedef struct CvViewState {
    int tx;
    int ty;
    int x0;
    int y0;
    int x1;
    int y1;
    int alpha;
} CvViewState;

/* 保存当前视图状态。 */
void cv_save_view(CvViewState *state);
/* 恢复之前保存的视图状态。 */
void cv_restore_view(const CvViewState *state);

/* 用指定颜色清空画布。 */
void cv_clear(uint32_t color);
/* 填充普通矩形（坐标为浮点，alpha 为 0～255）。 */
void cv_fill_rect(float x, float y, float w, float h,
                  uint32_t color, int alpha);
/* 填充抗锯齿圆角矩形。 */
void cv_fill_round_rect(float x, float y, float w, float h, float r,
                        uint32_t color, int alpha);
/* 填充带纵向渐变的圆角矩形。 */
void cv_fill_round_rect_gradient(float x, float y, float w, float h,
                                 float r, uint32_t top, uint32_t bottom,
                                 int alpha);
/* 绘制圆角矩形轮廓。 */
void cv_round_rect_outline(float x, float y, float w, float h, float r,
                           float thickness, uint32_t color, int alpha);
/* 绘制实心圆。 */
void cv_fill_circle(float cx, float cy, float r,
                    uint32_t color, int alpha);
/* 绘制圆形轮廓。 */
void cv_circle_outline(float cx, float cy, float r, float thickness,
                       uint32_t color, int alpha);
/* 绘制指定粗细的线段。 */
void cv_line(float x0, float y0, float x1, float y1, float thickness,
             uint32_t color, int alpha);
/* 按起止角度绘制圆弧。 */
void cv_arc(float cx, float cy, float r, float a0_deg, float a1_deg,
            float thickness, uint32_t color, int alpha);
/* 绘制纵向渐变矩形。 */
void cv_vertical_gradient(float x, float y, float w, float h,
                          uint32_t top, uint32_t bottom, int alpha);

/* 返回字体高度。 */
int cv_font_height(const UiFont *font);
/* 计算字符串在指定字体下的像素宽度。 */
int cv_text_width(const UiFont *font, const char *utf8);
/* 以字符串左上角为锚点绘制 UTF-8 文本。 */
/* x/y are the top-left corner of the font box. */
void cv_text(const UiFont *font, int x, int y, const char *utf8,
             uint32_t color, int alpha);
/* 以 right_x 为右边界绘制文本。 */
void cv_text_right(const UiFont *font, int right_x, int y, const char *utf8,
                   uint32_t color, int alpha);
/* 以 center_x 为水平中心绘制文本。 */
void cv_text_center(const UiFont *font, int center_x, int y,
                    const char *utf8, uint32_t color, int alpha);

/* 返回只读像素缓冲区，供帧缓冲输出使用。 */
const uint32_t *cv_pixels(void);

#endif /* CANVAS_H */
