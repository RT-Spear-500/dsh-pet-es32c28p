# 硬件事实基线：2.8" IPS ESP32-S3 模块（ES3C28P / ES3N28P V1.0）

> 本文件是**施工依据**，不是宣传册。每一条都标注来源，来源只有三种：
> **[原理图]** = `2.8inch_ESP32-S3显示模块硬件原理图.pdf`；
> **[IO表]** = `ESP32-S3芯片IO资源分配表.xlsx`；
> **[demo]** = `1-示例程序_Demo/ESP-IDF/2.8inch_ESP32-S3_LVGL` 的 `sdkconfig`/源码。
> 三者冲突时以 **[原理图]** 为准（实测过 demo 的 sdkconfig 有一处是错的，见 §8）。
> 未在本文件写明的引脚，一律视为**不可用**。

---

## 1. 板载主要器件

| 位号 | 器件 | 角色 | 来源 |
|---|---|---|---|
| U1 | **ESP32-S3R8** | 主控，片内 8MB **Octal** PSRAM | [原理图] |
| — | **25VQ128** | 16MB QSPI NOR Flash | [原理图] |
| QD1 | **QD2833** | 18-pin LCD FPC 座（屏体） | [原理图] |
| U5 | — | 电容触摸屏 FPC 座（CTP） | [原理图] |
| U2 | **TP4054** | 单节锂电线性充电，PROG=R12 3.3K → **≈300 mA** | [原理图] |
| JP1 | 2 脚电池座 | `BAT+` / `GND`（**出厂不配电池；本机已装并实测**） | [原理图] |
| U3 | **ME6217C33M5G** | +5V → `VCC3V3` 数字电源 | [原理图] |
| U4 | **ME6217C33M5G** | +5V → `AU_VCC3V3` 音频电源（独立一路） | [原理图] |
| U6 | **SC8002B** | 差分输入 3W 单声道功放 | [原理图] |
| JP3 | 2 脚 | 功放输出 `SP+` / `SP-`（接喇叭） | [原理图] |
| U7 | **ES8311** | 音频 codec，I2C **0x18** | [原理图] |
| MIC1 | **LMA2718B381-OA7** | 模拟 MEMS 麦克风，差分进 ES8311 `MIC1P/MIC1N` | [原理图] |
| LED2 | **XL-5050RGBC-WS2812B** | **1 颗** RGB 灯，单线 GRB，数据脚 GPIO42（已由 `led_strip`/RMT 驱动，见 bring-up §13） | [原理图] |
| P1 | MicroSD 卡槽 | SDIO 4-bit | [原理图] |
| Q3/Q5 | SL2305 | 电平/电源开关 | [原理图] |
| KEY1 / KEY2 | 轻触按键 | `RESET`（低有效，接 CHIP_PU）/ `IO0`（BOOT） | [原理图] |
| USB2 | Type-C | 5V + USB D+/D- 直连主控 | [原理图] |

> 触摸控制器 **FT6336G**（I2C 0x38）：[IO表] 与规格书目录明确，原理图 CTP 座标注 `IIC从设备地址：0x38`。

---

## 2. 电源与启动

- Type-C VBUS → `+5` → U3/U4 两个 ME6217 分别出 `VCC3V3` 与 `AU_VCC3V3`。**没有升压，没有电源管理 IC。**
- 充电：TP4054 从 `+5` 给 `BAT+` 充电（≈300 mA，`CHRG` 开漏**只经 R11 上拉、没接 GPIO**，所以固件拿不到充电状态）。**未装电池时整机靠 USB 5V 供电。**
- 电量检测：`BAT_ADC` = `BAT+` 经 **R14 200K 串 + R15 200K 落地**分压 → **GPIO9**（`R11 100K` 是 CHRG 上拉，不参与分压）。**2026-12-14 上板实测分压比 = 2:1**（ADC 2082 mV ↔ 电池 4164 mV）；无电量计 IC，**未装电池时读数无意义**。
  固件已支持**运行期标定**（设置页「电池分压比」±0.10，对照设置页 ADC mV 与万用表，写 NVS、不用重烧，见 `bring-up.md` §15.3）。
- 复位：`CHIP_PU` 是整板复位，**同时复位 ESP32 与液晶屏**（LCD 的 RESET 直接接 CHIP_PU）。按键 KEY1 就是拉低 CHIP_PU。

---

## 3. 引脚全表

`MCU 视角` 一列才是写代码要用的。**已占用的引脚不要碰**。

| GPIO | 网络名 | MCU 视角 | 方向 | 备注 / 来源 |
|---|---|---|---|---|
| 0 | `IO0` | BOOT 按键 | in | 内部上拉。低电平进下载模式。[IO表] |
| 1 | `AUDIO_EN` | 功放 SC8002B `SHUTDOWN` | out | **低电平 = 功放工作**（高电平关断）。[IO表][原理图] |
| 2 | `IO2` | 扩展排针 P4 | 双向 | 空闲可用。[IO表] |
| 3 | `IO3` | 扩展排针 P4 | 双向 | 空闲可用。[IO表] |
| 4 | `I2S_MCK` | ES8311 `MCLK` | out | 主时钟。[原理图] |
| 5 | `I2S_SCK` | ES8311 `SCLK` | out | 位时钟 BCLK。[原理图] |
| 6 | `I2S_DI` | ES8311 `ASDOUT` | **in** | 录音数据 I2S RX。⚠️ 见 §I2S 数据脚说明 |
| 7 | `I2S_LRC` | ES8311 `LRCK` | out | 帧/左右声道时钟。[原理图] |
| 8 | `I2S_DO` | ES8311 `DSDIN` | **out** | 播放数据 I2S TX。⚠️ 见 §I2S 数据脚说明 |
| 9 | `BAT_ADC` | 电池分压（2:1） | in (ADC1_CH8) | 未装电池时无效。[原理图][IO表] |
| 10 | `LCD_CS` | ILI9341 `CS` | out | 低有效。[IO表] |
| 11 | `LCD_MOSI` | ILI9341 `SDA` | out | SPI 数据。[IO表] |
| 12 | `LCD_SCK` | ILI9341 `SCL` | out | SPI 时钟。[IO表] |
| 13 | `LCD_MISO` | ILI9341 `SDO` | in | 一般不用（只写屏）。[IO表] |
| 14 | `IO14` | 扩展排针 P2 | 双向 | 空闲可用。[IO表] |
| 15 | `IIC_SCL` | CTP `SCL` + ES8311 `SCL` | out | **触摸与 codec 共用同一条 I2C**。[原理图] |
| 16 | `IIC_SDA` | CTP `SDA` + ES8311 `SDA` | 双向 | 同上。[原理图] |
| 17 | `CTP_INT` | FT6336G `INT` | in | 触摸中断，低有效。[IO表] |
| 18 | `CTP_RST` | FT6336G `RST` | out | **仅触摸复位**，与 LCD 复位无关。[原理图] |
| 19 | `USB-` | USB D- | — | 别动。[IO表] |
| 20 | `USB+` | USB D+ | — | 别动。[IO表] |
| 21 | `IO21` | 扩展排针 P4 | 双向 | 空闲可用。[IO表] |
| 26 | `PSRAM_CS` | 片内 Octal PSRAM | — | **禁止使用**。[IO表] |
| 27–32 | `SPIHD/WP/CS0/CLK/Q/D` | Flash + PSRAM DATA0–3 | — | **禁止使用**。[IO表] |
| 33–37 | `SPIIO4–IO7/DQS` | Octal PSRAM DATA4–7 | — | **禁止使用**。[IO表] |
| 38 | `SD_CLK` | MicroSD CLK | out | SDIO。[IO表] |
| 39 | `SD_D0` | MicroSD DATA0 | 双向 | SDIO。[IO表] |
| 40 | `SD_CMD` | MicroSD CMD | 双向 | SDIO。[IO表] |
| 41 | `SD_D1` | MicroSD DATA1 | 双向 | SDIO。[IO表] |
| 42 | `RGB_LED` | WS2812B `DIN` | out | 单颗灯，24-bit **GRB**。[原理图] |
| 43 | `TXD0` | UART0 TX，排针 P3 | out | 调试串口。[IO表] |
| 44 | `RXD0` | UART0 RX，排针 P3 | in | 调试串口。[IO表] |
| 45 | `LCD_BL` | 背光开关（经 Q4 BSS138 → `LEDK`） | out | **高电平点亮**。[原理图][IO表] |
| 46 | `LCD_RS` | ILI9341 `DC`（命令/数据） | out | 高=数据，低=命令。[IO表] |
| 47 | `SD_D3` | MicroSD DATA3 | 双向 | SDIO。[IO表] |
| 48 | `SD_D2` | MicroSD DATA2 | 双向 | SDIO。[IO表] |

**真正空闲、且已引到排针的只有：GPIO2、GPIO3、GPIO14、GPIO21（外加串口 43/44）。** 做扩展时先在这里挑。

---

## 4. LCD 子系统

- 控制器 **ILI9341V**，2.8" IPS，原生 **240×320**；工程按**横屏 320×240** 使用。
- 接口：4-wire SPI（SDA/SDO/SCL/CS + RS(DC)），走 **SPI2_HOST**。
- 背光：4 路 `LEDK1–LEDK4` 并联经 Q4 拉低点亮，`LCD_BL` 高有效（**只能用 GPIO 开关，不支持 PWM 调光** —— 要调光得自己在外加 PWM，或在软件上做闪烁/占空比）。
- 复位：接 `CHIP_PU`，**没有独立复位脚**。
- 时钟：厂商 demo 用 80MHz 的 divider=2 → **40 MHz**，是已验证的上限参考值。[demo]
- 满屏 320×240 RGB565 = **153,600 B**，40MHz 下约 **31 ms** → 必须做局部刷新，不能整屏刷。

## 5. 触摸子系统

- **FT6336G**，I2C 地址 **0x38**，与 ES8311 共用 I2C0（GPIO15/16）。
- 读法（与厂商 demo 的 FT6x36 驱动一致）：从寄存器 `0x02` 起突发读 5 字节 —— `[0]=触摸点数`，`[1]=X高4位/事件标志`，`[2]=X低8位`，`[3]=Y高4位/点数`，`[4]=Y低8位`。
- `CTP_INT`(GPIO17) 低有效，可用中断或 60Hz 轮询；`CTP_RST`(GPIO18) 独立复位。
- 坐标方向/镜像需上板标定（横屏时通常需交换 XY 并翻转其中一轴）。

## 6. 音频子系统

- **ES8311**（I2C 0x18，与触摸同总线）做 ADC+DAC；**SC8002B** 差分功放；**LMA2718B381-OA7** 模拟 MEMS 咪。
- I2S 全双工：MCLK=4 / BCLK=5 / WS=7 / **DOUT=8 / DIN=6**（2026-12-06 按厂商三个示例修正，
  早期版本此处记成 DOUT=6/DIN=8，两者互换了；详见 §I2S 数据脚说明）。
- 播放链：I2S TX → ES8311 DAC → `OUTP/OUTN` → SC8002B `+IN/-IN` → `SP+/SP-` → `JP3` → 喇叭。
- 录音链：MEMS → ES8311 `MIC1P/MIC1N` → ADC → `ASDOUT` → I2S RX。
- **`AUDIO_EN`(GPIO1) 低电平才供电**，初始化后必须先拉低再放音，否则静音且查不出原因。
- 上电顺序建议：先配好 I2S 与 ES8311 → 最后拉低 `AUDIO_EN`（避免功放自激/爆音）。

### I2S 数据脚说明（2026-12-06 修正）

早期本文件把 `DSDIN`（播放）与 `ASDOUT`（录音）记反了。板子随附的 Arduino 示例
`Example_16_music`、`Example_17_echo`、`Example_30_ai_chat` **三个都一致**：

| 信号 | 厂商示例 | 早期文档（错） |
|---|---|---|
| ESP32 I2S `dout`（→ ES8311 DSDIN，播放） | **GPIO8** | GPIO6 |
| ESP32 I2S `din`（← ES8311 ASDOUT，录音） | **GPIO6** | GPIO8 |

固件里 `audio/audio_out.c` 的 `AUDIO_I2S_DOUT_GPIO` 已按厂商示例取 8；
若实测无声，改成 6 再验证（改一行重烧 40 秒）。

## 7. 其它外设

- **WS2812B（1 颗）**：GPIO42 单线，24-bit **GRB** 顺序，用 RMT 驱动（`led_strip` 组件）。注意这是**单颗灯**，不要把桌面版的多灯效逻辑照搬。
- **MicroSD**：SDIO 4-bit（CLK38/D039/CMD40/D141/D2 48/D347），卡槽板载。用途：存烘焙好的动画帧（热集约 36MB，远超内置 8MB 分区）。
- **按键**：KEY1=硬复位，KEY2=BOOT；**没有可编程用户按键**（要用按键得从 GPIO2/3/14/21 自己加）。
- **扩展排针**：P2(IO14)、P3(TX/RX)、P4(IO2/IO3/IO21)。

---

## 8. 已知坑（上板前必读）

1. **厂商 demo 的 `LV_DISP_PIN_RST=18` 是错的。** 原理图上 GPIO18 是 `CTP_RST`（触摸复位），LCD 的 RESET 直接接 `CHIP_PU`。照 demo 抄会让触摸复位跟着 LCD 初始化乱跳。**[demo] 与 [原理图] 冲突，以 [原理图] 为准。**
2. **屏和触摸共用一个 I2C 总线**（GPIO15/16）——ES8311 也在上面。初始化顺序、总线锁、地址冲突都要设计好，别在两个任务里裸抢。
3. **Octal PSRAM 把 GPIO26–37 全占了**，所以"想加个 IO"时可用面极小（只有 2/3/14/21/43/44）。
4. **背光不能 PWM 调光**（只有 MOSFET 开关）。要呼吸灯效果只能靠 WS2812 或屏幕内容。
5. **音频功放使能是低有效**，且 `AUDIO_EN` 高电平时功放关断但 codec 仍工作 —— 排查"没声音"时先量这个脚。
6. **没有电量计**，`BAT_ADC` 是电阻分压（已实测 **2:1**；换板/换电阻仍要复核）；未装电池时读数随机。
7. **未焊喇叭时 `JP3` 悬空**：先确认板载喇叭是否已接（见 `docs/bringup.md` 待办）。
8. **SDIO 与 Octal PSRAM 共用 MSPI 时钟域**，大文件顺序读时注意 PSRAM 带宽被抢，动画解码可能掉帧（这是本项目性能调优的重点之一）。

---

## 9. 本工程对引脚的使用约定

```c
/* 唯一真源：firmware/main/bsp/bsp_pins.h，本表与其保持一致 */
#define BSP_LCD_MOSI      11
#define BSP_LCD_SCLK      12
#define BSP_LCD_MISO      13
#define BSP_LCD_CS        10
#define BSP_LCD_DC        46
#define BSP_LCD_BL        45   // 高有效
/* LCD RST：无，接 CHIP_PU */

#define BSP_I2C_SCL       15
#define BSP_I2C_SDA       16
#define BSP_TP_INT        17
#define BSP_TP_RST        18

#define BSP_I2S_MCK        4
#define BSP_I2S_BCLK       5
#define BSP_I2S_DOUT       8       /* 厂商示例（music/echo/ai_chat）一致：DOUT=8 */
#define BSP_I2S_LRCK       7
#define BSP_I2S_DIN        6       /* 对应 ES8311 ASDOUT（录音时用） */
#define BSP_AUDIO_EN       1   // 低有效

#define BSP_LED_WS2812    42
#define BSP_BAT_ADC        9
```
