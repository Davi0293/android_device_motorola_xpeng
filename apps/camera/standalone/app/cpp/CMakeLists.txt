# libxpcam (the camera's own code) and libxpnn (the NPU service's native side, from apps/parts)
cmake_minimum_required(VERSION 3.22)
project(xpcam_standalone LANGUAGES CXX)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../../app/src/main/cpp xpcam)

set(PARTS ${CMAKE_CURRENT_SOURCE_DIR}/../../../../parts)
add_library(onnxruntime SHARED IMPORTED)
set_target_properties(onnxruntime PROPERTIES IMPORTED_LOCATION ${PARTS}/nn-bundle/lib/libonnxruntime.so)

add_library(xpnn SHARED ${PARTS}/xpnn.cpp)
target_compile_features(xpnn PRIVATE cxx_std_20)
target_include_directories(xpnn PRIVATE ${PARTS}/nn-bundle/headers)
target_link_libraries(xpnn PRIVATE onnxruntime log)
