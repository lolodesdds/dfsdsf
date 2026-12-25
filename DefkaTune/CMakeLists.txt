cmake_minimum_required(VERSION 3.22)
project(DefkaTune VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(DEFINED JUCE_DIR_LOCAL)
  add_subdirectory(${JUCE_DIR_LOCAL} JUCE)
else()
  include(FetchContent)
  FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4 GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(JUCE)
endif()

juce_add_plugin(DefkaTune
  COMPANY_NAME "Defka"
  PLUGIN_MANUFACTURER_CODE Dfka
  PLUGIN_CODE Dtun
  FORMATS VST3
  PRODUCT_NAME "Defka Tune"
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT TRUE
  VST3_CATEGORIES Fx "Pitch Shift")

target_sources(DefkaTune PRIVATE Source/Plugin.cpp)
target_compile_definitions(DefkaTune PUBLIC JUCE_VST3_CAN_REPLACE_VST2=0 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(DefkaTune PRIVATE juce::juce_audio_utils
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags)
