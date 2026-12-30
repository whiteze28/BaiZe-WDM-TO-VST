cmake_minimum_required(VERSION 3.15)
project(UiPreview LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    add_compile_options(/utf-8)
endif()

find_package(JUCE CONFIG REQUIRED)

# Headless-ish preview: renders WdmDeviceUi off-screen to PNGs at 100/150/200%.
add_executable(UiPreview WIN32 main.cpp)
target_include_directories(UiPreview PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                          # local JuceHeader.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../wdm-vst3-juce)        # WdmDeviceEditor.h + wdm_audio.h
# wdm_audio.h pulls in <windows.h>; without NOMINMAX its min()/max() macros
# break juce_audio_basics' FloatVectorOperations declarations.
target_compile_definitions(UiPreview PRIVATE
    WDM_NO_PROCESSOR_EDITOR
    NOMINMAX
    WIN32_LEAN_AND_MEAN)
target_link_libraries(UiPreview PRIVATE
    juce::juce_gui_basics
    juce::juce_recommended_config_flags)
