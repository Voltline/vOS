# FILE: toolchain/vos-aarch64.cmake
# CMake cross-compilation toolchain targeting vOS AArch64 (musl + libc++ static sysroot)

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

get_filename_component(VOS_TOOLCHAIN_DIR "${CMAKE_CURRENT_LIST_FILE}" DIRECTORY)
get_filename_component(VOS_ROOT_DIR "${VOS_TOOLCHAIN_DIR}/.." ABSOLUTE)
set(VOS_SYSROOT "${VOS_ROOT_DIR}/build/aarch64/sysroot")

set(CMAKE_SYSROOT "${VOS_SYSROOT}")
set(CMAKE_C_COMPILER "${VOS_TOOLCHAIN_DIR}/vos-cc-aarch64")
set(CMAKE_CXX_COMPILER "${VOS_TOOLCHAIN_DIR}/vos-cxx-aarch64")

if(EXISTS "/opt/homebrew/opt/llvm/bin/llvm-ar")
    set(CMAKE_AR "/opt/homebrew/opt/llvm/bin/llvm-ar" CACHE FILEPATH "")
    set(CMAKE_RANLIB "/opt/homebrew/opt/llvm/bin/llvm-ranlib" CACHE FILEPATH "")
    set(CMAKE_NM "/opt/homebrew/opt/llvm/bin/llvm-nm" CACHE FILEPATH "")
    set(CMAKE_STRIP "/opt/homebrew/opt/llvm/bin/llvm-strip" CACHE FILEPATH "")
else()
    foreach(_tool ar ranlib nm strip)
        string(TOUPPER "${_tool}" _TOOL)
        find_program(_VOS_${_TOOL} NAMES "llvm-${_tool}" "${_tool}")
        if(_VOS_${_TOOL})
            set(CMAKE_${_TOOL} "${_VOS_${_TOOL}}" CACHE FILEPATH "")
        endif()
    endforeach()
endif()

set(CMAKE_C_COMPILER_WORKS 1)
set(CMAKE_CXX_COMPILER_WORKS 1)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CMAKE_FIND_ROOT_PATH "${VOS_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
