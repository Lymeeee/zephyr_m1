# zephyr_m1 — Korg M1 Synthesizer on ESP32-S3-N16R8 (Zephyr RTOS)

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)

基于 **Zephyr RTOS** (`esp32s3_devkitc/esp32s3/procpu`)，在 **ESP32-S3-N16R8** 上实现的双核硬实时 **Korg M1** 复刻合成器音源盒：
- **CPU 1（硬实时音频 DSP）**：16 复音 Korg M1 引擎（双振荡器 8-tap 插值、4 极点非共振 VDF、多段 Pitch/VDF/VDA 包络、双路 33 种算法 MFX 效果器，128KB Delay Line 驻留内部高速 SRAM），通过阻塞式 I2S DMA 输出至 **PCM5102A**。
- **CPU 0（USB Host MIDI & UI 状态机）**：原生 USB Host 直连 **Arturia MiniLab 3**，自动发送 SysEx 切入 DAW 模式，点亮 8 个 RGB 打击垫并在 OLED 上实时绘制两行 ASCII 文本与旋钮/推子进度条（40ms 防刷屏节流），通过无锁 SPSC 环形队列与 CPU 1 通信。
- **4MB 独立 Flash 波形分区 → 8MB 八线 Octal PSRAM**：开机一次加载 4MB 原始 16-bit PCM 波形至 PSRAM，音频渲染循环零 Flash 访问；未烧录原厂 ROM 时自动启用内置 DWGS 谐波波形，开箱即可发声。

📖 **文档导航**：
- 🔊 **[手把手出声教程（接线 / 编译 / 烧录 / 演奏）](docs/TUTORIAL.md)**
- 🛠️ **[开发日志与架构决策 (`devlog.md`)](devlog.md)**

---

## 目录结构

```text
zephyr_m1/
├── CMakeLists.txt
├── Kconfig                             # CONFIG_ZEPHYR_M1_STAGE (1/2/3), 采样率与复音上限
├── prj.conf                            # SMP双核、Octal PSRAM、FPU、USB Host、I2S 配置
├── boards/
│   └── esp32s3_devkitc_procpu.overlay  # 16MB Flash(含4MB m1_wave_rom分区) + I2S0 引脚定义
├── src/
│   ├── main.cpp                        # 系统启动、Flash->PSRAM加载、双核线程创建与调度
│   ├── audio_engine/                   # [CPU 1 专属] 纯 C++17 M1 DSP 核心
│   │   ├── m1_synth.hpp / .cpp         # 16复音调度、双OSC 8-tap插值、4极点VDF、VDA、EG
│   │   ├── m1_effects.hpp / .cpp       # 双路 MFX 效果器 (Delay RAM 驻留内部 SRAM)
│   │   └── m1_rom_loader.hpp / .cpp    # 4MB Flash->PSRAM 加载、SysEx 解析与内置 DWGS 兜底
│   ├── midi_usb/                       # [CPU 0 专属] Zephyr USB Host MIDI & MiniLab 3 UI
│   │   ├── usb_midi_host.hpp / .cpp    # USB-MIDI 4字节包收发与 SysEx 分片打包
│   │   └── minilab3_ui.hpp / .cpp      # DAW握手、40ms节流OLED、Shift+Pad分页状态机、RGB灯
│   └── shared/
│       └── lockfree_ringbuf.hpp        # CPU 0 -> CPU 1 无锁 SPSC 环形事件队列
├── tools/
│   └── pack_m1_rom.py                  # 合并 8×512KB M1 PCM ROM 为 4MB m1_wave_rom.bin
├── docs/
│   └── TUTORIAL.md                     # 完整上手出声教程
└── devlog.md                           # 开发日志
```

---

## 快速编译（Zephyr `west`）

```bash
# Stage 1: 验证 Core 1 I2S DMA -> PCM5102A 440Hz 正弦波
west build -p always -b esp32s3_devkitc/esp32s3/procpu -- -DCONFIG_ZEPHYR_M1_STAGE=1 && west flash

# Stage 2: 验证 Core 0 USB Host MIDI + MiniLab 3 OLED/RGB + 无锁队列发声
west build -p always -b esp32s3_devkitc/esp32s3/procpu -- -DCONFIG_ZEPHYR_M1_STAGE=2 && west flash

# Stage 3 (默认): 完整 Korg M1 引擎 + 双路 MFX + 全功能 MiniLab 3 映射
west build -p always -b esp32s3_devkitc/esp32s3/procpu && west flash
```

详细接线、环境安装与 4MB ROM 烧录步骤请见 [docs/TUTORIAL.md](docs/TUTORIAL.md)。

---

## 致谢与参考基准

- **Korg M1 C++17 合成器与效果器引擎**：移植自 [Michi71/PicoVintageSynthCollection](https://github.com/Michi71/PicoVintageSynthCollection) (`PicoFaceM1`, GPL-3.0-or-later)
- **Korg M1 ROM 结构与 PCM 合并规范**：参考 [mwedmark/fm1-m1](https://github.com/mwedmark/fm1-m1) (`docs/M1_ROM.md`)
- **Arturia MiniLab 3 SysEx 协议**：参考 [Janiczek/04a87c2534b9d1435a1d8159c742d260](https://gist.github.com/Janiczek/04a87c2534b9d1435a1d8159c742d260)

## License

This project is licensed under the **GNU General Public License v3.0 or later** (`GPL-3.0-or-later`). See [LICENSE](LICENSE).
No copyrighted Korg ROM or sample data is included in this repository.
