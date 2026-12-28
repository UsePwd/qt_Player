cmake_minimum_required(VERSION 3.15)

project (FFPlayQt)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# fftools 下的 ffplay 源码是 C 代码，标准与 FFmpeg 9.1 自身的构建保持一致
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC OFF)
set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin/win32/qt6_debug)

if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<AND:$<C_COMPILER_ID:MSVC>,$<CXX_COMPILER_ID:MSVC>>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()


 find_package(FFMPEG REQUIRED) 
find_package(spdlog CONFIG REQUIRED)

# 项目自带的 Find 脚本和辅助宏
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(CMakeHelpers)

## qt 放在其余库后面 使用Qt5.15.2 不适用 qt6
# 注意：工程是 x64（FFmpeg 为 x64-windows），必须用 msvc2019_64 套件；msvc2019 是 32 位
set(CMAKE_PREFIX_PATH "D:/Qt5_15_2/5.15.2/msvc2019_64/")

find_package(Qt5 REQUIRED COMPONENTS Widgets Core Gui Multimedia)

FILE(GLOB_RECURSE SOURCES_FILES ${CMAKE_SOURCE_DIR}/FFPlayQt/Sources/*.cpp)
FILE(GLOB_RECURSE SOURCES_FILES_C ${CMAKE_SOURCE_DIR}/FFPlayQt/Sources/*.c)
FILE(GLOB_RECURSE SOURCES_FILES_H ${CMAKE_SOURCE_DIR}/FFPlayQt/Sources/*.h)
FILE(GLOB_RECURSE SOURCES_FILES_UI ${CMAKE_SOURCE_DIR}/FFPlayQt/Sources/*.ui)
FILE(GLOB_RECURSE SOURCES_FILES_QRC ${CMAKE_SOURCE_DIR}/FFPlayQt/resources/*.qrc)
FILE(GLOB_RECURSE SOURCES_FILES_RC ${CMAKE_SOURCE_DIR}/FFPlayQt/resources/*.rc)

# fftools 下是 ffplay 的原始源码，依赖 SDL，只作为移植时的对照，不参与编译
list(FILTER SOURCES_FILES_C EXCLUDE REGEX "/fftools/")
list(FILTER SOURCES_FILES_H EXCLUDE REGEX "/fftools/")

add_executable(FFPlayQt WIN32)

# Qt 5 的 rcc 不认识 CMake 自动资源工具附加的 Qt 6 专用参数，这里用 Qt 5 提供的命令编译资源
foreach(_qrc ${SOURCES_FILES_QRC})
    qt5_add_resources(QRC_SOURCES ${_qrc})
endforeach()

target_sources(
    FFPlayQt PRIVATE
    ${SOURCES_FILES}
    ${SOURCES_FILES_C}
    ${SOURCES_FILES_H}
    ${SOURCES_FILES_UI}
    ${QRC_SOURCES}
    ${SOURCES_FILES_RC}
)

# 源码是无 BOM 的 UTF-8，让 MSVC 按 UTF-8 解析中文字符串（C 和 C++ 都适用）
target_compile_options(FFPlayQt PRIVATE $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/utf-8> $<$<COMPILE_LANG_AND_ID:C,MSVC>:/utf-8>)

# 生成 PDB 调试符号：程序在界面卡死时会把界面线程的调用栈写入日志，有了符号才能显示出函数名和行号。
# PDB 只用于排查问题，不需要随程序发布。
target_compile_options(FFPlayQt PRIVATE $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/Zi> $<$<COMPILE_LANG_AND_ID:C,MSVC>:/Zi>)
target_link_options(FFPlayQt PRIVATE $<$<C_COMPILER_ID:MSVC>:/DEBUG>)

target_include_directories(FFPlayQt PRIVATE
    ${CMAKE_SOURCE_DIR}/FFPlayQt/3rd/ffmpeg_internal
    ${FFMPEG_INCLUDE_DIRS})


target_link_libraries(FFPlayQt PRIVATE
    ${FFMPEG_LIBRARIES}

    spdlog::spdlog_header_only
)

target_link_libraries(
    FFPlayQt PRIVATE
    Qt5::Widgets
    Qt5::Core
    Qt5::Gui
    Qt5::Multimedia
)

link_gpupixel(FFPlayQt)


