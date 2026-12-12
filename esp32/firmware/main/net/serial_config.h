/**
 * @file serial_config.h
 * @brief USB 串口配网：PC 端 `esp32/scripts/provision.ps1` 通过 UART0 下发配置。
 *
 * 为什么不走热点网页：板子本来就一直插在电脑上（bridge 也跑在 PC 上），
 * 串口这条路**零手填**（脚本自动取本机 bridge IP/token/端口），而且不占 flash
 * （不需要 HTTP 服务器、WiFi AP 也不用到）。网页配网仍保留为编译开关
 * （`-DDSH_WEB_PROVISION=ON`），默认关闭。
 *
 * 协议（一行 JSON + '\n'，UTF-8）：
 * ```
 * {"ssid":"...","pass":"...","host":"10.0.0.2","port":8790,"token":"..."}
 * {"cmd":"status"}     -> PROV:STATUS {"ssid":..,"host":..,"port":..,"tokenLen":..}
 * {"cmd":"ping"}       -> PROV:PONG
 * {"cmd":"sd"}         -> PROV:SD {...}           TF 卡/资源包诊断
 * {"cmd":"sdtest","chunks":64} -> PROV:SDTEST {...} 随机压力读卡上资源包（第 27 批）
 * {"cmd":"sdfail","count":24}  -> PROV:SDFAIL      强制后续 N 次 SD 读失败（第 27 批）
 * {"cmd":"saysim","text":"...","holdMs":3000} -> PROV:SAYSIM  注入网络台词，验证气泡到期/隐藏（第 28 批）
 * {"cmd":"menu","item":N} -> PROV:MENU            模拟点互动菜单第 N 项（0..10，见 pet_menu.h）
 * ```
 * 设备回复（另起一行，PC 直接按前缀解析）：
 * ```
 * PROV:OK             配置已写入 NVS，300 ms 后重启
 * PROV:ERR bad_json   解析失败 / PROV:ERR invalid 字段不全 / PROV:ERR nvs 写 NVS 失败
 * ```
 *
 * 通道：USB Serial/JTAG（ESP32-S3 原生 USB，Windows 的"USB 串行设备"/COM3 这种）
 * 和 UART0（板载 USB-UART 桥）**同时监听**，回复也写两边——插哪个口都能配。
 *
 * 实现要点：
 *   - 任务在**正常模式**也常驻：插着 USB 随时能改配置，不用先进配网模式；
 *   - 收到完整配置就写 NVS 并 `esp_restart()`（WiFi/网络任务从干净状态重建）；
 *   - 日志里**不打印密码/token**，只打长度。
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动串口配网监听（幂等，可在 app_main 里调一次）。
 *
 * 安装 UART0 驱动（如果还没装）并创建低优先级任务读行。UART0 同时还是 IDF
 * 控制台日志口：日志走 ROM 直接写寄存器，与驱动的 TX 可以共存（上板验证过）。
 */
void serial_config_start(void);

#ifdef __cplusplus
}
#endif
