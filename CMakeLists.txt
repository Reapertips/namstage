cmake_minimum_required(VERSION 3.24)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

project(RT_Amp VERSION 1.1.1 LANGUAGES C CXX)

if(APPLE)
  enable_language(OBJC OBJCXX)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

if(WIN32)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

include(cmake/Dependencies.cmake)
add_compile_definitions(
  EIGEN_MPL2_ONLY
  RT_AMP_VERSION_STRING="${PROJECT_VERSION}"
  RT_AMP_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  RT_AMP_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  RT_AMP_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(RT_AMP_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${RT_AMP_GENERATED_DIR}")

# Build-time TONE3000 Publishable Key (silent: never printed or committed)
set(_rt_t3k_key "")
if(DEFINED ENV{TIPRIG_TONE3000_CLIENT_ID} AND NOT "$ENV{TIPRIG_TONE3000_CLIENT_ID}" STREQUAL "")
  set(_rt_t3k_key "$ENV{TIPRIG_TONE3000_CLIENT_ID}")
elseif(DEFINED ENV{TIPRIG_TONE3000_CLIENT_ID_FILE} AND EXISTS "$ENV{TIPRIG_TONE3000_CLIENT_ID_FILE}")
  file(READ "$ENV{TIPRIG_TONE3000_CLIENT_ID_FILE}" _rt_t3k_key)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../_Claude/KEYS/tone3000_client_id.txt")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../_Claude/KEYS/tone3000_client_id.txt" _rt_t3k_key)
endif()
string(STRIP "${_rt_t3k_key}" _rt_t3k_key)
string(REPLACE "\\" "\\\\" _rt_t3k_key_esc "${_rt_t3k_key}")
string(REPLACE "\"" "\\\"" _rt_t3k_key_esc "${_rt_t3k_key_esc}")
file(WRITE "${RT_AMP_GENERATED_DIR}/tone3000_config.h"
  "#pragma once\n#define RT_AMP_TONE3000_CLIENT_ID \"${_rt_t3k_key_esc}\"\n"
)
if(NOT _rt_t3k_key STREQUAL "")
  message(STATUS "RT Amp: TONE3000 publishable key configured (live OAuth enabled)")
else()
  message(STATUS "RT Amp: TONE3000 publishable key not set (live OAuth disabled, mock-only)")
endif()
unset(_rt_t3k_key)
unset(_rt_t3k_key_esc)

set(RT_AMP_ASSETS_BIN "${CMAKE_CURRENT_SOURCE_DIR}/assets/factory_assets.bin")
set(RT_AMP_ASSETS_C "${RT_AMP_GENERATED_DIR}/factory_assets_blob.c")

add_custom_command(
  OUTPUT "${RT_AMP_ASSETS_C}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bin2c.py"
          "${RT_AMP_ASSETS_BIN}" "${RT_AMP_ASSETS_C}"
  DEPENDS "${RT_AMP_ASSETS_BIN}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bin2c.py"
  COMMENT "Embedding factory_assets.bin into C blob"
  VERBATIM
)

# ------------------------------------------------------------------------------
# VST3 Hosting Support (Duplicate-symbol-safe split vs clap-wrapper base-sdk-vst3)
# ------------------------------------------------------------------------------
set(RT_AMP_VST3_HOST_SOURCES
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/plugprovider.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/hostclasses.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/parameterchanges.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/eventlist.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/processdata.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/connectionproxy.cpp"
)
if(APPLE)
  list(APPEND RT_AMP_VST3_HOST_SOURCES
    "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_mac.mm"
  )
  set_source_files_properties(
    "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_mac.mm"
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
  )
elseif(WIN32)
  list(APPEND RT_AMP_VST3_HOST_SOURCES
    "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_win32.cpp"
  )
elseif(UNIX AND NOT APPLE)
  list(APPEND RT_AMP_VST3_HOST_SOURCES
    "${VST3_SDK_ROOT}/public.sdk/source/vst/hosting/module_linux.cpp"
  )
endif()

add_library(rt_amp_vst3_host STATIC ${RT_AMP_VST3_HOST_SOURCES})
target_include_directories(rt_amp_vst3_host PUBLIC
  "${VST3_SDK_ROOT}"
  "${VST3_SDK_ROOT}/public.sdk"
  "${VST3_SDK_ROOT}/pluginterfaces"
)
target_compile_features(rt_amp_vst3_host PUBLIC cxx_std_20)
set_target_properties(rt_amp_vst3_host PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  UNITY_BUILD FALSE
)
target_compile_definitions(rt_amp_vst3_host PRIVATE
  $<$<CONFIG:Debug>:DEVELOPMENT=1>
  $<$<NOT:$<CONFIG:Debug>>:RELEASE=1>
)
if(APPLE)
  target_compile_options(rt_amp_vst3_host PRIVATE -Wno-deprecated-declarations)
  target_link_libraries(rt_amp_vst3_host PUBLIC "-framework CoreFoundation" "-framework Foundation")
elseif(WIN32)
  target_compile_definitions(rt_amp_vst3_host PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MSVC)
    target_compile_options(rt_amp_vst3_host PRIVATE /Zc:char8_t-)
  endif()
elseif(UNIX AND NOT APPLE)
  find_package(Threads REQUIRED)
  target_link_libraries(rt_amp_vst3_host PUBLIC ${CMAKE_DL_LIBS} Threads::Threads)
endif()

# Minimal base/common/IID definitions for targets that do NOT link clap-wrapper's base-sdk-vst3
# (i.e. tiprig_standalone, rt_amp_clap, tests, snapshots, namstage_vst3_scanner).
# Never link this into rt_amp_vst3, which already links base-sdk-vst3.
add_library(rt_amp_vst3_base_compat STATIC
  "${VST3_SDK_ROOT}/pluginterfaces/base/funknown.cpp"
  "${VST3_SDK_ROOT}/pluginterfaces/base/coreiids.cpp"
  "${VST3_SDK_ROOT}/pluginterfaces/base/ustring.cpp"
  "${VST3_SDK_ROOT}/pluginterfaces/base/conststringtable.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/memorystream.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/commoniids.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/common/commonstringconvert.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/vstinitiids.cpp"
  "${VST3_SDK_ROOT}/public.sdk/source/vst/utility/stringconvert.cpp"
  "${VST3_SDK_ROOT}/base/source/baseiids.cpp"
  "${VST3_SDK_ROOT}/base/source/fobject.cpp"
  "${VST3_SDK_ROOT}/base/source/fstring.cpp"
  "${VST3_SDK_ROOT}/base/source/fbuffer.cpp"
  "${VST3_SDK_ROOT}/base/source/fdebug.cpp"
  "${VST3_SDK_ROOT}/base/source/updatehandler.cpp"
  "${VST3_SDK_ROOT}/base/thread/source/flock.cpp"
)
target_include_directories(rt_amp_vst3_base_compat PUBLIC
  "${VST3_SDK_ROOT}"
  "${VST3_SDK_ROOT}/public.sdk"
  "${VST3_SDK_ROOT}/pluginterfaces"
)
target_compile_features(rt_amp_vst3_base_compat PUBLIC cxx_std_20)
set_target_properties(rt_amp_vst3_base_compat PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  UNITY_BUILD FALSE
)
target_compile_definitions(rt_amp_vst3_base_compat PRIVATE
  $<$<CONFIG:Debug>:DEVELOPMENT=1>
  $<$<NOT:$<CONFIG:Debug>>:RELEASE=1>
)
if(APPLE)
  target_compile_options(rt_amp_vst3_base_compat PRIVATE -Wno-deprecated-declarations)
elseif(WIN32)
  target_compile_definitions(rt_amp_vst3_base_compat PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  if(MSVC)
    target_compile_options(rt_amp_vst3_base_compat PRIVATE /Zc:char8_t-)
  endif()
endif()

# ------------------------------------------------------------------------------
# Core Plugin Implementation (Static Library wrapped into CLAP + VST3)
# ------------------------------------------------------------------------------
set(RT_AMP_UI_SOURCES
  src/ui/UiTokens.h
  src/ui/UiState.h
  src/ui/UiRenderer.h
  src/ui/UiRenderer.cpp
  src/ui/UiCommunityView.cpp
  src/ui/UiPlatformView.h
  src/ui/ExtFxEditorWindow.h
)
if(APPLE)
  list(APPEND RT_AMP_UI_SOURCES
    src/ui/UiPlatformView_mac.mm
    src/ui/ExtFxEditorWindow_mac.mm
    src/assets/Tone3000Platform_mac.mm
  )
  set_source_files_properties(src/ui/ExtFxEditorWindow_mac.mm PROPERTIES
    COMPILE_OPTIONS "-fobjc-arc"
  )
elseif(WIN32)
  list(APPEND RT_AMP_UI_SOURCES
    src/ui/UiPlatformView_win.cpp
    src/ui/ExtFxEditorWindow_win.cpp
    src/assets/Tone3000Platform_win.cpp
  )
elseif(UNIX AND NOT APPLE)
  list(APPEND RT_AMP_UI_SOURCES
    src/ui/UiPlatformView_linux.cpp
    src/ui/ExtFxEditorWindow_linux.cpp
    src/assets/Tone3000Platform_linux.cpp
  )
endif()

set(RT_AMP_EXTFX_SOURCES
  src/extfx/AuBackend.h
  src/extfx/Base64.h
  src/extfx/ExternalPluginTypes.h
  src/extfx/ExternalPluginBackend.h
  src/extfx/ExternalPluginSlot.h
  src/extfx/ExternalPluginSlot.cpp
  src/extfx/ExternalPluginCatalog.h
  src/extfx/ExternalPluginCatalog.cpp
  src/extfx/Vst3HostContext.h
  src/extfx/Vst3HostContext.cpp
  src/extfx/Vst3Backend.h
  src/extfx/Vst3Backend.cpp
)
if(APPLE)
  list(APPEND RT_AMP_EXTFX_SOURCES
    src/extfx/AuCatalog_mac.mm
    src/extfx/AuBackend_mac.mm
  )
  set_source_files_properties(
    src/extfx/AuCatalog_mac.mm
    src/extfx/AuBackend_mac.mm
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
  )
endif()

add_library(rt_amp_impl STATIC
  src/plugin/rt_amp_plugin.cpp
  src/plugin/rt_amp_plugin.h
  src/plugin/rt_amp_ids.h
  src/assets/FactoryAssets.h
  src/assets/FactoryAssets.cpp
  src/assets/FactoryAssetTables.inl
  src/assets/FactoryPresets.h
  src/assets/UiTextureAssets.h
  src/assets/PowderCoatTilePng.cpp
  src/assets/AmpTextureAssetsPng.cpp
  src/assets/PresetManager.h
  src/assets/PresetManager.cpp
  src/assets/RigBundle.h
  src/assets/RigBundle.cpp
  src/assets/CommunityClient.h
  src/assets/CommunityClient.cpp
  src/assets/Tone3000Client.h
  src/assets/Tone3000Client.cpp
  src/assets/UserAssetLibrary.h
  src/assets/UserAssetLibrary.cpp
  src/midi/MidiMapManager.h
  src/midi/MidiMapManager.cpp
  "${RT_AMP_ASSETS_C}"
  src/dsp/Biquad.h
  src/dsp/NamResampler.h
  src/dsp/NamSlot.h
  src/dsp/Gate.h
  src/dsp/GuitarComp.h
  src/dsp/TightDrive.h
  src/dsp/NamAmp.h
  src/dsp/DualCab.h
  src/dsp/GraphicEq.h
  src/dsp/StereoDelay.h
  src/dsp/SpaceVerb.h
  src/dsp/Tuner.h
  src/dsp/Transpose.h
  src/dsp/Doubler.h
  src/dsp/DualChainMixer.h
  src/dsp/MetronomeSamples.h
  src/dsp/Metronome.h
  src/dsp/LooperEngine.h
  src/dsp/Phaser.h
  src/dsp/Chorus.h
  src/dsp/Octaver.h
  src/dsp/Tremolo.h
  src/dsp/Rotary.h
  src/dsp/Utility.h
  src/dsp/Fuzz.h
  src/dsp/AutoWah.h
  src/dsp/Flanger.h
  src/dsp/AutoSwell.h
  src/dsp/BassDriver.h
  src/dsp/MultibandDrive.h
  src/dsp/ModularTypes.h
  src/dsp/ModularChain.h
  src/dsp/NamPedal.h
  src/dsp/DspChain.h
  ${RT_AMP_EXTFX_SOURCES}
  ${RT_AMP_UI_SOURCES}
)
target_include_directories(rt_amp_impl PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${RT_AMP_GENERATED_DIR}"
)
target_link_libraries(rt_amp_impl
  PUBLIC
    clap
    clap-wrapper-extensions
    $<LINK_LIBRARY:WHOLE_ARCHIVE,nam_core>
  PRIVATE
    fftconvolver
    nlohmann_json_headers
    pugl
    blend2d::blend2d
    rt_amp_vst3_host
)
if(APPLE)
  target_link_libraries(rt_amp_impl PRIVATE
    "-framework AppKit"
    "-framework CoreGraphics"
    "-framework Foundation"
    "-framework ImageIO"
    "-framework Security"
    "-framework WebKit"
    "-framework AudioToolbox"
    "-framework AVFoundation"
    "-framework CoreAudio"
    "-framework CoreAudioKit"
  )
elseif(WIN32)
  target_link_libraries(rt_amp_impl PRIVATE winhttp ws2_32 bcrypt shell32)
elseif(UNIX AND NOT APPLE)
  find_package(X11 REQUIRED)
  find_package(CURL REQUIRED)
  find_package(Threads REQUIRED)
  target_link_libraries(rt_amp_impl PRIVATE
    ${X11_LIBRARIES}
    Xext
    Xcursor
    Xrandr
    CURL::libcurl
    ${CMAKE_DL_LIBS}
    Threads::Threads
  )
endif()
target_compile_features(rt_amp_impl PUBLIC cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_impl PRIVATE /W4)
  target_compile_definitions(rt_amp_impl PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_impl PRIVATE
    -Wall -Wextra -Wpedantic -Wno-gnu-anonymous-struct -Wno-nested-anon-types
    -fno-math-errno -ffp-contract=fast -fno-trapping-math
  )
endif()

make_clapfirst_plugins(
  TARGET_NAME rt_amp
  IMPL_TARGET rt_amp_impl
  OUTPUT_NAME "NamStage"
  ENTRY_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/plugin/rt_amp_entry.cpp"
  BUNDLE_IDENTIFIER "com.reapertips.namstage"
  BUNDLE_VERSION "${PROJECT_VERSION}"
  COPY_AFTER_BUILD FALSE
  WINDOWS_FOLDER_VST3 TRUE
  PLUGIN_FORMATS CLAP VST3
  ASSET_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts"
)
if(TARGET rt_amp_clap)
  target_link_libraries(rt_amp_clap PRIVATE rt_amp_vst3_host rt_amp_vst3_base_compat)
endif()

# ------------------------------------------------------------------------------
# Out-of-process VST3 Scanner CLI (namstage_vst3_scanner)
# ------------------------------------------------------------------------------
add_executable(namstage_vst3_scanner src/extfx/Vst3ScannerMain.cpp)
target_include_directories(namstage_vst3_scanner PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(namstage_vst3_scanner PRIVATE
  rt_amp_vst3_host
  rt_amp_vst3_base_compat
  nlohmann_json_headers
)
target_compile_features(namstage_vst3_scanner PRIVATE cxx_std_20)
set_target_properties(namstage_vst3_scanner PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts"
)
if(MSVC)
  target_compile_options(namstage_vst3_scanner PRIVATE /W4)
  target_compile_definitions(namstage_vst3_scanner PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(namstage_vst3_scanner PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ------------------------------------------------------------------------------
# Standalone macOS App Bundle (NamStage.app)
# ------------------------------------------------------------------------------
if(APPLE)
  set(NAMSTAGE_APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/AppIcon.icns")
  set_source_files_properties("${NAMSTAGE_APP_ICON}" PROPERTIES
    MACOSX_PACKAGE_LOCATION "Resources"
  )
  add_executable(tiprig_standalone MACOSX_BUNDLE
    src/standalone/MacAudioMidiEngine.h
    src/standalone/MacAudioMidiEngine.mm
    src/standalone/TipRigStandaloneApp.mm
    "${NAMSTAGE_APP_ICON}"
  )
  set_target_properties(tiprig_standalone PROPERTIES
    OUTPUT_NAME "NamStage"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/src/standalone/Info.plist.in"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts"
  )
  target_include_directories(tiprig_standalone PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${RT_AMP_GENERATED_DIR}"
  )
  target_link_libraries(tiprig_standalone PRIVATE
    rt_amp_impl
    rt_amp_vst3_host
    rt_amp_vst3_base_compat
    nlohmann_json_headers
    "-framework AppKit"
    "-framework CoreAudio"
    "-framework AudioToolbox"
    "-framework CoreMIDI"
    "-framework AVFoundation"
    "-framework Foundation"
  )
  target_compile_features(tiprig_standalone PRIVATE cxx_std_20)
  target_compile_options(tiprig_standalone PRIVATE -Wall -Wextra -Wpedantic)
elseif(WIN32)
  add_executable(tiprig_standalone WIN32
    src/standalone/WinAudioMidiEngine.h
    src/standalone/WinAudioMidiEngine.cpp
    src/standalone/TipRigStandaloneApp_win.cpp
    src/standalone/NamStage.rc
  )
  set_target_properties(tiprig_standalone PROPERTIES
    OUTPUT_NAME "NamStage"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/artifacts"
  )
  target_include_directories(tiprig_standalone PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/assets"
    "${RT_AMP_GENERATED_DIR}"
  )
  target_link_libraries(tiprig_standalone PRIVATE
    rt_amp_impl
    rt_amp_vst3_host
    rt_amp_vst3_base_compat
    nlohmann_json_headers
    ole32
    uuid
    avrt
    mmdevapi
    winmm
    shell32
    comdlg32
  )
  target_compile_features(tiprig_standalone PRIVATE cxx_std_20)
  if(MSVC)
    target_compile_options(tiprig_standalone PRIVATE /W4)
  endif()
  target_compile_definitions(tiprig_standalone PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_dependencies(tiprig_standalone namstage_vst3_scanner)
  add_custom_command(TARGET tiprig_standalone POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "$<TARGET_FILE:namstage_vst3_scanner>"
      "$<TARGET_FILE_DIR:tiprig_standalone>/namstage_vst3_scanner.exe"
    COMMENT "Copying namstage_vst3_scanner.exe alongside NamStage.exe"
  )
elseif(UNIX AND NOT APPLE)
  find_package(ALSA REQUIRED)
  find_package(X11 REQUIRED)
  find_package(Threads REQUIRED)
  add_executable(tiprig_standalone
    src/standalone/LinuxAudioMidiEngine.h
    src/standalone/LinuxAudioMidiEngine.cpp
    src/standalone/TipRigStandaloneApp_linux.cpp
  )
  set_target_properties(tiprig_standalone PROPERTIES
    OUTPUT_NAME "NamStage"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/artifacts"
  )
  target_include_directories(tiprig_standalone PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${RT_AMP_GENERATED_DIR}"
  )
  target_link_libraries(tiprig_standalone PRIVATE
    rt_amp_impl
    rt_amp_vst3_host
    rt_amp_vst3_base_compat
    nlohmann_json_headers
    ALSA::ALSA
    ${X11_LIBRARIES}
    ${CMAKE_DL_LIBS}
    Threads::Threads
  )
  target_compile_features(tiprig_standalone PRIVATE cxx_std_20)
  target_compile_options(tiprig_standalone PRIVATE -Wall -Wextra -Wpedantic)
  add_dependencies(tiprig_standalone namstage_vst3_scanner)
  add_custom_command(TARGET tiprig_standalone POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "$<TARGET_FILE:namstage_vst3_scanner>"
      "$<TARGET_FILE_DIR:tiprig_standalone>/namstage_vst3_scanner"
    COMMENT "Copying namstage_vst3_scanner alongside NamStage"
  )
endif()

# ------------------------------------------------------------------------------
# Headless Dependency Smoke Test
# ------------------------------------------------------------------------------
add_executable(rt_amp_dep_smoke tests/dep_smoke.cpp)
target_link_libraries(rt_amp_dep_smoke PRIVATE
  nam_core
  eigen_headers
  nlohmann_json_headers
  fftconvolver
  pugl
  blend2d::blend2d
)
target_compile_features(rt_amp_dep_smoke PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_dep_smoke PRIVATE /W4)
  target_compile_definitions(rt_amp_dep_smoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_dep_smoke PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ------------------------------------------------------------------------------
# Phase 2 DSP Unit Tests
# ------------------------------------------------------------------------------
add_executable(rt_amp_dsp_tests tests/dsp_tests.cpp)
target_include_directories(rt_amp_dsp_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(rt_amp_dsp_tests PRIVATE
  rt_amp_impl
  rt_amp_vst3_host
  rt_amp_vst3_base_compat
  eigen_headers
  fftconvolver
  nlohmann_json_headers
  clap
)
target_compile_features(rt_amp_dsp_tests PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_dsp_tests PRIVATE /W4)
  target_compile_definitions(rt_amp_dsp_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_options(rt_amp_dsp_tests PRIVATE /STACK:8388608)
else()
  target_compile_options(rt_amp_dsp_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ------------------------------------------------------------------------------
# v1.8 Looper DSP & WAV Export Unit Tests
# ------------------------------------------------------------------------------
add_executable(rt_amp_looper_tests tests/looper_tests.cpp)
target_include_directories(rt_amp_looper_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(rt_amp_looper_tests PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_looper_tests PRIVATE /W4)
  target_compile_definitions(rt_amp_looper_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_looper_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ------------------------------------------------------------------------------
# v2.0 Community Rigs Unit Tests
# ------------------------------------------------------------------------------
add_executable(rt_amp_community_tests tests/community_tests.cpp)
target_include_directories(rt_amp_community_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(rt_amp_community_tests PRIVATE
  rt_amp_impl
  rt_amp_vst3_host
  rt_amp_vst3_base_compat
  blend2d::blend2d
  nlohmann_json_headers
  clap
)
target_compile_features(rt_amp_community_tests PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_community_tests PRIVATE /W4)
  target_compile_definitions(rt_amp_community_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_community_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(rt_amp_community_snapshots tests/community_snapshots.cpp)
target_include_directories(rt_amp_community_snapshots PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(rt_amp_community_snapshots PRIVATE
  rt_amp_impl
  rt_amp_vst3_host
  rt_amp_vst3_base_compat
  blend2d::blend2d
  nlohmann_json_headers
  clap
)
target_compile_features(rt_amp_community_snapshots PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_community_snapshots PRIVATE /W4)
  target_compile_definitions(rt_amp_community_snapshots PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_community_snapshots PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ------------------------------------------------------------------------------
# Phase 4 Headless Blend2D UI Snapshot & Layout Verification
# ------------------------------------------------------------------------------
add_executable(rt_amp_ui_snapshots tests/ui_snapshots.cpp)
target_include_directories(rt_amp_ui_snapshots PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(rt_amp_ui_snapshots PRIVATE
  rt_amp_impl
  rt_amp_vst3_host
  rt_amp_vst3_base_compat
  blend2d::blend2d
  clap
)
target_compile_features(rt_amp_ui_snapshots PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_ui_snapshots PRIVATE /W4)
  target_compile_definitions(rt_amp_ui_snapshots PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_ui_snapshots PRIVATE -Wall -Wextra -Wpedantic -Wno-gnu-anonymous-struct -Wno-nested-anon-types)
endif()

# ------------------------------------------------------------------------------
# v2 Preset Loudness Calibration & BS.1770 Gate
# ------------------------------------------------------------------------------
add_executable(rt_amp_calibrate
  tests/calibrate_presets.cpp
  src/assets/FactoryAssets.cpp
  src/assets/FactoryAssetTables.inl
  src/assets/FactoryPresets.h
  src/extfx/ExternalPluginSlot.h
  src/extfx/ExternalPluginSlot.cpp
  "${RT_AMP_ASSETS_C}"
)
target_include_directories(rt_amp_calibrate PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(rt_amp_calibrate PRIVATE
  clap
  $<LINK_LIBRARY:WHOLE_ARCHIVE,nam_core>
  eigen_headers
  fftconvolver
  nlohmann_json_headers
)
target_compile_features(rt_amp_calibrate PRIVATE cxx_std_20)
if(MSVC)
  target_compile_options(rt_amp_calibrate PRIVATE /W4)
  target_compile_definitions(rt_amp_calibrate PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(rt_amp_calibrate PRIVATE -Wall -Wextra -Wpedantic)
endif()
