cmake_minimum_required(VERSION 3.15)
# 1.0.7: temporary log inventory / cleanup tab (%TEMP% wdm_vst3_diag logs,
# installer/renamer logs, diagnostic report and BaiZeUpdates cache).
project(BaiZeControl VERSION 1.0.7 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static CRT so BaiZeControl.exe runs standalone with zero VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
    add_compile_options(/utf-8)
endif()

find_package(JUCE CONFIG REQUIRED)

juce_add_gui_app(BaiZeControl
    PRODUCT_NAME "BaiZeControl"
    COMPANY_NAME "BaiZe Audio"
    BUNDLE_ID "com.baizeaudio.baizecontrol"
    ICON_BIG "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon_256.png"
    ICON_SMALL "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon_48.png"
)

juce_generate_juce_header(BaiZeControl)

target_sources(BaiZeControl PRIVATE
    Main.cpp
    MainComponent.cpp
    MainComponent.h
    BaiZeBackend.cpp
    BaiZeBackend.h
    BaiZeUpdater.cpp
    BaiZeUpdater.h
    BzTheme.h
)

target_include_directories(BaiZeControl PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../wdm-vst3-juce
)

target_compile_definitions(BaiZeControl PRIVATE
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    NOMINMAX
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    BAIZE_CONTROL_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(BaiZeControl PRIVATE
    juce::juce_gui_basics
    juce::juce_recommended_config_flags
    ole32
    propsys
    mmdevapi
    advapi32
    setupapi
    cfgmgr32
    winhttp
    bcrypt
    shell32
    version
)

if(MSVC)
    set_source_files_properties(
        Main.cpp
        MainComponent.cpp
        BaiZeBackend.cpp
        BaiZeUpdater.cpp
        PROPERTIES COMPILE_OPTIONS "/W4"
    )
endif()
