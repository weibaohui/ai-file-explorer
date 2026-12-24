# 字体自测夹具

- `TestAsciiOnly.ttf`：从内嵌 JetBrainsMono Nerd Font Regular 子集化到 ASCII，并把 name 表改成 `A Test Local`，用来测本机字体选择、持久化，以及缺 Nerd 图标和中文时按字形回退。
- `MalformedCmap.ttf`：可加载的 TrueType，但 cmap 记录带 `U+FFFFFFFF` 偏移，后面还有有效记录；用来回归
  cmap 边界检查，保证不会越界读。
- `Broken.ttf`：只有 `glyf` 表记录、缺必需表的假 sfnt，本机字体列表会过滤掉。
- `TestCff.otf`：`OTTO` + `CFF ` 的假 sfnt，用来测本机字体列表会过滤掉 CUI 读不了的轮廓格式。
- `LongNameA.ttf` / `LongNameB.ttf`：family 名各有 129 个 UTF-8 字节，前 126 字节完全相同；两个都会因
  family 名超过缓冲区被拒绝，不会用截断后的同一名字去重或查找。

测试都通过 `AFE_FONT_LIST_FILE` 指向这些夹具，不依赖本机装了什么字体。
