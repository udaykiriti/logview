cmake_minimum_required(VERSION 3.20)
project(logview VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(Threads REQUIRED)
find_package(OpenGL REQUIRED)
cmake_policy(SET CMP0135 NEW)
include(FetchContent)

# GLFW: Wayland always; X11 too when every header its X11 backend needs is installed.
find_package(X11 QUIET)
set(_x11_auto OFF)
if(X11_FOUND AND X11_Xrandr_INCLUDE_PATH AND X11_Xinerama_INCLUDE_PATH AND X11_Xkb_INCLUDE_PATH
   AND X11_Xcursor_INCLUDE_PATH AND X11_Xi_INCLUDE_PATH AND X11_Xshape_INCLUDE_PATH)
  set(_x11_auto ON)
endif()
option(LOGVIEW_X11 "Build GLFW's X11 backend" ${_x11_auto})
set(GLFW_BUILD_X11 ${LOGVIEW_X11} CACHE BOOL "" FORCE)
set(GLFW_BUILD_WAYLAND ON CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(glfw URL https://github.com/glfw/glfw/archive/refs/tags/3.5.1.tar.gz)
FetchContent_Declare(imgui URL https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.tar.gz)
FetchContent_MakeAvailable(glfw imgui)

add_library(imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
target_include_directories(imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_link_libraries(imgui PUBLIC glfw OpenGL::GL)

add_executable(logview src/main.cpp)
target_compile_options(logview PRIVATE -Wall -Wextra)
target_link_libraries(logview PRIVATE imgui Threads::Threads)

enable_testing()
add_executable(logdoc_test tests/logdoc_test.cpp)
target_include_directories(logdoc_test PRIVATE src)
target_compile_options(logdoc_test PRIVATE -Wall -Wextra -UNDEBUG)
target_link_libraries(logdoc_test PRIVATE Threads::Threads)
add_test(NAME logdoc_test COMMAND logdoc_test)
