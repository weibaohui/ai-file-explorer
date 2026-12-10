cmake_minimum_required(VERSION 3.14)
project(ai_file_explorer VERSION 0.1.0 LANGUAGES C)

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

# 系统菜单栏的桥接是 Objective-C（menu.c 用 C 描述菜单内容，native_mac.m 只做搬运）
if(APPLE)
  enable_language(OBJC)
endif()

set(AFE_SOURCES
  src/main.c
  src/state.c
  src/fs.c
  src/nav.c
  src/ops.c
  src/jobs.c
  src/bookmarks.c
  src/settings.c
  src/theme.c
  src/terminal.c
  src/openwith.c
  src/props.c
  src/res.c
  src/session.c
  src/drag.c
  src/quicklook.c
  src/ui_quicklook.c
  src/ui_shell.c
  src/ui_status.c
  src/ui_tabs.c
  src/ui_sidebar.c
  src/ui_favorites.c
  src/ui_openwith.c
  src/ui_props.c
  src/view_list.c
  src/view_grid.c
  src/ui_dialogs.c
  src/ui_settings.c
  src/menu.c
  src/marquee.c)

if(APPLE)
  list(APPEND AFE_SOURCES src/native_mac.m)
  set_source_files_properties(src/native_mac.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()

add_executable(ai-file-explorer ${AFE_SOURCES})

target_link_libraries(ai-file-explorer PRIVATE cui Threads::Threads)
target_compile_options(ai-file-explorer PRIVATE -Wall -Wextra -Wno-unused-parameter)

# terminal.c 按 bundle id 查"这个应用装了没"，用的是 LaunchServices（纯 C 接口）；
# quicklook.c 解码图片用 ImageIO、渲染 PDF 用 CoreGraphics（也都是纯 C 接口）
if(APPLE)
  target_link_libraries(ai-file-explorer PRIVATE "-framework CoreServices" "-framework ImageIO" "-framework CoreGraphics")
  # 系统菜单栏要 AppKit（native_mac.m）
  target_link_libraries(ai-file-explorer PRIVATE "-framework Cocoa")
endif()

# macOS 打包成 .app，图标与 Info.plist 以后再补
if(APPLE)
  set_target_properties(ai-file-explorer PROPERTIES
    MACOSX_BUNDLE FALSE
    OUTPUT_NAME "ai-file-explorer")
endif()
