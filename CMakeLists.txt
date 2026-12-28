cmake_minimum_required (VERSION 3.15)

add_definitions(-DDLLBUILD)
add_definitions(-DWIN32_LEAN_AND_MEAN)
add_definitions(-DRL_DEVICE_MANAGER_EXPORTS)
add_definitions(-DBOOST_BIND_GLOBAL_PLACEHOLDERS)

if(MSVC)
    add_definitions(-D_WIN32_WINNT=0x0601)
    add_compile_options(/utf-8)
    add_compile_options(/bigobj)
    add_compile_options(/wd4819)
    if(CMAKE_CXX_FLAGS MATCHES "/W[0-4]")
        string(REGEX REPLACE "/W[0-4]" "/W4" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    else()
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /W4")
    endif()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /EHsc")
endif()

# 1. 先将 cmake 文件夹加入到模块搜索路径（注意括号在这里闭合）
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
# 2. 独立成行，引入辅助脚本
include(CMakeHelpers)

set(VCPKG_MANIFEST_MODE ON)
# 构建后自动把依赖的 DLL 复制到可执行文件目录
set(X_VCPKG_APPLOCAL_DEPS ON)
set(_VCPKG_TOOLCHAIN_GUESS "")
if(NOT "$ENV{VCPKG_ROOT}" STREQUAL "" AND EXISTS "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
    set(_VCPKG_TOOLCHAIN_GUESS "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
else()
    # 常见路径猜测（从当前常见安装位置找）
    foreach(_p IN ITEMS
        "${CMAKE_CURRENT_SOURCE_DIR}/../vcpkg/scripts/buildsystems/vcpkg.cmake"
        "/opt/vcpkg/scripts/buildsystems/vcpkg.cmake"
        "$ENV{HOME}/vcpkg/scripts/buildsystems/vcpkg.cmake")
        if(EXISTS "${_p}")
            set(_VCPKG_TOOLCHAIN_GUESS "${_p}")
            break()
        endif()
    endforeach()
endif()

if(NOT _VCPKG_TOOLCHAIN_GUESS)
    message(FATAL_ERROR
        "vcpkg toolchain 未找到。请设置环境变量 VCPKG_ROOT，例如：\n"
        "    export VCPKG_ROOT=/home/better/reps/vcpkg\n"
        "要求 \$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake 存在。")
endif()


#set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "Vcpkg toolchain file")
set(CMAKE_TOOLCHAIN_FILE "${_VCPKG_TOOLCHAIN_GUESS}" CACHE STRING "Vcpkg toolchain file" FORCE)


if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${_VCPKG_TOOLCHAIN_GUESS}" CACHE STRING "Vcpkg toolchain file")
else()
    message(STATUS "Using user-specified CMAKE_TOOLCHAIN_FILE: ${CMAKE_TOOLCHAIN_FILE}")
endif()
message(STATUS "Using vcpkg toolchain: ${CMAKE_TOOLCHAIN_FILE}")
unset(_VCPKG_TOOLCHAIN_GUESS)

project ("FFPlayQt")

add_subdirectory ("FFPlayQt")
