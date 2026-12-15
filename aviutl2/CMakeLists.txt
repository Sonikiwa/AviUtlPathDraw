cmake_minimum_required(VERSION 3.20)
project(PathDraw2 LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Path Draw 2 requires a 64-bit Windows build.")
endif()

set(AVIUTL2_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../sdk2" CACHE PATH "AviUtl2 Plugin SDK directory containing plugin2.h")
if(NOT EXISTS "${AVIUTL2_SDK_DIR}/plugin2.h")
    message(FATAL_ERROR "Set AVIUTL2_SDK_DIR to the directory containing plugin2.h.")
endif()

set(BLEND2D_STATIC ON CACHE BOOL "Link Blend2D into Path Draw 2")
set(BLEND2D_NO_JIT ON CACHE BOOL "Use the built-in pipelines")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_subdirectory(../vendor/blend2d blend2d EXCLUDE_FROM_ALL)

add_library(PathDraw2 SHARED path_draw2.cpp path_draw2.rc)
target_compile_features(PathDraw2 PRIVATE cxx_std_17)
target_include_directories(PathDraw2 PRIVATE "${AVIUTL2_SDK_DIR}")
target_compile_definitions(PathDraw2 PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(PathDraw2 PRIVATE blend2d::blend2d user32 comdlg32)
set_target_properties(PathDraw2 PROPERTIES
    PREFIX ""
    SUFFIX ".aux2"
)
