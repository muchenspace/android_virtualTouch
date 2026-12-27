cmake_minimum_required(VERSION 3.21)

# 未指定 NDK 时，从本机 Android SDK 中查找
if(NOT CMAKE_TOOLCHAIN_FILE)
    if(NOT ANDROID_NDK)
        set(ANDROID_NDK "$ENV{ANDROID_NDK_HOME}")
    endif()
    if(ANDROID_NDK)
        file(TO_CMAKE_PATH "${ANDROID_NDK}/build/cmake/android.toolchain.cmake" CMAKE_TOOLCHAIN_FILE)
    else()
        find_path(SDK_PATH ndk HINTS ENV ANDROID_HOME ENV ANDROID_SDK_ROOT "C:/Android/Sdk" NO_DEFAULT_PATH)
        file(GLOB NDK_LIST "${SDK_PATH}/ndk/*/build/cmake/android.toolchain.cmake")
        list(SORT NDK_LIST COMPARE NATURAL ORDER DESCENDING)
        if(NDK_LIST)
            list(GET NDK_LIST 0 CMAKE_TOOLCHAIN_FILE)
        endif()
    endif()
    if(NOT EXISTS "${CMAKE_TOOLCHAIN_FILE}")
        message(FATAL_ERROR "未找到 Android NDK，请设置 ANDROID_NDK_HOME 或指定 CMAKE_TOOLCHAIN_FILE")
    endif()
endif()

set(ANDROID_ABI arm64-v8a)
set(ANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

project(android_virtual_touch VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(touch
    src/main.cpp
    src/touch/touch.cpp
    src/touch/physical.cpp
    src/touch/vector2.cpp
)

target_include_directories(touch PRIVATE include)
target_compile_features(touch PRIVATE cxx_std_20)
