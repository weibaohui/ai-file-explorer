cmake_minimum_required(VERSION 3.14)
# 发版时和 tag 对齐；tag 构建的 .app 以 PKG_REF 为准，其余构建和裸二进制用这里的版本兜底
project(FileExplorer VERSION 0.5.7 LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# CUI 源码目录：默认用同级的 ../CUI，也可以 -DCUI_DIR=/path/to/CUI
set(CUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../CUI" CACHE PATH "CUI 源码目录")

if(NOT EXISTS "${CUI_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "找不到 CUI：${CUI_DIR}\n用 -DCUI_DIR=/path/to/CUI 指定，或把 CUI 克隆到 ../CUI")
endif()

# 只当子目录用：不编 CUI 的示例和测试
set(CUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${CUI_DIR}" "${CMAKE_BINARY_DIR}/cui" EXCLUDE_FROM_ALL)

# 后台任务（读大目录、拷贝、删除）用的是 pthread
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

# 系统菜单栏的桥接是 Objective-C（menu.c 用 C 描述菜单内容，native_mac.m 只做搬运）
if(APPLE)
  enable_language(OBJC)
endif()

# AI 文件管理（右键菜单里的「AI 智能操作」）。关掉（cmake -DAFE_ENABLE_AI=OFF）就不编 AI 的代码，
# 右键菜单、工具栏、设置框里都没有 AI 的入口；yyjson 还要给文件图标套餐读 manifest
option(AFE_ENABLE_AI "带上 AI 文件管理功能（智能重命名）" ON)
set(AFE_DEFS "AFE_VERSION=\"${PROJECT_VERSION}\"")   # 裸二进制读不到 bundle 时显示的版本兜底

# 目录快照和排序筛选独立编译，不继承 CUI 的头文件和链接依赖。
add_library(afe_fs STATIC src/fs.c)
target_compile_options(afe_fs PRIVATE -Wall -Wextra)
add_executable(afe-fs-test EXCLUDE_FROM_ALL tests/fs_test.c src/fs.c)
target_compile_definitions(afe-fs-test PRIVATE rmdir=afe_test_rmdir)

add_executable(afe-filter-bench EXCLUDE_FROM_ALL tests/filter_bench.c)
target_link_libraries(afe-filter-bench PRIVATE afe_fs)

add_executable(afe-patch-bench EXCLUDE_FROM_ALL tests/patch_bench.c src/photos/photos.c)
target_link_libraries(afe-patch-bench PRIVATE afe_fs)
target_compile_options(afe-patch-bench PRIVATE -Wall -Wextra)

add_library(afe_index STATIC src/index/core.c src/index/store.c src/index/search.c)
target_compile_options(afe_index PRIVATE -Wall -Wextra)
target_link_libraries(afe_index PUBLIC afe_fs)
add_executable(afe-index-test EXCLUDE_FROM_ALL tests/global_index_test.c src/test_hooks.c)
target_link_libraries(afe-index-test PRIVATE afe_index)
target_compile_options(afe-index-test PRIVATE -Wall -Wextra)

add_executable(afe-index-bench EXCLUDE_FROM_ALL tests/global_index_bench.c src/test_hooks.c)
target_link_libraries(afe-index-bench PRIVATE afe_index)
target_compile_options(afe-index-bench PRIVATE -Wall -Wextra)

add_executable(afe-photos-test EXCLUDE_FROM_ALL tests/photos_test.c src/photos/photos.c)
target_compile_definitions(afe-photos-test PRIVATE realloc=afe_test_resize)
target_compile_options(afe-photos-test PRIVATE -Wall -Wextra)

add_executable(afe-thumb-cache-test EXCLUDE_FROM_ALL tests/thumb_cache_test.c src/thumb_cache.c)
target_compile_options(afe-thumb-cache-test PRIVATE -Wall -Wextra)
target_link_libraries(afe-thumb-cache-test PRIVATE afe_fs Threads::Threads)

add_executable(afe-media-guard-test EXCLUDE_FROM_ALL tests/media_guard_test.c src/platform/media_guard.c)
target_compile_options(afe-media-guard-test PRIVATE -Wall -Wextra)
if(APPLE)
  target_sources(afe-media-guard-test PRIVATE src/platform/media_mac.c)
  target_link_libraries(afe-media-guard-test PRIVATE "-framework CoreFoundation" "-framework ImageIO" "-framework CoreGraphics")
else()
  target_link_libraries(afe-media-guard-test PRIVATE m)
endif()

# 任务生命周期测试用假的唤醒函数，线程创建失败只在该目标注入。
add_executable(afe-jobs-test EXCLUDE_FROM_ALL tests/jobs_test.c src/jobs.c src/diagnostics.c)
target_compile_definitions(afe-jobs-test PRIVATE pthread_create=afe_test_create)
target_include_directories(afe-jobs-test PRIVATE "${CUI_DIR}/include")
target_link_libraries(afe-jobs-test PRIVATE Threads::Threads)

add_executable(afe-theme-test EXCLUDE_FROM_ALL tests/theme_test.c src/catalog_names.c src/extensions.c src/user_data.c src/nav.c src/test_hooks.c)
target_include_directories(afe-theme-test PRIVATE "${CUI_DIR}/include")
target_link_libraries(afe-theme-test PRIVATE afe_fs yyjson ZLIB::ZLIB)
if(APPLE)
  target_include_directories(afe-theme-test PRIVATE src)
endif()

add_executable(afe-user-data-test EXCLUDE_FROM_ALL tests/user_data_test.c src/user_data.c)
target_compile_definitions(afe-user-data-test PRIVATE fsync=afe_test_fsync)
target_include_directories(afe-user-data-test PRIVATE "${CUI_DIR}/include")

if(APPLE)
  add_executable(afe-ops-test EXCLUDE_FROM_ALL tests/ops_test.c src/ops.c src/nav.c src/diagnostics.c src/test_hooks.c)
  target_compile_definitions(afe-ops-test PRIVATE renamex_np=afe_test_renamex unlink=afe_test_unlink)
endif()

set(AFE_SOURCES
  src/main.c
  tests/selftest.c
  tests/scenarios/dump.c
  tests/scenarios/input.c
  tests/scenarios/files.c
  tests/scenarios/settings.c
  tests/scenarios/tabs.c
  tests/scenarios/bookmarks.c
  tests/scenarios/navigation.c
  tests/scenarios/interaction.c
  tests/scenarios/openwith.c
  tests/scenarios/properties.c
  tests/scenarios/tasks.c
  tests/scenarios/appclean.c
  tests/scenarios/watch.c
  tests/scenarios/selection.c
  tests/scenarios/media.c
  tests/scenarios/appearance.c
  tests/scenarios/usage.c
  tests/scenarios/index.c
  tests/scenarios/columns.c
  tests/scenarios/bench.c
  src/state.c
  src/input.c
  src/browser/selection.c
  src/browser/pane.c
  src/browser/index.c
  src/browser/tabs.c
  src/transfer.c
  src/conflict.c
  src/delete.c
  src/entry_action.c
  src/places.c
  src/ui_entry.c
  src/views/file_area.c
  src/views/view_list.c
  src/views/view_style.c
  src/views/view_grid.c
  src/views/view_thumb.c
  src/views/view_photos.c
  src/views/view_columns.c
  src/nav.c
  src/ops.c
  src/watch.c
  src/test_hooks.c
  src/jobs.c
  src/diagnostics.c
  src/tasks.c
  src/bookmarks.c
  src/settings.c
  src/permissions.c
  src/user_data.c
  src/save_retry.c
  src/theme.c
  src/extensions.c
  src/catalog_names.c
  src/ai/core/ext_http.c
  src/icons.c
  src/fontfile.c
  src/fonts.c
  src/terminal.c
  src/openwith.c
  src/props.c
  src/usage/usage.c
  src/usage/usage_store.c
  src/usage/usage_scan.c
  src/usage/usage_view.c
  src/usage/usage_workspace.c
  src/usage/jobs.c
  src/ui_usage.c
  src/res.c
  src/session.c
  src/folder_views.c
  src/drag.c
  src/global_search.c
  src/appclean/core.c
  src/appclean/identity.c
  src/ui_appclean.c
  src/quicklook.c
  src/ui_quicklook.c
  src/thumb_cache.c
  src/thumbnails.c
  src/photos/photos.c
  src/photos/scan.c
  src/ui_shell.c
  src/ui_filter.c
  src/ui_status.c
  src/ui_tabs.c
  src/ui_sidebar.c
  src/ui_favorites.c
  src/ui_bookmarks.c
  src/ui_openwith.c
  src/ui_props.c
  src/ui_tasks.c
  src/ui_dialogs.c
  src/ui_global_search.c
  src/ui_settings.c
  src/menu.c
  src/marquee.c)

set(AFE_LIBS afe_index cui Threads::Threads ZLIB::ZLIB)

add_subdirectory(third_party/yyjson)
list(APPEND AFE_LIBS yyjson)

if(AFE_ENABLE_AI)
  # AI 模块：src/ai/ 里是模型请求、方案校验、执行和日志；src/ai/ui/ui_ai_*.c 是界面。
  # JSON 用带进仓库的 yyjson；AI 关掉时模型和技能换成 ai_stub.c 里的空实现
  list(APPEND AFE_SOURCES
    tests/scenarios/ai.c
    src/ai/core/ai_config.c
    src/ai/client/ai_client.c
    src/ai/core/ai_extract.c
    src/ai/rename/ai_plan.c
    src/ai/skills/catalog.c
    src/ai/skills/input.c
    src/ai/skills/run.c
    src/ai/conversation/result.c
    src/ai/rename/analyze.c
    src/ai/rename/execute.c
    src/ai/rename/task.c
    src/ai/rename/ai_journal.c
    src/ai/rename/journal_view.c
    src/ai/rename/recover.c
    src/ai/rename/dupe.c
    src/ai/rename/dupe_scan.c
    src/ai/rename/dupe_advise.c
    src/ai/rename/dupe_exec.c
    src/ai/core/ai_core.c
    src/ai/ui/ui_ai_menu.c
    src/ai/ui/ui_ai_panel.c
    src/ai/ui/ui_ai_settings.c
    src/ai/ui/ui_ai_menus.c
    src/ai/ui/ui_ai_filter.c)
  if(APPLE)
    # 比较文件名用不用分大小写的写法（CoreFoundation）；系统自带的，不用另外装
    list(APPEND AFE_LIBS "-framework CoreFoundation")
  endif()
  list(APPEND AFE_DEFS AFE_ENABLE_AI=1)  # 给 src 里自己的代码看：这一次构建带了 AI
  # 自测用的假模型服务：只听本机回环地址，按请求里的模型名决定怎么回答（见文件头的说明）
  add_executable(afe-mock-llm tests/mock_llm.c)
  target_compile_options(afe-mock-llm PRIVATE -Wall -Wextra -Wno-unused-parameter)
else()
  list(APPEND AFE_SOURCES src/ai/ai_stub.c)
endif()

# 网络用系统自带的 NSURLSession（src/ai/client/ai_http_mac.m，Objective-C），不多装 libcurl。
# 主题扩展的在线更新也要联网，所以这一份不随 AI 开关裁掉。
if(APPLE)
  list(APPEND AFE_SOURCES src/ai/client/ai_http_mac.m)
  set_source_files_properties(src/ai/client/ai_http_mac.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
else()
  # 别的平台还没有网络实现：请求一律报「这个平台还不支持」
  list(APPEND AFE_SOURCES src/ai/client/ai_http_none.c)
endif()

if(APPLE)
  list(APPEND AFE_SOURCES src/platform/native_mac.m src/platform/media_mac.c src/platform/media_guard.c)
  list(APPEND AFE_SOURCES src/appclean/platform_mac.c)
  set_source_files_properties(src/platform/native_mac.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  if(AFE_ENABLE_AI)
    list(APPEND AFE_SOURCES src/platform/keychain_mac.m)
    set_source_files_properties(src/platform/keychain_mac.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  endif()
else()
  # 剪贴板这类原生助手在别的平台上还没有实现：接口照常编进去，一调就返回失败（同 ai_http_none.c）
  list(APPEND AFE_SOURCES src/platform/native_none.c src/platform/media_none.c src/platform/media_guard.c)
  list(APPEND AFE_SOURCES src/appclean/platform_none.c)
  if(AFE_ENABLE_AI)
    list(APPEND AFE_SOURCES src/platform/keychain_none.c)
  endif()
endif()

add_executable(FileExplorer ${AFE_SOURCES})
target_include_directories(FileExplorer PRIVATE "${CUI_DIR}/src")
if(AFE_DEFS)
  target_compile_definitions(FileExplorer PRIVATE ${AFE_DEFS})
endif()

target_link_libraries(FileExplorer PRIVATE ${AFE_LIBS})
target_compile_options(FileExplorer PRIVATE -Wall -Wextra -Wno-unused-parameter)

# terminal.c 按 bundle id 查"这个应用装了没"，用的是 LaunchServices（纯 C 接口）；
# quicklook.c 解码图片用 ImageIO、渲染 PDF 用 CoreGraphics（也都是纯 C 接口）；
# native_mac.m 查/设「打开文件夹」的默认处理人用 UTType（UniformTypeIdentifiers，macOS 11 起自带）
if(APPLE)
  target_link_libraries(FileExplorer PRIVATE "-framework CoreServices" "-framework ImageIO" "-framework CoreGraphics")
  target_link_libraries(FileExplorer PRIVATE "-framework CoreFoundation")
  target_link_libraries(FileExplorer PRIVATE "-framework CoreText")
  target_link_libraries(FileExplorer PRIVATE "-framework IOKit")
  target_link_libraries(FileExplorer PRIVATE "-framework UniformTypeIdentifiers")
  # 应用清理读代码签名和 entitlements 用 Security（不随 AI 开关裁掉）
  target_link_libraries(FileExplorer PRIVATE "-framework Security")
  # 系统菜单栏要 AppKit（native_mac.m）。快速预览的系统面板（QLPreviewPanel）不链接：Quartz 这把伞
  # 一带进来启动时就加载 QuickLookUI 一大串重框架，普通浏览被拖慢（框选自动滚动都滚不动了），
  # 所以 native_mac.m 在第一次按空格的时候才 dlopen 它
  target_link_libraries(FileExplorer PRIVATE "-framework Cocoa")
endif()

# 应用清理的核心逻辑、身份解析和平台层独立编译；不依赖 CUI 和 AI。
add_executable(afe-appclean-test EXCLUDE_FROM_ALL
  tests/appclean_test.c
  src/appclean/core.c
  src/appclean/identity.c
  src/nav.c
  src/test_hooks.c)
target_include_directories(afe-appclean-test PRIVATE src)
target_compile_options(afe-appclean-test PRIVATE -Wall -Wextra)
target_link_libraries(afe-appclean-test PRIVATE afe_fs yyjson)
if(APPLE)
  target_sources(afe-appclean-test PRIVATE src/appclean/platform_mac.c)
  target_link_libraries(afe-appclean-test PRIVATE
    "-framework CoreFoundation" "-framework Security")
else()
  target_sources(afe-appclean-test PRIVATE src/appclean/platform_none.c)
endif()

# macOS 打包成 .app，图标与 Info.plist 以后再补
if(APPLE)
  set_target_properties(FileExplorer PROPERTIES
    MACOSX_BUNDLE FALSE
    OUTPUT_NAME "FileExplorer")
endif()
