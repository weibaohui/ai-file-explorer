# 内嵌字体子集

app 自带 JetBrainsMono Nerd Font 的三个字重（Regular / Medium / Bold），放在
`assets/fonts/`，打包时复制到 `Contents/Resources/fonts/`。它们由 Nerd Fonts 补丁版
JetBrains Mono 2.304（Nerd Fonts 3.4.0）子集化得到，保持 TrueType（`glyf`）轮廓，
CUI 的 stb_truetype 可以直接加载。

## 重新生成

源字体来自本机安装的 Nerd Fonts 补丁版（默认 `~/Library/Fonts/`）：

```sh
ls ~/Library/Fonts/JetBrainsMonoNerdFont-{Regular,Medium,Bold}.ttf
python3 -m pip install "fonttools==4.69.1"
./tools/fonts/subset-jetbrainsmono-nerd.sh
```

`pyftsubset` 不在 PATH 里时可以指定路径：

```sh
PYFTSUBSET=/path/to/venv/bin/pyftsubset ./tools/fonts/subset-jetbrainsmono-nerd.sh
```

已用 fontTools 4.69.1 复现生成；版本不同时先核对产物大小和保留范围。

脚本会检查三个产物合计不超过 1,572,864 字节（1.5 MiB），并核对 `glyf` 表和
name 表里的版权 / OFL 字段。

## 保留范围

- ASCII、Latin-1、Latin Extended-A/B 和组合变音符（macOS 文件名常用 NFD）
- 常用标点、货币、上/下标、数学、箭头、技术符号、制表符、方块、几何图形、常用符号
- 变体选择符（U+FE00–FE0F）和替换符
- Nerd Fonts PUA 完整区段：Pomicons、Powerline（含 extra）、Seti/custom、
  Devicons、Codicons、Octicons
- Font Awesome 的常用图标（文件夹、文件、导航、操作、常见品牌/语言图标），
  名单在 `tools/fonts/fa-glyphs.txt`

## 取舍

源字体约 2.4 MB / 字重，全部 Nerd Fonts 区段合计约 3 MB / 字重。为了把三个字重
压在 1.5 MiB 内，去掉了：

- Material Design 图标（U+F0001–F1AF0，约 970 KB / 字重）
- Weather（U+E300–E3E3）、Font Awesome Extension（U+E200–E2A9）、Linux
  （U+F300–F381）和 Font Awesome 未列入 `fa-glyphs.txt` 的图标

常见的文件/目录/终端/语言图标、Powerline 和开发相关图标都还在。缺字由 CUI 的
字体回退链继续找内嵌字体的其它字重、中文回退字体和已加载的其他字体。

## 许可证

字体源码版权为 JetBrains Mono Project Authors，SIL Open Font License 1.1；
Nerd Fonts 补丁项目为 MIT。随包声明在
`assets/licenses/LICENSE-JetBrainsMonoNerdFont.txt` 和
`assets/licenses/THIRD_PARTY.md`，字体文件内部的 name 表字段也保留。
