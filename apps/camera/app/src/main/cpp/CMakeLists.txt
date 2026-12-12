cmake_minimum_required(VERSION 3.22)
project(xpcam LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(xpcam SHARED
    jni_bridge.cpp
    burst.cpp
    interp.cpp
    clwarp.cpp
    portrait.cpp
    denoise.cpp
    stab.cpp
    stab_runtime.cpp
)

# Khronos headers only: libOpenCL.so is loaded at run time
target_include_directories(xpcam PRIVATE third_party)

target_compile_options(xpcam PRIVATE -Wall -Wextra -O3 -ffast-math -fvisibility=hidden)
target_link_libraries(xpcam PRIVATE android log jnigraphics dl EGL GLESv3 mediandk)
