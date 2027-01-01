cmake_minimum_required(VERSION 3.15)
# 1.0.8: audit fixes:
#   - probeSystem skips DEVICE_STATE_NOTPRESENT ghosts and clears mLastWritePos
#     when unmapped; readRegString expands REG_EXPAND_SZ; \??\ ImagePath prefix.
#   - detached std::thread replaced by a juce::ThreadPool (jobs joined on exit);
#     log deletion runs on the pool, refuses reparse points, and skips
#     %TEMP%\BaiZeUpdates while an update download is busy.
#   - updater self-replace verifies the move and resets ACL before launch;
#     plugin-only updates no longer claim a downloadable update.
#   - minimum window width 680; light probe paused while minimized.
# 1.0.7: temporary log inventory / cleanup tab (%TEMP% wdm_vst3_diag logs,
# installer/renamer logs, diagnostic report and BaiZeUpdates cache).
project(BaiZeControl VERSION 1.0.9 LANGUAGES C CXX)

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
