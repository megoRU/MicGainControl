cmake_minimum_required(VERSION 3.15)

project(MicGainControl VERSION 0.2.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_library(MicGainCore STATIC
    src/ConfigManager.cpp
    src/ConfigParser.cpp
    src/AudioManager.cpp
    include/ConfigManager.hpp
    include/AudioManager.hpp
    include/VolumeControl.hpp
)
target_include_directories(MicGainCore PUBLIC include)
target_compile_definitions(MicGainCore PUBLIC
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A000000
)
target_link_libraries(MicGainCore PUBLIC Ole32 Uuid Shell32 Mmdevapi)

add_executable(MicGainControl WIN32
    src/main.cpp
    src/TrayManager.cpp
    include/TrayManager.hpp
    include/resource.h
    resources/resources.rc
)
target_compile_definitions(MicGainControl PRIVATE MICGAIN_VERSION=L\"${PROJECT_VERSION}\")

if(MSVC)
    target_compile_options(MicGainCore PUBLIC /W4 /WX /utf-8)
    target_link_options(MicGainControl PRIVATE
        "/MANIFEST:EMBED"
        "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest"
    )
endif()

target_link_libraries(MicGainControl PRIVATE
    MicGainCore
    User32
    Advapi32
    Comctl32
    Dwmapi
    UxTheme
    Gdiplus
)

include(CTest)
if(BUILD_TESTING)
    add_executable(MicGainTests tests/ConfigTests.cpp)
    target_link_libraries(MicGainTests PRIVATE MicGainCore)
    add_test(NAME MicGainTests COMMAND MicGainTests)
    set_tests_properties(MicGainTests PROPERTIES TIMEOUT 45)
endif()
