// 把热点名以白色画在配置屏的黑色胶囊上（1 bpp，1 = 白，MSB 在前）。
// display.cpp 和宿主机检查（tools/make_setup_screen.py 的配套测试）共用，
// 保证生成器预览的画面就是固件实际画的。
#pragma once
#include <stdint.h>
#include <string.h>
#include "setup_screen_data.h"

#if defined(HAVE_SETUP_SCREEN)
static inline void setupDrawName(uint8_t *img, int width, int height, const char *name) {
    const int rowBytes = width / 8;
    int x = SETUP_NAME_X;
    for (const char *s = name; *s; s++) {
        const char *p = strchr(SETUP_CHARS, *s);
        if (!p || !*p) continue;
        const int16_t *g = SETUP_GLYPHS[p - SETUP_CHARS];  // offset, advance, w, h, xoff, yoff
        int nbytes = (g[2] + 7) / 8, top = SETUP_NAME_BASE - g[5] - g[3];
        for (int r = 0; r < g[3]; r++)
            for (int c = 0; c < g[2]; c++)
                if (SETUP_GLYPH_BITS[g[0] + r * nbytes + c / 8] & (0x80 >> (c % 8))) {
                    int px = x + g[4] + c, py = top + r;
                    if (px >= 0 && px < width && py >= 0 && py < height)
                        img[py * rowBytes + px / 8] |= (uint8_t)(0x80 >> (px % 8));  // white
                }
        x += g[1];
    }
}

/* ── 简单文字配网界面：直接往 2bpp 帧缓冲画黑字，不整屏解压位图 ──
   2bpp 色码 {黑,白,黄,红} = {0,1,2,3}，00 位 MSB 在前。ink2bpp: 0=黑 1=白。
   字符集仅 ASCII（字母/数字/'-'/'.'/'_'），缺字跳过。 */

/* 字符串在字形集下的总宽度（缺字按 0 计，用于居中）。 */
static inline int setupTextWidth(const char *s) {
    int w = 0;
    for (const char *p = s; *p; p++) {
        const char *q = strchr(SETUP_CHARS, *p);
        if (q) w += SETUP_GLYPHS[q - SETUP_CHARS][1];
    }
    return w;
}

/* 以 x 为左缘（或 center=true 时居中于 cx）、baseline 为基线画一行字。
   flipY/flipX 用于行自下而上、且驱动写入时再做整行 180° 翻转的 epd 显示序
   缓冲（frame_acquire_sfb）：目标帧 = 逻辑画面的 180° 旋转，故 flipY+flipX
   同时置位（与传图/看板帧契约一致）。 */
static inline void setupDrawText2bpp(uint8_t *fb, int width, int height,
                                     const char *s, int x, int baseline,
                                     bool center, int cx, int ink2bpp,
                                     bool flipY, bool flipX) {
    const int rowBytes = width / 4;
    if (center) x = cx - setupTextWidth(s) / 2;
    for (const char *p = s; *p; p++) {
        const char *q = strchr(SETUP_CHARS, *p);
        if (!q || !*q) continue;
        const int16_t *g = SETUP_GLYPHS[q - SETUP_CHARS];
        int nbytes = (g[2] + 7) / 8, top = baseline - g[5] - g[3];
        for (int r = 0; r < g[3]; r++)
            for (int c = 0; c < g[2]; c++)
                if (SETUP_GLYPH_BITS[g[0] + r * nbytes + c / 8] & (0x80 >> (c % 8))) {
                    int px = x + g[4] + c, py = top + r;
                    if (flipX) px = width - 1 - px;
                    if (flipY) py = height - 1 - py;
                    if (px >= 0 && px < width && py >= 0 && py < height) {
                        int sh = 6 - 2 * (px & 3);
                        fb[py * rowBytes + px / 4] =
                            (uint8_t)((fb[py * rowBytes + px / 4] & ~(3 << sh)) | (ink2bpp << sh));
                    }
                }
        x += g[1];
    }
}
#endif
