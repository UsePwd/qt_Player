message("*******************now using FindGpuPixel.cmake *******************")

# 1. 确定根目录
if(NOT "$ENV{GPUPIXEL3rdPath}" STREQUAL "")
    set(GpuPixel_ROOT_DIR "$ENV{GPUPIXEL3rdPath}")
    message(STATUS "Using GPUPIXEL3rdPath env: ${GpuPixel_ROOT_DIR}")
else()
    # 默认相对路径：第三方库放在 <项目根目录>/3rd/gpupixel_windows_x86_64
    get_filename_component(_default_root "${CMAKE_SOURCE_DIR}/3rd/gpupixel_windows_x86_64" ABSOLUTE)
    set(GpuPixel_ROOT_DIR "${_default_root}")
    message(STATUS "GPUPIXEL3rdPath not set, using default: ${GpuPixel_ROOT_DIR}")
endif()

# 2. 查找头文件
find_path(GpuPixel_INCLUDE_DIR
    NAMES gpupixel/gpupixel.h
    HINTS "${GpuPixel_ROOT_DIR}/include"
    DOC "GpuPixel include directory"
)
message(STATUS "GpuPixel include: ${GpuPixel_INCLUDE_DIR}")

# 3. 查找库文件
if(WIN32)
    # MSVC 导入库 .lib 或 MinGW 导入库 .dll.a
    find_library(GpuPixel_LIBRARY
        NAMES gpupixel GpuPixel
        HINTS "${GpuPixel_ROOT_DIR}/lib" "${GpuPixel_ROOT_DIR}"
        DOC "GpuPixel import library"
    )
else()
    find_library(GpuPixel_LIBRARY
        NAMES gpupixel GpuPixel
        HINTS "${GpuPixel_ROOT_DIR}/lib" "${GpuPixel_ROOT_DIR}"
        DOC "GpuPixel library"
    )
endif()

message(STATUS "GpuPixel library: ${GpuPixel_LIBRARY}")

# 4. 校验
include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(GpuPixel
    REQUIRED_VARS GpuPixel_LIBRARY GpuPixel_INCLUDE_DIR
)

# 5. 创建现代导入目标
if(GpuPixel_FOUND AND NOT TARGET GpuPixel::GpuPixel)
    add_library(GpuPixel::GpuPixel SHARED IMPORTED)

    set_target_properties(GpuPixel::GpuPixel PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${GpuPixel_INCLUDE_DIR}"
    )

    if(WIN32)
        # 假设 DLL 与 .lib 同名且在相同目录
        get_filename_component(_dll_dir "${GpuPixel_LIBRARY}" DIRECTORY)
        set_target_properties(GpuPixel::GpuPixel PROPERTIES
            IMPORTED_LOCATION "${_dll_dir}/gpupixel.dll"
            IMPORTED_IMPLIB "${GpuPixel_LIBRARY}"
        )
    else()
        set_target_properties(GpuPixel::GpuPixel PROPERTIES
            IMPORTED_LOCATION "${GpuPixel_LIBRARY}"
        )
    endif()

    message(STATUS "Created imported target GpuPixel::GpuPixel")
endif()
