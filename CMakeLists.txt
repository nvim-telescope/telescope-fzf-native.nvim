cmake_minimum_required(VERSION 3.16)
project(fzf LANGUAGES C)

# Library sources, listed explicitly.
add_library(${PROJECT_NAME} SHARED
  "src/fzf.c"
  "src/fzf_algo.c"
  "src/fzf_pos.c"
  "src/fzf_slab.c"
  "src/fzf_unicode.c"
  "src/fzf_unicode_tables.c"
  "src/fzf_utf8.c")

target_include_directories(${PROJECT_NAME} PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>)
target_compile_options(${PROJECT_NAME}
  PRIVATE
    $<$<C_COMPILER_ID:MSVC>:/W4>
    $<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall>
    # Export only the functions marked FZF_API in src/fzf.h.
    $<$<NOT:$<C_COMPILER_ID:MSVC>>:-fvisibility=hidden>)
target_compile_definitions(${PROJECT_NAME}
  PRIVATE
    $<$<PLATFORM_ID:Windows>:_CRT_NONSTDC_NO_DEPRECATE>
    $<$<PLATFORM_ID:Windows>:_CRT_SECURE_NO_DEPRECATE>
    $<$<PLATFORM_ID:Windows>:_CRT_SECURE_NO_WARNINGS>)

set_target_properties(${PROJECT_NAME} PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS ON
    C_STANDARD 99
    PREFIX lib)

# This cannot be a generator expression in this version of CMake
if (NOT (MSVC OR MSYS OR MINGW OR WIN32))
  set_property(TARGET ${PROJECT_NAME} PROPERTY SUFFIX .so)
endif()

install(TARGETS ${PROJECT_NAME} DESTINATION ${CMAKE_BINARY_DIR})
