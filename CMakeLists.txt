cmake_minimum_required(VERSION 3.20)
project(ClodVrOverlayProbe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(ClodVrOverlayProbe SHARED
    "src/dllmain - gauge reflection test.cpp"
)

set_target_properties(ClodVrOverlayProbe PROPERTIES
    OUTPUT_NAME "ClodVrOverlayProbe_gauge_reflection_test"
)

target_compile_definitions(ClodVrOverlayProbe PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_include_directories(ClodVrOverlayProbe PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openvr"
)

target_link_libraries(ClodVrOverlayProbe PRIVATE
    d3d11
    dxgi
    d3dcompiler
    windowscodecs
    ole32
)

add_executable(inject_probe
    src/inject_probe.cpp
)

target_compile_definitions(inject_probe PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
