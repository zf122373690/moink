/*
 * dm_schedule.h —— 联网显示模式的调度：
 * 渲染缓冲、提交显示、AP 配网界面、按配置模式唤醒显示。
 */
#ifndef HANINK_DM_SCHEDULE_H
#define HANINK_DM_SCHEDULE_H

#include <stdbool.h>
#include <stdint.h>

/* 唤醒/启动时调用：按配置模式显示内容（见 dm_schedule.c 说明）。
   user_wake = true 表示按键唤醒或页面主动保存（总是立即渲染）；
   false = 定时自动唤醒（按 dm_refresh 节流，未到间隔则跳过以省电省屏）。 */
void dm_schedule_show(bool user_wake);

/* 显示 AP 配网界面（整屏：配网引导图 + 热点名 + 连接提示）。 */
void dm_show_setup_screen(void);

/* 供 device_modes.cpp：渲染缓冲（行自上而下 2bpp）与提交显示。 */
uint8_t *dm_frame_ram2bpp(void);
void dm_render_commit(const uint8_t *buf, int w, int h);

#endif /* HANINK_DM_SCHEDULE_H */
