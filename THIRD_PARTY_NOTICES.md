# 第三方声明

## Noto Sans CJK SC（位图字形来源）

- 来源：https://github.com/notofonts/noto-cjk/tree/main/Sans/OTF/SimplifiedChinese （Noto Sans CJK SC Regular / Bold）。
- 许可：SIL Open Font License 1.1，全文见 `docs/OFL-NotoSansCJK.txt`；版权声明以该文件为准。
- 使用方式：发布副本用脚本将字体栅格化为 `ui_fonts.c` 中的字形位图与度量数据。仓库不分发 OTF 字体文件，也不包含原 Microsoft YaHei 生成的旧点阵数据。
- OFL 允许使用、嵌入与再分发字体及派生字形；不得单独出售字体本身。本项目的 MIT 许可不替代该字体许可。

## 其他

- 构建脚本调用的 gcc / arm-linux-gcc / Python / Pillow 是独立工具，未随仓库分发，亦不包含其二进制。
- 原说明提到的 `de-ai-ui` 设计参考没有复制到本仓库。
