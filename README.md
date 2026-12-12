# 智能洗脚桶 · ESP32 + Wokwi + 手机看板

一个会「记路」的洗脚桶：手推着走一遍，它记住路线，之后能自己重走，还能沿原路开回起点。
配套恒温加热控制、LCD 状态显示、手机实时看板。

![电路原理图](docs/circuit-schematic.png)

## 这是什么

| 模块 | 说明 |
|---|---|
| **电路** | Wokwi 工程：ESP32 + 2 个编码器 + 4 个按键 + LCD + 继电器 + 水温模型（自定义芯片）+ 2 套 A4988 步进驱动 |
| **固件** | 录制 / 回放 / 复位 / 恒温控制 / 显示 / 遥测 |
| **看板** | 手机网页：实时数据（接 Wokwi）+ 仿真电路（浏览器里跑等价固件）+ 路线调试 |

## 电路（Wokwi）

电路在 [Wokwi](https://wokwi.com) 上运行。仓库里保留了全部工程文件，随时可以重建：

- 打开 <https://wokwi.com/projects/new/esp32> 新建工程
- 按 [wokwi/import-helper.html](wokwi/import-helper.html) 的四步把 4 个文件贴进去（页面上有一键复制按钮）：
  1. `sketch.ino` → 代码面板
  2. `diagram.json` → diagram.json 标签页
  3. 蓝色 **+** → **Custom Chip**，命名 `water-model`，语言 C，贴 `water-model.chip.c` / `.json`
  4. 运行

> 匿名工程没有固定分享链接（关掉窗口就没了）。要长期保留，在 Wokwi 登录后 **SAVE → SHARE** 生成项目链接。

## 手机看板

```bash
cd dashboard
node server.js      # 或双击 start.cmd
```

打开 `http://127.0.0.1:4179`（手机同 Wi-Fi 用电脑的局域网地址）。

- **仿真电路**：不接硬件也能玩，浏览器里跑的是与固件同参数的一版逻辑（180 ms 采样、14 ms 步进脉冲、35 ms 按键消抖、0.5 ℃ 回差）
- **实时数据**：接 Wokwi 里那台设备
- **路线调试**：逐段编辑、反向、一键复位

![看板](docs/screenshots/dashboard-preview.png)

## 和 Wokwi 联调

```
Wokwi ESP32 ──串口 TLM{json}──> wokwi-bridge.js ──POST──> relay:4179 ──SSE──> 手机看板
```

```bash
# 1. 用带调试端口的浏览器打开 Wokwi
msedge --remote-debugging-port=9400 --user-data-dir=%TEMP%\wokwi https://wokwi.com/projects/new/esp32
# 2. 起看板
cd dashboard && node server.js
# 3. 桥接
node wokwi/wokwi-bridge.js
```

固件用 `sketch.wokwi-bridge.ino`（会往串口打印遥测），桥接脚本用 CDP 读串口转发给 relay。

> 注意：Wokwi 窗口切到后台会被浏览器限速，仿真会停。演示时让它保持前台。

## 演示

| 录制 | 回放完成 | 路径复位 |
|---|---|---|
| ![rec](docs/screenshots/demo-recording.png) | ![play](docs/screenshots/demo-playback.png) | ![home](docs/screenshots/demo-return.png) |

## 讲解 PPT

[slides/smart-foot-bath.pptx](slides/smart-foot-bath.pptx) —— 10 页，含每页讲稿（备注）。

预览图在 [docs/slides/](docs/slides/)。

## 引脚分配

| 功能 | ESP32 | 连接到 |
|---|---|---|
| 电源 5V | VIN | LCD VCC、继电器 VCC、继电器 NO |
| 电源 3.3V | 3V3 | 水温芯片 VCC、编码器 ×2、A4988 ×2 VDD |
| I2C | D21 / D22 | LCD 0x27 + 水温芯片 0x48 |
| 加热控制 | D23 | 继电器 IN |
| 左编码器 | D19 / D18 | KY-040 CLK / DT |
| 右编码器 | D17 / D16 | KY-040 CLK / DT |
| 按键 | D32 / D33 / D4 / D5 | REC / PLAY / TEMP− / TEMP+ |
| 左轮 | D25 / D26 / D27 | A4988 STEP / DIR / EN（共用） |
| 右轮 | D14 / D13 / D27 | A4988 STEP / DIR / EN |

## 目录

```
docs/        电路图、接线图、截图、幻灯片预览
wokwi/       Wokwi 工程（固件、电路、自定义芯片、桥接）
dashboard/   手机看板（Node 零依赖）
slides/      讲解 PPT
```

## 许可

MIT
