<!-- en-overview-added -->
> **English Overview** · *Full Chinese documentation is preserved below.*

# cardputer-groovebox

8-voice step sequencer synthesizer (5 waveforms, 5 drum voices, 16-step sequencer) for **M5Stack Cardputer**.

- **Hardware / Platform**: M5Stack Cardputer / ADV (ESP32-S3)
- **Author**: [Hebian (`wwhebian-sudo`)](https://github.com/wwhebian-sudo)

---

# Cardputer Groovebox · 口袋里的 8 声部合成器

在 M5Stack Cardputer ADV 上做一个能装进口袋的 groovebox：8 声部复音合成 + 5 种鼓 + 16 步序列器 + 琶音器。开机就能弹，录一段循环，再叠鼓，像玩一台小 Tracker。

![封面](release/cover.jpg)

## 硬件

| 项 | 值 |
|---|---|
| 设备 | M5Stack Cardputer ADV（ESP32-S3，8MB Flash） |
| 键盘 | TCA8418，中断驱动，支持多键同时按（和弦、复音） |
| 音频 | M5Unified Speaker 虚拟声道 0，32kHz 单声道，10ms 分块、三缓冲流式喂入 |
| 屏幕 | 240×135，离屏画布整帧渲染后一次推屏，避免边清边画闪屏 |

## 功能

- **8 声部复音**：正弦 / 锯齿 / 方波 / 三角 / 噪声 五种波形，可选。声部不够时按包络电平抢占，不会突然全静音。
- **鼓机 5 件**：底鼓 KICK、军鼓 SNAR、踩镲 HAT、拍手 CLAP、嗵鼓 TOM，各由一段噪声/正弦包络合成，不占采样。
- **16 步序列器**：音符与鼓各一条 16 步轨道，屏幕上用蓝块（音符）/ 栗色块（鼓）区分，当前步用黄框标出。
- **琶音器**：按住和弦自动上下行分解。
- **可调**：BPM、八度、音量、延音；界面顶栏实时显示 `BPM / OCT / 波形 / V音量` 与 `SEQ / REC / ARP` 状态。
- **电平表**：实时峰值条，超过阈值变红。

## 键位

键位全部集中在三个函数里，想改布局只改这三处：

| 函数 | 作用 |
|---|---|
| `keySemi(x, y)` | 把 (列, 行) 映射到半音序号 —— 钢琴键区 |
| `keyDrum(x, y)` | 顶部一行的 5 个鼓键 |
| `keyCtrl(x, y)` | 功能键：波形、琶音、录音、八度 ±、BPM ±、播放、清除、延音 |

默认布局：键盘最下两行是白键（两个八度），上面两行是黑键；顶部一行 `x=1/4/8/9/10` 依次是底鼓、军鼓、踩镲、拍手、嗵鼓；右上角与右侧是功能键。屏幕底部会画出当前按键的高亮。

## 目录结构

```
CardputerGroovebox.ino              全部代码（单文件，678 行）
release/cardputer-groovebox.factory.bin    出厂全片镜像（含 bootloader + 分区表，0x0 烧）
release/cardputer-groovebox.firmware.bin   应用镜像（0x10000 烧）
release/cover.jpg                   发布用封面
```

## 编译与烧录

Arduino 环境，板型 `M5Stack Cardputer`（`m5stack:esp32:m5stack_cardputer`），Flash 8MB。

```bash
arduino-cli compile --fqbn "m5stack:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB" .
arduino-cli upload  --fqbn "m5stack:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB" -p COM3 .
```

或者直接把 `release/cardputer-groovebox.factory.bin` 用 esptool 从 0x0 烧进去。

## 已知限制

- 序列器只有 16 步、单轨音符 + 单轨鼓，没有歌曲串接（pattern chain）。
- 音色是固定的振荡器 + 包络，没有滤波器与效果器。
- 只在 Cardputer ADV 上验证过；初代 Cardputer 的键盘扫描不同，需要改键盘部分。

## 许可与致谢

- **MIT**，见 `LICENSE`。
- [M5Cardputer](https://github.com/m5stack/M5Cardputer) / [M5Unified](https://github.com/m5stack/M5Unified) / [M5GFX](https://github.com/m5stack/M5GFX)（MIT）：键盘、扬声器、屏幕。
- 所有音色与鼓声都是本工程自己写的振荡器与包络，不含采样素材。
