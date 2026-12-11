// 离线月历渲染：设备端用内置数据（calendar_data.h）逐日渲染当月日历，
// 与本地黄历共用字体与画布。
#pragma once
#include <stdint.h>

// 墨水颜色。
enum CalInk { CAL_BLACK = 0, CAL_WHITE = 1, CAL_YELLOW = 2, CAL_RED = 3 };

// 要绘制的帧，以及每种墨水对应的屏硬件编码。
//  - bpp 2（0 = 2）：每字节 4 像素，第一个像素在 bit 7..6，行自上而下。
//  - bpp 1：每字节 8 像素，MSB 在前，编码（0 / 1）即比特——黑白屏
//    编码为 {0, 1, 0, 0}（红黄按黑画，与服务端一致）。
//  - 带（band）：buf 只持有帧的 y0 .. y0+rows-1 行（rows 0 = 全部行）；
//    日历整幅绘制但只写这些行，逐行送帧的屏只需一个带缓冲，
//    日历每条带绘制一次。
//  - rot：屏幕摆放方向（server/src/panels.ts 的 Orientation）：0 横屏、
//    1 竖屏（屏逆时针转四分之一圈）、2 横屏倒置、3 另一向竖屏。
//    日历按旋转后的尺寸以竖屏布局绘制，每个像素写到屏上实际显示位置
//    （render/orient.ts）。width / height、y0、rows 始终是屏自身的。
struct CalTarget {
    int width, height;
    uint8_t codes[4];
    uint8_t *buf;  // width * (rows or height) * bpp / 8 bytes
    int y0, rows;
    int bpp;
    int rot;
};

// 法定节假日：1 = 放假（休），2 = 调休上班（班），0 = 普通日，
// -1 = 该年时间表未知。
typedef int (*CalHolidayFn)(int year, int month, int day);

// 内置表（calendar_data.h）的节假日。
int calBundledHoliday(int year, int month, int day);

// 渲染时使用的查询函数；默认 calBundledHoliday。固件会补上后来下载的年份。
void calSetHolidayFn(CalHolidayFn fn);

// 内置农历数据覆盖的首尾年份。
int calFirstYear();
int calLastYear();

// 绘制 year-month 的月历，`day` 为今天。batteryV <= 0：不画电池。
void calendarRender(const CalTarget &t, int year, int month, int day, float batteryV);
