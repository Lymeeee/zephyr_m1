# Devlog — `zephyr_m1` 开发日志与架构决策记录

> 记录本项目从零开始调研三大开源基准仓库、设计 ESP32-S3-N16R8 双核硬实时 Zephyr RTOS 架构，并按阶段交付可编译代码的完整工程过程。

---

## 1. 调研与协议基准核对

在写第一行代码前，先完整拉取并通读了三个核心参考仓库，确保每一个字节协议和 DSP 参数都不是拍脑袋写的：

1. **合成器引擎基准：`Michi71/PicoVintageSynthCollection` (`instruments/PicoFaceM1`)**
   - 核对了 `doc/ENGINE.md` 与 `src/m1_engine/m1_engine.cpp`（861 行）、`m1_fx.cpp`（955 行）。
   - 确认其核心 DSP 仅依赖 `<math.h>`、`<new>`、`<string.h>`，**完全剥离了 RP2350 硬件层**，且音频渲染循环内零 `double`、零 `pow()`/`sin()` 调用，全部为单精度 `float` + 定点相移 + 预计算查表，天然契合 ESP32-S3 Xtensa LX7 的单精度 FPU。
   - 确认许可证为 `GPL-3.0-or-later`，因此 `zephyr_m1` 沿用 GPL-3.0 协议并保留原作者 SPDX 声明。

2. **ROM 结构基准：`mwedmark/fm1-m1` (`docs/M1_ROM.md`)**
   - 确认 Korg M1 的 8 颗 512KB PCM EPROM（IC36–IC43）按 `(IC40, IC36)`、`(IC41, IC37)`、`(IC42, IC38)`、`(IC43, IC39)` 配对合并为 2M 个 16-bit LE 采样点（共 4MB）：`sample = (hi << 8) | (lo & 0xF0)`。
   - 基于该规范编写了独立的 Python 打包脚本 `tools/pack_m1_rom.py`，让用户在本地将自有 M1 ROM 打包为 `m1_wave_rom.bin` 后单次烧录至 `0x400000` 分区，开源仓库中不包含任何受版权保护的 Korg 采样数据。

3. **MiniLab 3 控制协议基准：`Janiczek/04a87c2534b9d1435a1d8159c742d260`**
   - 核对了 Arturia MiniLab 3 逆向 SysEx 协议的精确字节流：
     - DAW 模式握手：`F0 00 20 6B 7F 42 02 02 40 6A 21 F7`
     - 按钮/打击垫 RGB（ID `0x00..0x0B`，RGB `0x00..0x7F`）：`F0 00 20 6B 7F 42 02 02 16 <ID> <RR> <GG> <BB> F7`
     - OLED 双行文本与旋钮/推子/滚动条控件：`F0 00 20 6B 7F 42 04 02 60 1F <CC> <AH> <VV> ... 01 <S1> 00 02 <S2> 00 F7`

---

## 2. 关键硬件与 RTOS 架构设计

### 2.1 双核 SMP 隔离与零爆音铁律
- **`prj.conf` 核心配置**：
  - `CONFIG_SMP=y` + `CONFIG_MP_MAX_NUM_CPUS=2` + `CONFIG_SCHED_CPU_MASK=y`（注意：Zephyr 下使用 `k_thread_cpu_pin()` 必须显式打开 `CONFIG_SCHED_CPU_MASK=y`）。
  - `CONFIG_FPU=y` + `CONFIG_FPU_SHARING=y`，并为 Core 1 音频线程设置 `K_FP_REGS`，避免上下文切换破坏 Xtensa FPU 寄存器。
  - `CONFIG_ESP_SPIRAM=y` + `CONFIG_SPIRAM_MODE_OCT=y` + `CONFIG_SHARED_MULTI_HEAP=y`，适配 ESP32-S3-N16R8 的 8MB 八线 PSRAM。
  - 关闭 `CONFIG_WIFI=n`、`CONFIG_BT=n` 降低电源轨抖动与射频底噪。
- **Core 1（音频渲染线程，`K_PRIO_PREEMPT(0)`）**：
  - 使用 `K_MEM_SLAB_DEFINE_STATIC` 在内部 SRAM 静态分配 4 块 DMA 缓冲（每块 128 帧立体声 16-bit = 512 字节）。
  - 启动前先预填 2 块静音缓冲再 `I2S_TRIGGER_START`，彻底消除开机爆音。
  - 主循环完全由阻塞式 `i2s_buf_write()` 驱动节拍，严禁任何 `k_msleep()`。
  - MFX 双路效果器所需的 128KB Delay Line（`int16_t s_fx_delay_ram[65536]`）固定放在内部高速 SRAM，避免 PSRAM Cache Miss 导致音频抖动。
- **Core 0（USB Host MIDI + MiniLab 3 UI 线程）**：
  - 通过 `LockFreeSpscRingBuf<SynthEvent, 256>`（`alignas(64)` 避免双核伪共享，C++17 acquire/release 原子序）将音符、弯音、踏板和参数微调无锁推入 Core 1。
  - OLED 屏幕刷新采用 `dirty` 脏标记 + `40ms` 节流阀，防止快速拧旋钮时 Bulk OUT 拥堵。

### 2.2 16MB Flash 分区与开机自举（含无 ROM 兜底）
- 在 `boards/esp32s3_devkitc_procpu.overlay` 中将 `flash0` 设为 16MB，并在 `0x400000` 划出 4MB 只读分区 `m1_wave_rom`；I2S0 映射到 GPIO 5 (BCK) / GPIO 6 (WS) / GPIO 7 (SD)，避开八线 PSRAM（GPIO 33–37）和原生 USB OTG（GPIO 19–20）。
- 开机时 `M1RomLoader::load()` 通过 `shared_multi_heap_aligned_alloc(SMH_REG_ATTR_EXTERNAL, 32, 4MB)` 申请 PSRAM，再通过 `flash_area_read()` 分块读入。
- **工程兜底设计**：如果检测到 `m1_wave_rom` 分区为空（未烧录 Korg 原厂 ROM 的全 `0xFF` 状态），自动在 PSRAM 中合成 8 组 DWGS 风格谐波波形（Piano/Choir/Strings/Brass/Bell/Organ/Saw/Sine）并生成数学匹配的 VDF/EG/Pitch/FX 查找表与 100 个可用 Program，确保用户拿到代码刷机后**不用先找 ROM 也能立刻出声验证整套 M1 合成与效果链路**。

---

## 3. 分阶段交付记录（Git Commit 轨迹）

为了让硬件调试循序渐进，我们在 `Kconfig` 中加入了 `CONFIG_ZEPHYR_M1_STAGE`（1/2/3），并按阶段独立提交：

1. **Stage 1 (`feat(stage1)`)**：搭建 `prj.conf`、`boards/esp32s3_devkitc_procpu.overlay`、`CMakeLists.txt`、`Kconfig` 及 `src/main.cpp`，实现 Core 1 通过 I2S DMA + 1024 点 SRAM 正弦 LUT 输出标准 440Hz 测试音至 PCM5102A。
2. **Stage 2 (`feat(stage2)`)**：加入 `lockfree_ringbuf.hpp`、`usb_midi_host.hpp/cpp`、`minilab3_ui.hpp/cpp`，打通 Core 0 USB Host MIDI 与 MiniLab 3 DAW 握手/OLED/RGB 打击垫控制，并用无锁队列驱动 Core 1 16 复音正弦合成器发声。
3. **Stage 3 (`feat(stage3)`)**：完整移植 `PicoFaceM1` 的 `m1_synth.hpp/cpp` 与 `m1_effects.hpp/cpp`，接入 `m1_rom_loader.hpp/cpp`（4MB Flash -> Octal PSRAM 加载 + Korg M1 7-bit SysEx 音色解析）与 `tools/pack_m1_rom.py`，将 MiniLab 3 性能层（8 无限旋钮 + 4 ADSR 推子）与深层编辑层（Shift + Pad 1~7）直连至 143 字节实时 Program 编辑缓冲。
4. **文档与开源**：补充 `devlog.md`、`docs/TUTORIAL.md`、`README.md`，并通过 `gh` CLI 开源至 GitHub `Lymeeee/zephyr_m1`。
