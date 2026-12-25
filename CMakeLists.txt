cmake_minimum_required(VERSION 3.22)
project(ThumpForge VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.4)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(ThumpForge
  PRODUCT_NAME "Thump Forge" COMPANY_NAME "Homemade"
  PLUGIN_MANUFACTURER_CODE Hmde PLUGIN_CODE Thmp FORMATS VST3
  IS_SYNTH TRUE NEEDS_MIDI_INPUT TRUE VST3_CATEGORIES Instrument Synth)
target_sources(ThumpForge PRIVATE Source/Plugin.cpp)
target_compile_definitions(ThumpForge PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(ThumpForge PRIVATE juce::juce_audio_utils PUBLIC juce::juce_recommended_config_flags)
