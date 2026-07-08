# 1. 递归抓取当前目录及所有子目录（screens, fonts等）下的所有 .c 文件
file(GLOB_RECURSE ui_srcs "*.c")

# 2. 注册为 ESP-IDF 组件
idf_component_register(SRCS ${ui_srcs}
                       INCLUDE_DIRS "."
                       REQUIRES lvgl)