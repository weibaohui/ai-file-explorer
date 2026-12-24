# 字体自测夹具

- `TestAsciiOnly.ttf`：从内嵌 JetBrainsMono Nerd Font Regular 子集化到 ASCII，并把 name 表改成 `A Test Local`，用来测本机字体选择、持久化，以及缺 Nerd 图标和中文时按字形回退。
- `MalformedCmap.ttf`：可加载的 TrueType，但 cmap 记录带 `U+FFFFFFFF` 偏移，后面还有有效记录；用来回归
  cmap 边界检查，保证不会越界读。
- `Broken.ttf`：只有 `glyf` 表记录、缺必需表的假 sfnt，本机字体列表会过滤掉。
- `TestCff.otf`：`OTTO` + `CFF ` 的假 sfnt，用来测本机字体列表会过滤掉 CUI 读不了的轮廓格式。
- `LongNameA.ttf` / `LongNameB.ttf`：可加载的 TrueType，name 表有效；platform 3 的 family 名（ID 1）各 129 个
  UTF-8 字节（42 个「中」加「甲」/「乙」），前 126 字节完全相同。解析器读 name 时缓冲区只有 128 字节，两个都会
  因完整 family 名放不下而被拒绝，不会截断成同一名字后再去重或查找。
- `MaxGlyphs.ttf`：`maxp.numGlyphs = 65535` 的 TrueType，short `loca` 共 65536 项，最后一项非零；用来回归
  `loca` 校验循环的计数器回绕（用 `uint16_t` 时多绕一圈会读回第一项 0，误判为偏移倒退而拒绝）。

测试都通过 `AFE_FONT_LIST_FILE` 指向这些夹具，不依赖本机装了什么字体。
