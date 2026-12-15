#ifndef AFE_VIEWS_INTERNAL_H
#define AFE_VIEWS_INTERNAL_H

#include "../app.h"

void afe_ui_list(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_grid(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_thumb(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_photos(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_columns(cui_ctx *ui, afe_app *a, afe_pane *p);

/* 图标、缩略图、照片视图共用的格子：不画卡片边框，只留空白；
 * 选中时铺一层强调色底，照片视图另加一圈单线（底色被贴图盖住）。
 * begin 之后画内容，最后调用 end。 */
typedef struct {
    bool clicked, selected, outline;
} afe_view_cell;

afe_view_cell afe_view_cell_begin(cui_ctx *ui, float w, float h, bool selected, bool outline);
void afe_view_cell_end(cui_ctx *ui, afe_view_cell cell);

/* 紧跟行按钮或卡片调用，返回菜单绘制前的悬停状态，供提示使用。 */
bool afe_ui_item_input(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, bool clicked);

/* 已绘制加载、错误或空状态时返回 true，本帧无需再绘制条目。 */
bool afe_ui_directory_placeholder(cui_ctx *ui, afe_app *a, afe_pane *p);
/* 只画占位内容，不包文件区域外壳（多栏视图在右栏里用）。 */
void afe_ui_directory_placeholder_content(cui_ctx *ui, afe_app *a, afe_pane *p, bool *retry);

/* 文件区域的外壳（五种视图共用）。CUI 的右键菜单只会从"鼠标正压着的那个控件"上弹出来，
 * 而文件区域里空白的地方原本什么控件都没有，所以最底下垫一块不画任何东西的画布当落点。
 * 成对调用：afe_ui_file_area_begin(ui, a) → 内容 → afe_ui_file_area_end(ui, a, p)，
 * 收尾时画空白处的右键菜单（新建文件夹、粘贴、刷新……） */
void afe_ui_file_area_begin(cui_ctx *ui, afe_app *a);
void afe_ui_file_area_end(cui_ctx *ui, afe_app *a, afe_pane *p);

#endif
