# yyjson：JSON 的读写，给 src/ai/ 用。源码原样放在这里（没有改动），版本和来源见 README.md。
# 单独成一个库：它是第三方代码，不开这个项目给自己写的代码定的那组警告
add_library(yyjson STATIC yyjson.c)
target_include_directories(yyjson PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
