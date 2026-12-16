/* 列表、卡片、预览和属性面板共用的文件图标与颜色。 */
#include "views/views.h"
#include "icons.h"

cui_texture afe_kind_pack_texture(afe_app *a, afe_kind k) {
    return afe_kind_texture(a, k);
}

cui_texture afe_entry_pack_texture(afe_app *a, const afe_entry *e) {
    return afe_entry_texture(a, e);
}

const char *afe_kind_icon(afe_kind k) {
    switch (k) {
    case AFE_KIND_FOLDER:  return CUI_ICON_FOLDER;
    case AFE_KIND_APP:     return CUI_ICON_PACKAGE;
    case AFE_KIND_IMAGE:   return CUI_ICON_IMAGE;
    case AFE_KIND_AUDIO:   return CUI_ICON_MUSIC;
    case AFE_KIND_VIDEO:   return CUI_ICON_VIDEO;
    case AFE_KIND_ARCHIVE: return CUI_ICON_ARCHIVE;
    case AFE_KIND_CODE:    return CUI_ICON_CODE;
    case AFE_KIND_DOC:     return CUI_ICON_FILE_TEXT;
    case AFE_KIND_PDF:     return CUI_ICON_FILE_TEXT;
    case AFE_KIND_SHEET:   return CUI_ICON_CHART_BAR;
    case AFE_KIND_SLIDE:   return CUI_ICON_LAYOUT_DASHBOARD;
    case AFE_KIND_FONT:    return CUI_ICON_TYPE;
    case AFE_KIND_LINK:    return CUI_ICON_LINK;
    default:               return CUI_ICON_FILE;
    }
}

cui_color afe_kind_color(cui_ctx *ui, afe_kind k) {
    switch (k) {
    case AFE_KIND_FOLDER:  return cui_color_of(ui, CUI_COLOR_ACCENT);
    case AFE_KIND_APP:     return cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
    case AFE_KIND_IMAGE:   return cui_color_of(ui, CUI_COLOR_SUCCESS);
    case AFE_KIND_AUDIO:   return cui_color_of(ui, CUI_COLOR_INFO);
    case AFE_KIND_VIDEO:   return cui_color_of(ui, CUI_COLOR_WARNING);
    case AFE_KIND_LINK:    return cui_color_of(ui, CUI_COLOR_INFO);
    case AFE_KIND_FILE:    return cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    default:               return cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
    }
}

/* 可执行文件不按种类画：带执行位的脚本能直接跑，要和不能跑的脚本、和一般的文件一眼分得开，
 * 所以换成终端的图标、用绿色（ls --color 里可执行文件也是绿的）。列表和图标视图都用这一对 */
const char *afe_entry_icon(const afe_entry *e) {
    return e->is_exec ? CUI_ICON_TERMINAL : afe_kind_icon((afe_kind)e->kind);
}

cui_color afe_entry_color(cui_ctx *ui, const afe_entry *e) {
    return e->is_exec ? cui_color_of(ui, CUI_COLOR_SUCCESS) : afe_kind_color(ui, (afe_kind)e->kind);
}
