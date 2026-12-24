# 字体自测夹具

- `TestAsciiOnly.ttf`：从内嵌 JetBrainsMono Nerd Font Regular 子集化到 ASCII，并把 name 表改成 `A Test Local`，用来测本机字体选择、持久化，以及缺 Nerd 图标和中文时按字形回退。
- `Broken.ttf`：只有 `glyf` 表记录、缺必需表的假 sfnt。`afe_fontfile_inspect` 认它是 TrueType，但 CUI 加载会失败，用来测加载失败回退。
- `TestCff.otf`：`OTTO` + `CFF ` 的假 sfnt，用来测本机字体列表会过滤掉 CUI 读不了的轮廓格式。

测试都通过 `AFE_FONT_LIST_FILE` 指向这些夹具，不依赖本机装了什么字体。
