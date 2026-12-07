
cmake_minimum_required(VERSION 3.20)

project(AIAgent LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9b
)

FetchContent_MakeAvailable(imgui)

set(IMGUI_DIR ${imgui_SOURCE_DIR})

add_executable(AIAgent WIN32
    src/main.cpp
    src/browser/GoogleAI.cpp
    Computer/ScreenCapture.cpp
    Computer/InputController.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp

    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)

target_include_directories(AIAgent PRIVATE
    ${IMGUI_DIR}
    ${IMGUI_DIR}/backends
    ${IMGUI_DIR}/misc/freetype
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}
)

target_link_libraries(AIAgent PRIVATE
    d3d11
    dxgi
    d3dcompiler
    winhttp
    user32
    gdi32
)

if(MSVC)
    target_compile_options(AIAgent PRIVATE /W4 /utf-8)
endif()

add_custom_command(TARGET AIAgent POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:AIAgent>/resources/fonts"

    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/resources/fonts/NotoSans-Regular.ttf"
        "$<TARGET_FILE_DIR:AIAgent>/resources/fonts/NotoSans-Regular.ttf"
)
