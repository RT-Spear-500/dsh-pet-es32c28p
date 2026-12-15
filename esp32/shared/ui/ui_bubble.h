/**
 * @file ui_bubble.h
 * @brief 顶部对话气泡（内部模块，只被 ui_app.c 使用）。
 */

#ifndef DSH_PET_SHARED_UI_BUBBLE_H
#define DSH_PET_SHARED_UI_BUBBLE_H

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 创建气泡（含小尾巴与左侧头像点）。parent 是根屏幕。 */
void ui_bubble_create(lv_obj_t *parent);

/**
 * 分页停留时长策略：per_char_ms>0 时按"本页字符数*per_char_ms"算，fixed_ms 作为上下限兜底。
 *
 * 默认 10000 ms/页 + 500 ms/字；入参会被钳制到安全区间（fixed 1500..60000，
 * per_char 0..2000），fixed_ms==0 视为"未配置"回到默认 10000，并且每页至少停 1500 ms。
 * 改动从**下一场台词**的下一页开始生效，不会打断已经打出来的当前页。
 */
void ui_bubble_set_page_timing(uint32_t fixed_ms, uint32_t per_char_ms);

/**
 * 设置台词并启动打字机效果（UTF-8 安全，不会截断多字节字符）。
 * 传 NULL 或空串等价于清空。
 *
 * 自动排版（气泡高度 46px 是版面契约，不随文字变化）：
 *   - 能单行放下：body(16px) 单行；
 *   - 两行 small(14px) 放得下：自动换行成两行；
 *   - 还放不下：分页，每页两行 + 自动翻页，并显示底部进度条。
 */
void ui_bubble_set_text(const char *utf8);

/** 清空台词并停止打字机/翻页。 */
void ui_bubble_clear(void);

/** 台词是否还在推进（打字机或分页翻页中；全部展示完为 false，测试/演示用）。 */
bool ui_bubble_is_typing(void);

/** 气泡框当前是否可见（有台词时 true）。状态栏据此在气泡位置与舞台右上角之间切换。 */
bool ui_bubble_visible(void);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_SHARED_UI_BUBBLE_H */
