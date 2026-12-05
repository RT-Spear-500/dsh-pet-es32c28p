/**
 * @file img_write.h
 * @brief 最小图片写出器（截图模式用）：PNG（RGB888，存储块 deflate，无外部依赖）+ PPM(P6)。
 *
 * 为什么不引 zlib/libpng：模拟器的截图是开发验收工具，不值得为它加一个第三方依赖；
 * PNG 用 deflate 的 stored block（不压缩）就能产出一个所有看图工具都认的合法文件，
 * 320x240 约 230 KB，完全够用。
 */

#ifndef DSH_PET_PC_SIM_IMG_WRITE_H
#define DSH_PET_PC_SIM_IMG_WRITE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 把 RGB565 framebuffer 写成图片。按扩展名选择格式：
 *   - ".png" → 24-bit RGB PNG（无压缩 deflate stored 块）
 *   - ".ppm" → 二进制 P6
 *
 * @param path 输出文件路径（相对路径按进程工作目录解析；建议用 ASCII 路径）
 * @return true 成功
 */
bool img_write_file(const char *path, const uint16_t *framebuffer, int32_t width, int32_t height);

#ifdef __cplusplus
}
#endif

#endif /* DSH_PET_PC_SIM_IMG_WRITE_H */
