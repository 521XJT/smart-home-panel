# 智能家居控制面板（GEC6818 / Linux Framebuffer）

一个面向嵌入式 Linux 的 800×480 触摸控制面板示例：使用 C 语言直接绘制软件画布并操作 Framebuffer、evdev 触摸输入与可选 sysfs 硬件节点，不依赖 Qt、LVGL 或运行时字体库。

> 这是从作者的课程实训项目整理出的公开源码快照。发布副本移除了原始二进制、报告、演示截图、实名信息、个人环境路径和部署脚本；位图字库已改用 OFL 开源 Noto Sans CJK SC 重新生成，不包含 Microsoft 字体文件或其原始栅格数据。

## 功能

- 四房间首页：客厅、卧室、厨房、浴室灯光与状态总览；可选的板载 LED 联动。
- 房间详情：空调（制冷/制热/送风、16–30℃、三档风速）、窗帘（0–100%，5% 步进与预设）、通风设备。
- 智能场景：离家与睡眠模式的本地状态联动。
- 门铃卡片：全屏提示、倒计时与可选蜂鸣器联动。
- 界面动效：共享图标转场、错峰入场、数字滚动、按压反馈；可通过 SH_ANIM=0 关闭动画。
- 主机测试模式：SH_HOST_TEST 下不访问真实帧缓冲/触摸设备，使用模拟 evdev 事件、状态 JSON 与输出帧目录验证交互逻辑。

## 目录

- `smarthome.c`：界面绘制、状态机与交互逻辑。
- `canvas.c/.h`：软件渲染基础库。
- `touch.c/.h`：evdev 触摸输入、自动量程与手势识别。
- `ui_fonts.c/.h`：由开源字体重建的静态点阵字库（生成产物，请勿手改）。
- `tools/make_ui_fonts.py`：扫描界面文字并生成字库；默认读取 `tools/fonts/`，也可用 `UI_FONT_DIR`、`UI_FONT_REGULAR`、`UI_FONT_BOLD` 指定 OFL Noto Sans CJK SC 字体。
- `tools/make_events.py`、`tools/smoke_test.py`、`tools/fake_abs_range.c`：主机测试辅助程序。
- `build_host.sh`、`build_arm.sh`：Linux 主机测试版与 ARM 目标构建脚本。

## 构建与验证

### 主机测试版（需要 Linux C 编译器，如 gcc）

```sh
sh build_host.sh
python3 tools/smoke_test.py ./smarthome_host
```

`build_host.sh` 默认调用 `gcc`，也可用 `CC` 指定编译器。冒烟测试覆盖初始状态、房间灯光、空调、窗帘、场景、厨卫和门铃、卧室初始空调七组手势。

本次发布准备期间，在临时环境中用 Zig 0.17.1 交叉编译为 Linux x86-64 主机测试程序（等价启用 `-DSH_HOST_TEST -O2 -Wall -Wextra -std=gnu99`），在 WSL 中执行上述脚本，实际输出 `7 tests, 0 failed`。测试使用重新生成的 Noto 点阵字库。

### GEC6818 / ARM 目标版

```sh
sh build_arm.sh
```

需在 Linux 中预先安装 `arm-linux-gcc` 交叉工具链，或通过 `CC=/path/to/arm-linux-gcc sh build_arm.sh` 指定。脚本默认编译优化版及回退版；`BUILD_COMPAT=0` 可跳过回退版。

**验证边界：** 本次仅实际编译并运行了 x86-64 主机测试模式。未在 GEC6818 开发板上刷机、部署或验证真实 `/dev/fb0`、触摸屏、LED 与蜂鸣器硬件；ARM 交叉编译脚本未在本环境实际执行。

### 重新生成点阵字库（可选）

需要 Python 3 与 Pillow，并准备 OFL-1.1 授权的 Noto Sans CJK SC Regular/Bold OTF 文件（不随仓库分发）：

- https://github.com/notofonts/noto-cjk/tree/main/Sans/OTF/SimplifiedChinese
- Noto Sans CJK SC Regular 原始文件：`NotoSansCJKsc-Regular.otf`
- Noto Sans CJK SC Bold 原始文件：`NotoSansCJKsc-Bold.otf`

将字体放到 `tools/fonts/` 后运行 `python tools/make_ui_fonts.py`，或把 `UI_FONT_REGULAR`、`UI_FONT_BOLD` 指向文件。生成结果覆盖仓库中的 `ui_fonts.c/h`。许可全文见 `docs/OFL-NotoSansCJK.txt`。

## 运行环境与隐私边界

- 程序默认访问 Linux 设备节点（Framebuffer、触摸设备和可选硬件 sysfs）。运行时不应在未受控的桌面上直接运行目标硬件分支；主机验证请使用 `-DSH_HOST_TEST` 构建。
- 已移除原部署脚本和本机环境专用路径；README 不提供开发板登录凭据。运行或调试时请按自身硬件环境配置设备路径。
- 仓库只包含合成/模拟的控制状态，不含真实家庭设备、账号、云端数据或网络服务。灯光/空调等是本地交互演示，不代表实际家电状态。

## 许可

- 作者原创的应用与脚本源码：MIT，见 `LICENSE`（Copyright © 2026 Xiaoxie）。
- 点阵字库生成规则为项目脚本；所生成字形的字体来源为 Noto Sans CJK SC，受 SIL Open Font License 1.1 约束，见 `docs/OFL-NotoSansCJK.txt`。
- 第三方字体文件本身未提交；第三方许可及重生成说明见 `THIRD_PARTY_NOTICES.md`。
- 原项目说明提及的 UI 设计参考/技能未包含在此仓库，本仓库不重分发其代码或素材。
