# 随应用分发的第三方组件

这个目录里的文件会随 `FileExplorer.app` 一起打进 `Contents/Resources/licenses/`，也随发布 zip 分发。

| 组件 | 用在哪 | 许可证 | 许可证文件 |
|---|---|---|---|
| CUI | 界面库，静态链接进可执行文件 | MIT | `CUI-LICENSE.txt` |
| CUI 自带的 Inter、Geist / Geist Mono 字体子集 | CUI 内嵌字体 | SIL Open Font License 1.1 | `LICENSE-Inter.txt`、`LICENSE-Geist.txt` |
| CUI 自带的 Lucide 图标 | CUI 内嵌图标字体 | ISC / MIT（见文件内说明） | `LICENSE-Lucide.txt` |
| Unicode 数据 | CUI 的双向文本、字形连接、emoji 数据 | Unicode License V3 | `LICENSE-Unicode.txt` |
| stb | CUI 的字体栅格化、图片解码、PNG 输出 | Public domain / MIT | 见 `CUI-THIRD_PARTY.md` |
| Noto Sans CJK SC | 中文字体 `Contents/Resources/fonts/NotoSansSC-Regular.otf` | SIL Open Font License 1.1 | `LICENSE-NotoSansCJK.txt` |
| JetBrainsMono Nerd Font | 内嵌等宽字体 | SIL Open Font License 1.1 | `LICENSE-JetBrainsMonoNerdFont.txt` |
| yyjson | AI 功能的 JSON 读写，静态链接进可执行文件 | MIT | `LICENSE-yyjson.txt` |

CUI 自己的第三方清单见 `CUI-THIRD_PARTY.md`。
