# 一步步让 `zephyr_m1` 出声音（完整上手教程）

这篇教程带你从接线、装环境、分阶段烧录到弹响第一声 Korg M1，**严格按 Stage 1 → Stage 2 → Stage 3 推进**，每一步都能立刻验证硬件是否正常。

---

## 第一步：硬件准备与接线

### 所需硬件
1. **ESP32-S3-N16R8 开发板**（16MB Flash + 8MB Octal PSRAM，如 ESP32-S3-DevKitC-1 N16R8）
2. **PCM5102A I2S DAC 音频模块**（带 3.5mm 耳机/线路输出口）
3. **Arturia MiniLab 3 MIDI 键盘**
4. **USB OTG 转接线 / Type-C OTG 线**（以及一根给 ESP32-S3 UART 口供电/烧录的 USB 线）

### 1. ESP32-S3 ↔ PCM5102A 接线（关键！一定要看 SCK 和 XSMT）

| PCM5102A 引脚 | 接 ESP32-S3 引脚 | 说明 |
| :--- | :--- | :--- |
| **VIN / VCC** | `3V3`（或 `5V` 视模块稳压） | 推荐使用 3.3V 或带 LDO 的 5V 供电 |
| **GND** | `GND` | 共地 |
| **BCK** | **`GPIO 5`** | I2S 位时钟（Bit Clock） |
| **LCK / WS** | **`GPIO 6`** | I2S 左右声道时钟（Word Select / LRCK） |
| **DIN / SD** | **`GPIO 7`** | I2S 音频数据（Serial Data Out） |
| **SCK** | **`GND`** | **必接 GND！** 让 PCM5102A 自动从 BCK 倍频内部主时钟，不接会完全无声 |
| **XSMT** | **`3V3`**（模块一般默认已上拉） | 软静音引脚，低电平会静音 |
| **FMT / FLT / DEMP** | **`GND`**（模块背面焊盘默认已接） | 标准 I2S 格式 |

> **提示**：GPIO 5 / 6 / 7 避开了 ESP32-S3-N16R8 八线 PSRAM 占用的 GPIO 33–37 以及原生 USB OTG 的 GPIO 19–20。

### 2. ESP32-S3 ↔ Arturia MiniLab 3 接线

- ESP32-S3 DevKitC 通常有两个 USB-C 口：
  - **UART 口（接 CH340/CP2102）**：插电脑，用于烧录固件和看串口日志（同时给开发板供 5V 电）。
  - **USB 口（原生 OTG，连接 GPIO 19 D- / GPIO 20 D+）**：通过 OTG 线直连 **Arturia MiniLab 3**。
- **供电注意**：MiniLab 3 的 OLED 屏幕和 RGB 灯光需要约 250mA 电流。确认开发板原生 USB 口的 `5V VBUS` 有供电输出（部分 DevKitC 需要短接背面 `USB_OTG` 或 `IN-OUT` 5V 跳线帽，或使用带外接 5V 供电的 USB OTG Y 型线）。

---

## 第二步：获取固件（推荐：直接用 GitHub Actions 云端编译，本地免装 Zephyr！）

你**不需要**在本地安装好几个 G 的 Zephyr 编译链！本仓库已配置 GitHub Actions 自动编译 Stage 1 / Stage 2 / Stage 3 三个阶段的 ESP32-S3 固件，本地只需安装 `esptool` 即可刷写：

```bash
# 1. 本地仅需安装烧录工具 esptool
pip3 install --user esptool

# 2. 用 gh CLI 一键下载云端最新编译好的三个阶段 .bin 固件
gh run download --repo Lymeeee/zephyr_m1 -n zephyr_m1-esp32s3-firmware -D ./fw
```

### 方式 A：直接刷写云端编译好的 `.bin`（最省事）

Zephyr ESP32-S3 Simple Boot 生成的是自带引导头的单文件镜像，直接烧录到 **`0x0`** 即可：

```bash
# 阶段 1：听 440Hz 纯正弦波，验证 PCM5102A 接线
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash 0x0 ./fw/stage1/zephyr_m1_stage1.bin

# 阶段 2：验证 MiniLab 3 USB Host MIDI + OLED 屏幕 + RGB 打击垫
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash 0x0 ./fw/stage2/zephyr_m1_stage2.bin

# 阶段 3：完整 Korg M1 16复音合成器 + 双路 MFX 效果器（未刷原厂ROM也能用内置DWGS波形立刻发声！）
esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash 0x0 ./fw/stage3/zephyr_m1_stage3.bin
```

---

### 方式 B：（可选）在本地自行安装 Zephyr RTOS 编译环境

如果你需要修改代码并在本地直接编译，按官方标准步骤安装（约 10 分钟）：

```bash
# 1. 创建 Python 虚拟环境并安装 west
python3 -m venv ~/zephyrproject/.venv
source ~/zephyrproject/.venv/bin/activate
pip install west esptool

# 2. 初始化 Zephyr 工作区并拉取 Espressif HAL
west init ~/zephyrproject
cd ~/zephyrproject
west update
west zephyr-export
west blobs fetch hal_espressif

# 3. 安装 Python 依赖与 Zephyr SDK（含 xtensa-espressif_esp32s3 编译器）
pip install -r ~/zephyrproject/zephyr/scripts/requirements.txt
west sdk install -t xtensa-espressif_esp32s3_zephyr-elf
```

---

## 第三步：分阶段编译、烧录并听声！

每次编译前先激活环境：
```bash
source ~/zephyrproject/.venv/bin/activate
cd /path/to/zephyr_m1
```

### 阶段 1：验证 I2S 硬件通路（听 440Hz 纯正弦波）

这一步不需要插键盘，只验证 ESP32-S3 → PCM5102A → 耳机/音箱是否通畅、无爆音：

```bash
west build -p always -b esp32s3_devkitc/esp32s3/procpu -- -DCONFIG_ZEPHYR_M1_STAGE=1
west flash
```

**成功现象**：
- 插上耳机（音量先调小！），立刻听到干净、连续、无杂音的 **440Hz 标准 A 音**。
- 串口监视器（115200 波特率）打印：
  `Core 1 Audio DSP started: 32000 Hz, 128 frames/block, 440 Hz test tone`

---

### 阶段 2：验证 MiniLab 3 USB Host MIDI 与 OLED/RGB 灯光

插上 Arturia MiniLab 3，编译烧录 Stage 2：

```bash
west build -p always -b esp32s3_devkitc/esp32s3/procpu -- -DCONFIG_ZEPHYR_M1_STAGE=2
west flash
```

**成功现象**：
- MiniLab 3 自动进入 DAW 接管模式，**8 个打击垫亮起彩虹/分区色灯**，OLED 屏幕显示 `KORG M1 ZEPHYR`。
- 弹奏琴键，通过无锁队列触发 Core 1 的 16 复音正弦波发声。

---

### 阶段 3：完整 Korg M1 合成器引擎出声！

直接编译默认配置（默认即为 `CONFIG_ZEPHYR_M1_STAGE=3`）：

```bash
west build -p always -b esp32s3_devkitc/esp32s3/procpu
west flash
```

**即使你还没有原厂 Korg M1 ROM，这一步也能立刻出声！**
- 开机检测到 `m1_wave_rom` 分区为空时，会自动在 PSRAM 中生成 8 组 DWGS 风格谐波波形（Piano / Choir / Strings / Brass / FM Bell / Organ / Saw / Sine）并加载完整 M1 VDF 滤波器、多段包络与双路混响/合唱效果器。
- 弹奏 MiniLab 3 琴键即可听到完整的 16 复音带混响/合唱的合成器音色！

---

## 第四步：（可选）烧录你的 4MB Korg M1 原厂 PCM 波形 ROM

如果你拥有自己的 Korg M1 EPROM 备份（`IC36`–`IC43`，共 8 个 512KB 文件）：

1. 使用内置工具合并为 4MB 16-bit PCM 二进制：
   ```bash
   python3 tools/pack_m1_rom.py /path/to/your_m1_roms/ -o m1_wave_rom.bin
   ```
2. **仅需烧录一次**到 `0x400000` 独立分区（以后每次 `west flash` 更新固件都不会覆盖波形！）：
   ```bash
   esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write_flash 0x400000 m1_wave_rom.bin
   ```
3. 重启 ESP32-S3，串口日志会显示：
   `Loaded 4MB Korg M1 PCM ROM into Octal PSRAM successfully!`

---

## 第五步：MiniLab 3 演奏与调音操作速查

### 默认性能层（Performance Layer）
- **主旋钮（Main Encoder）**：切换 00–99 号 Program 音色
- **旋钮 1–8（无限相对增量，切页不跳值）**：
  1. `VDF Cutoff`（滤波器截止频率）
  2. `VDF EG Int`（滤波器包络深度）
  3. `OSC2 Detune`（双振荡器微调失谐）
  4. `LFO Speed`（颤音/滤波调制速度）
  5. `LFO Depth`（调制深度）
  6. `MFX1 Wet`（主效果器 1 干湿比，默认 Hall 混响）
  7. `MFX2 Wet`（主效果器 2 干湿比，默认 Stereo Chorus 合唱）
  8. `Program`（音色号切换）
- **推子 1–4**：主包络 `Attack` / `Decay` / `Sustain` / `Release`

### 深层编辑层（按住 `Shift` + 按下打击垫 `Pad 1–8`）
| 组合键 | 灯光颜色 | 编辑页 |
| :--- | :--- | :--- |
| `Shift + Pad 1` | 红色 | `OSC 1/2`（波形、模式、音程、失谐、音量） |
| `Shift + Pad 2` | 橙色 | `VDF`（滤波器与包络） |
| `Shift + Pad 3` | 黄色 | `VDA`（放大器与包络） |
| `Shift + Pad 4` | 绿色 | `LFO/MG`（调制发生器） |
| `Shift + Pad 5` | 青色 | `MFX 1`（效果器 1 类型与干湿比） |
| `Shift + Pad 6` | 蓝色 | `MFX 2`（效果器 2 类型与干湿比） |
| `Shift + Pad 7` | 紫色 | `SAVE`（主旋钮选槽位，按压确认保存） |
| `Shift + Pad 8` | 白色 | 返回默认性能层 |

---

## 常见问题排查（不出声怎么办？）

1. **Stage 1 完全没声音**：
   - 检查 PCM5102A 的 **`SCK` 引脚有没有接 GND**（最常见原因！）。
   - 检查 `BCK=GPIO5`、`LCK=GPIO6`、`DIN=GPIO7` 是否接反。
   - 检查 PCM5102A 背面 `H1L/H2L/H3L/H4L` 焊盘是否已按默认短接（特别是 `XSMT` 必须为高电平）。
2. **Stage 2/3 插上 MiniLab 3 没反应、屏幕不亮**：
   - 检查是否插在了 ESP32-S3 的 **原生 USB 口**（而非 UART 烧录口）。
   - 用万用表量一下 OTG 口是否有 **5V VBUS** 输出，没有的话需要短接开发板的 5V OTG 供电跳线或外接 5V 供电。
3. **启动报 PSRAM 初始化失败**：
   - 确认芯片是 **N16R8**（8MB **八线 Octal** PSRAM）；如果你的板子是 N16R2（2MB 四线 Quad PSRAM），需在 `prj.conf` 中改为 `CONFIG_SPIRAM_MODE_QUAD=y`。
