# CMakeHelpers.cmake - RLDeviceManager项目通用cmake辅助函数

# 打印构建配置信息
macro(print_used_build_config)
    message("\n=========== Used Build Configuration =============\n")
    message(STATUS "PROJECT_NAME        = " ${PROJECT_NAME})
    message(STATUS "CMAKE_BUILD_TYPE    = " ${CMAKE_BUILD_TYPE})
    message(STATUS "BUILD_EXAMPLES      = " ${BUILD_EXAMPLES})
    message(STATUS "BUILD_TESTS         = " ${BUILD_TESTS})
    message(STATUS "BUILD_BENCHMARK     = " ${BUILD_BENCHMARK})
    message(STATUS "CMAKE_OUTPUT_BIN    = " ${CMAKE_OUTPUT_BIN})
    message(STATUS "Install prefix      = " ${CMAKE_INSTALL_PREFIX})
    message("")
endmacro()


# 初始化目标
macro(init_target NAME)
    set(TARGET_NAME ${NAME})
    message("*************** ${TARGET_NAME} ****************")
    include_directories(${CMAKE_CURRENT_SOURCE_DIR})
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)
endmacro()

# 改造为带参数的宏，调用方式：link_gpupixel(你的目标名)
macro(link_gpupixel TARGET)
    # 只查找一次，避免重复执行 Find 脚本
    if(NOT GpuPixel_FOUND)
        find_package(GpuPixel REQUIRED)
    endif()

    # 链接 GpuPixel（头文件路径由导入目标自动携带）
    target_link_libraries(${TARGET} PRIVATE GpuPixel::GpuPixel)
    message("GpuPixel linked to ${TARGET}")

    # Windows 平台自动复制 dll 到输出目录，避免启动报错
    if(WIN32)
        get_target_property(_gpupixel_dll GpuPixel::GpuPixel IMPORTED_LOCATION)
        add_custom_command(TARGET ${TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${_gpupixel_dll}"
                $<TARGET_FILE_DIR:${TARGET}>
        )
        message("gpupixel.dll will auto copy to ${TARGET} output directory.")
    endif()
endmacro()

# ----------------------------------------------------------------------------
# 运行时自包含打包（目标目录可整目录拷贝到其他电脑直接运行）
# ----------------------------------------------------------------------------

# Linux：递归收集 exe 依赖中 Qt / vcpkg 的 .so 及 Qt 平台插件到输出目录
# （SDK .so 已由 link_seetaface6 拷贝；此处补齐 Poco/opencv/spdlog 等 vcpkg 库
#   与 Qt 库、xcb 平台插件，构建机上的 rpath 指向 vcpkg_installed 不适用于目标机）
function(pack_linux_runtime_deps TARGET)
    if(NOT UNIX)
        return()
    endif()
    set(_qt_prefix "")
    if(TARGET Qt6::Core)
        # Qt6_DIR = <prefix>/lib/cmake/Qt6，上溯三级得 <prefix>（lib/plugins 所在）
        get_filename_component(_qt_prefix "${Qt6_DIR}/../../.." ABSOLUTE)
    endif()
    set(_vcpkg_lib "")
    if(DEFINED VCPKG_INSTALLED_DIR)
        get_filename_component(_vcpkg_lib "${VCPKG_INSTALLED_DIR}/x64-linux/lib" ABSOLUTE)
    endif()
    add_custom_command(TARGET ${TARGET} POST_BUILD
        COMMAND bash "${CMAKE_SOURCE_DIR}/cmake/linux_pack_deps.sh"
                $<TARGET_FILE:${TARGET}> $<TARGET_FILE_DIR:${TARGET}>
                "${_qt_prefix}" "${_vcpkg_lib}"
        COMMENT "[${TARGET}] 收集 Qt/vcpkg 运行时 .so -> $<TARGET_FILE_DIR:${TARGET}>"
    )
    message("Linux runtime deps will be packed for ${TARGET} (Qt='${_qt_prefix}' vcpkg='${_vcpkg_lib}')")
endfunction()

# Windows：windeployqt 收集 Qt DLL/插件 + vcpkg 全量 DLL（release 与 debug 双份）
function(pack_windows_runtime_deps TARGET)
    if(NOT WIN32)
        return()
    endif()
    if(TARGET Qt6::Core)
        get_filename_component(_qt_bin "${Qt6_DIR}/../../../bin" ABSOLUTE)
        set(_wdq "${_qt_bin}/windeployqt.exe")
        if(EXISTS "${_wdq}")
            add_custom_command(TARGET ${TARGET} POST_BUILD
                COMMAND "${_wdq}" --no-compiler-runtime
                        --dir $<TARGET_FILE_DIR:${TARGET}> $<TARGET_FILE:${TARGET}>
                COMMENT "[${TARGET}] windeployqt 收集 Qt DLL/插件"
            )
        else()
            message(WARNING "windeployqt.exe not found at ${_qt_bin}，Qt DLL 需手动收集")
        endif()
    endif()
    if(DEFINED VCPKG_INSTALLED_DIR)
        foreach(_cfgbin "${VCPKG_INSTALLED_DIR}/x64-windows/bin" "${VCPKG_INSTALLED_DIR}/x64-windows/debug/bin")
            if(EXISTS "${_cfgbin}")
                file(GLOB _dlls "${_cfgbin}/*.dll")
                list(LENGTH _dlls _dll_count)
                foreach(_dll ${_dlls})
                    add_custom_command(TARGET ${TARGET} POST_BUILD
                        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dll}" $<TARGET_FILE_DIR:${TARGET}>)
                endforeach()
                message("[${TARGET}] ${_cfgbin} 下 ${_dll_count} 个 DLL 将拷贝到输出目录")
            endif()
        endforeach()
    endif()
endfunction()

# 应用图标分发：Windows 放 .ico、Linux 放 .png 到包根；Qt 客户端附桌面注册脚本
# install_app_icon(<target> <显示名>)  —— 仅 Qt GUI 程序需要 DISPLAY_NAME（生成 .desktop）
function(install_app_icon TARGET)
    set(_display "${ARGV1}")
    set(_pack_root $<TARGET_FILE_DIR:${TARGET}>/..)
    if(WIN32)
        add_custom_command(TARGET ${TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/resources/icons/app_icon.ico" "${_pack_root}/app_icon.ico"
            COMMENT "[${TARGET}] 分发应用图标 app_icon.ico"
        )
    else()
        add_custom_command(TARGET ${TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/resources/icons/app_icon.png" "${_pack_root}/app_icon.png"
            COMMENT "[${TARGET}] 分发应用图标 app_icon.png"
        )
    endif()
    # 客户端：生成 .desktop 模板 + 一键注册脚本（拷到其他电脑后执行 ./install_desktop.sh）
    if(UNIX AND NOT "${_display}" STREQUAL "")
        set(_res_dir "${SEETA_OUTPUT_ROOT}/${TARGET}")
        configure_file("${CMAKE_SOURCE_DIR}/cmake/app.desktop.in"
                       "${_res_dir}/${TARGET}.desktop.in" COPYONLY)
        add_custom_command(TARGET ${TARGET} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/resources/icons/install_desktop.sh"
                "${_res_dir}/install_desktop.sh"
            COMMAND chmod +x "${_res_dir}/install_desktop.sh"
            COMMENT "[${TARGET}] 分发 install_desktop.sh"
        )
    endif()
endfunction()
