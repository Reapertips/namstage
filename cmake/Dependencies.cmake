include(FetchContent)

macro(rt_amp_maybe_use_prefetched _dep_name _dir_name)
  if(DEFINED RT_AMP_PREFETCHED_DEPS_DIR AND EXISTS "${RT_AMP_PREFETCHED_DEPS_DIR}/${_dir_name}")
    set(${_dep_name}_POPULATED TRUE)
    set(${_dep_name}_SOURCE_DIR "${RT_AMP_PREFETCHED_DEPS_DIR}/${_dir_name}")
    set(${_dep_name}_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/${_dep_name}-build")
  endif()
endmacro()

# ------------------------------------------------------------------------------
# 1. CLAP SDK (MIT)
# ------------------------------------------------------------------------------
FetchContent_Declare(
  clap
  GIT_REPOSITORY https://github.com/free-audio/clap.git
  GIT_TAG        1.2.10
  GIT_SHALLOW    TRUE
)
FetchContent_GetProperties(clap)
rt_amp_maybe_use_prefetched(clap clap-src)
if(NOT clap_POPULATED)
  FetchContent_Populate(
    clap
    GIT_REPOSITORY https://github.com/free-audio/clap.git
    GIT_TAG        1.2.10
    GIT_SHALLOW    TRUE
  )
endif()
set(CLAP_SDK_ROOT "${clap_SOURCE_DIR}" CACHE PATH "CLAP SDK root" FORCE)

# ------------------------------------------------------------------------------
# 2. VST3 SDK >= 3.8.0 (MIT)
# ------------------------------------------------------------------------------
FetchContent_Declare(
  vst3sdk
  GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
  GIT_TAG        v3.8.0_build_66
  GIT_SHALLOW    TRUE
  GIT_SUBMODULES "base;public.sdk;pluginterfaces;cmake"
)
FetchContent_GetProperties(vst3sdk)
rt_amp_maybe_use_prefetched(vst3sdk vst3sdk-src)
if(NOT vst3sdk_POPULATED)
  FetchContent_Populate(
    vst3sdk
    GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
    GIT_TAG        v3.8.0_build_66
    GIT_SHALLOW    TRUE
    GIT_SUBMODULES "base;public.sdk;pluginterfaces;cmake"
  )
endif()
set(VST3_SDK_ROOT "${vst3sdk_SOURCE_DIR}" CACHE PATH "VST3 SDK root" FORCE)

# ------------------------------------------------------------------------------
# 3. clap-wrapper (MIT)
# ------------------------------------------------------------------------------
set(CLAP_WRAPPER_DOWNLOAD_DEPENDENCIES OFF CACHE BOOL "" FORCE)
set(CLAP_WRAPPER_COPY_AFTER_BUILD OFF CACHE BOOL "" FORCE)
set(CLAP_WRAPPER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CLAP_WRAPPER_CXX_STANDARD 20 CACHE STRING "" FORCE)
set(CLAP_SUPPORTS_ALL_NOTE_EXPRESSIONS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  clap-wrapper
  GIT_REPOSITORY https://github.com/free-audio/clap-wrapper.git
  GIT_TAG        v0.18.0
  GIT_SHALLOW    TRUE
)
FetchContent_GetProperties(clap-wrapper)
rt_amp_maybe_use_prefetched(clap-wrapper clap-wrapper-src)
if(NOT clap-wrapper_POPULATED)
  FetchContent_Populate(clap-wrapper)
endif()

# Workaround for upstream clap-wrapper v0.18.0: ClapAsVst3::_main_thread_id is never initialized,
# which forces gui_request_resize() onto the idle queue (dormant whenever tracks are idle/stopped)
# instead of synchronously forwarding IPlugFrame::resizeView() on macOS.
set(_rt_wrap_cpp "${clap-wrapper_SOURCE_DIR}/src/wrapasvst3.cpp")
file(READ "${_rt_wrap_cpp}" _rt_wrap_src)
set(_rt_wrap_changed OFF)

set(_rt_init_anchor "tresult PLUGIN_API ClapAsVst3::initialize(FUnknown *context)\n{\n  auto result = super::initialize(context);")
set(_rt_init_patched "tresult PLUGIN_API ClapAsVst3::initialize(FUnknown *context)\n{\n  _main_thread_id = std::this_thread::get_id();\n  auto result = super::initialize(context);")
string(FIND "${_rt_wrap_src}" "_main_thread_id = std::this_thread::get_id();" _rt_has_tid)
if(_rt_has_tid EQUAL -1)
  string(FIND "${_rt_wrap_src}" "${_rt_init_anchor}" _rt_init_pos)
  if(_rt_init_pos EQUAL -1)
    message(FATAL_ERROR "RT Amp: cannot find ClapAsVst3::initialize anchor in ${_rt_wrap_cpp}")
  endif()
  string(REPLACE "${_rt_init_anchor}" "${_rt_init_patched}" _rt_wrap_src "${_rt_wrap_src}")
  set(_rt_wrap_changed ON)
endif()

set(_rt_view_anchor "IPlugView *PLUGIN_API ClapAsVst3::createView(FIDString /*name*/)\n{\n")
set(_rt_view_patched "IPlugView *PLUGIN_API ClapAsVst3::createView(FIDString /*name*/)\n{\n  _main_thread_id = std::this_thread::get_id();\n")
string(FIND "${_rt_wrap_src}" "${_rt_view_patched}" _rt_has_view_tid)
if(_rt_has_view_tid EQUAL -1)
  string(FIND "${_rt_wrap_src}" "${_rt_view_anchor}" _rt_view_pos)
  if(_rt_view_pos EQUAL -1)
    message(FATAL_ERROR "RT Amp: cannot find ClapAsVst3::createView anchor in ${_rt_wrap_cpp}")
  endif()
  string(REPLACE "${_rt_view_anchor}" "${_rt_view_patched}" _rt_wrap_src "${_rt_wrap_src}")
  set(_rt_wrap_changed ON)
endif()

set(_rt_pc_anchor "        auto programlist = new Steinberg::Vst::ProgramList(STR16(\"Program Changes\"), x, midiUnitInfo.id);\n        for (int pc = 0; pc < 128; ++pc)\n        {\n          auto programname = fmt::format(\"Program {}\", pc + 1);\n\n          programlist->addProgram(stringconv::convert(programname).c_str());\n        }\n        this->addProgramList(programlist);\n\n        auto newUnit = new Vst::Unit(midiUnitInfo);\n\n        addUnit(newUnit);\n\n        // the programlist ID is actually the parameter ID\n        newUnit->setProgramListID(x);")
set(_rt_pc_patched "        // RT Amp: omit dummy 16x128 MIDI Program Changes lists so DAWs (e.g. REAPER)\n        // only display NamStage's real Presets list in the native VST3 preset dropdown.\n        auto newUnit = new Vst::Unit(midiUnitInfo);\n\n        addUnit(newUnit);")
string(FIND "${_rt_wrap_src}" "RT Amp: omit dummy 16x128 MIDI Program Changes" _rt_has_pc_patch)
if(_rt_has_pc_patch EQUAL -1)
  string(FIND "${_rt_wrap_src}" "${_rt_pc_anchor}" _rt_pc_pos)
  if(_rt_pc_pos EQUAL -1)
    message(FATAL_ERROR "RT Amp: cannot find MIDI Program Changes anchor in ${_rt_wrap_cpp}")
  endif()
  string(REPLACE "${_rt_pc_anchor}" "${_rt_pc_patched}" _rt_wrap_src "${_rt_wrap_src}")
  set(_rt_wrap_changed ON)
endif()

if(_rt_wrap_changed)
  file(WRITE "${_rt_wrap_cpp}" "${_rt_wrap_src}")
  message(STATUS "RT Amp: patched clap-wrapper in wrapasvst3.cpp")
endif()
unset(_rt_wrap_cpp)
unset(_rt_wrap_src)
unset(_rt_wrap_changed)
unset(_rt_init_anchor)
unset(_rt_init_patched)
unset(_rt_has_tid)
unset(_rt_init_pos)
unset(_rt_view_anchor)
unset(_rt_view_patched)
unset(_rt_has_view_tid)
unset(_rt_view_pos)
unset(_rt_pc_anchor)
unset(_rt_pc_patched)
unset(_rt_has_pc_patch)
unset(_rt_pc_pos)

add_subdirectory("${clap-wrapper_SOURCE_DIR}" "${clap-wrapper_BINARY_DIR}")

# ------------------------------------------------------------------------------
# 4. Eigen 3.4.0 (MPL2) - header-only
# ------------------------------------------------------------------------------
FetchContent_GetProperties(eigen)
rt_amp_maybe_use_prefetched(eigen eigen-src)
if(NOT eigen_POPULATED)
  FetchContent_Populate(
    eigen
    GIT_REPOSITORY https://gitlab.com/libeigen/eigen.git
    GIT_TAG        3.4.0
    GIT_SHALLOW    TRUE
  )
endif()
add_library(eigen_headers INTERFACE)
target_include_directories(eigen_headers SYSTEM INTERFACE "${eigen_SOURCE_DIR}")

# ------------------------------------------------------------------------------
# 5. nlohmann/json v3.11.3 (MIT) - header-only
# ------------------------------------------------------------------------------
FetchContent_GetProperties(nlohmann_json)
rt_amp_maybe_use_prefetched(nlohmann_json nlohmann_json-src)
if(NOT nlohmann_json_POPULATED)
  FetchContent_Populate(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.11.3
    GIT_SHALLOW    TRUE
  )
endif()
add_library(nlohmann_json_headers INTERFACE)
target_include_directories(nlohmann_json_headers SYSTEM INTERFACE
  "${nlohmann_json_SOURCE_DIR}/single_include"
  "${nlohmann_json_SOURCE_DIR}/single_include/nlohmann"
)

# ------------------------------------------------------------------------------
# 6. NeuralAmpModelerCore v0.6.0 (MIT)
# ------------------------------------------------------------------------------
FetchContent_GetProperties(nam_core)
rt_amp_maybe_use_prefetched(nam_core nam_core-src)
if(NOT nam_core_POPULATED)
  FetchContent_Populate(
    nam_core
    GIT_REPOSITORY https://github.com/sdatkinson/NeuralAmpModelerCore.git
    GIT_TAG        v0.6.0
    GIT_SHALLOW    TRUE
    GIT_SUBMODULES ""
  )
endif()

file(GLOB NAM_CORE_TOP_SOURCES
  "${nam_core_SOURCE_DIR}/NAM/*.cpp"
  "${nam_core_SOURCE_DIR}/NAM/*.c"
)
file(GLOB NAM_CORE_SUB_SOURCES
  "${nam_core_SOURCE_DIR}/NAM/wavenet/*.cpp"
)
add_library(nam_core STATIC ${NAM_CORE_TOP_SOURCES} ${NAM_CORE_SUB_SOURCES})
target_include_directories(nam_core PUBLIC "${nam_core_SOURCE_DIR}")
target_link_libraries(nam_core PUBLIC eigen_headers nlohmann_json_headers)
target_compile_definitions(nam_core PUBLIC NAM_ENABLE_A2_FAST NAM_USE_INLINE_GEMM)
target_compile_features(nam_core PUBLIC cxx_std_20)
set_target_properties(nam_core PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(MSVC)
  target_compile_definitions(nam_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(nam_core PRIVATE /fp:fast)
else()
  target_compile_options(nam_core PRIVATE
    -fno-math-errno
    -ffp-contract=fast
    -fno-trapping-math
    -fassociative-math
    -fno-signed-zeros
    -freciprocal-math
  )
endif()

# ------------------------------------------------------------------------------
# 7. FFTConvolver (MIT)
# ------------------------------------------------------------------------------
FetchContent_GetProperties(fftconvolver)
rt_amp_maybe_use_prefetched(fftconvolver fftconvolver-src)
if(NOT fftconvolver_POPULATED)
  FetchContent_Populate(
    fftconvolver
    GIT_REPOSITORY https://github.com/HiFi-LoFi/FFTConvolver.git
    GIT_TAG        f2cdeb04c42141d2caec19ca4f137398b2a76b85
  )
endif()
add_library(fftconvolver STATIC
  "${fftconvolver_SOURCE_DIR}/AudioFFT.cpp"
  "${fftconvolver_SOURCE_DIR}/FFTConvolver.cpp"
  "${fftconvolver_SOURCE_DIR}/TwoStageFFTConvolver.cpp"
  "${fftconvolver_SOURCE_DIR}/Utilities.cpp"
)
target_include_directories(fftconvolver PUBLIC "${fftconvolver_SOURCE_DIR}")
target_compile_features(fftconvolver PUBLIC cxx_std_20)
set_target_properties(fftconvolver PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(APPLE)
  target_compile_definitions(fftconvolver PUBLIC AUDIOFFT_APPLE_ACCELERATE)
  target_link_libraries(fftconvolver PUBLIC "-framework Accelerate")
endif()

# ------------------------------------------------------------------------------
# 8. pugl (ISC)
# ------------------------------------------------------------------------------
FetchContent_GetProperties(pugl)
rt_amp_maybe_use_prefetched(pugl pugl-src)
if(NOT pugl_POPULATED)
  FetchContent_Populate(
    pugl
    GIT_REPOSITORY https://github.com/lv2/pugl.git
    GIT_TAG        a008cb5a53f9d89af02f8899ad76cb9d4635869d
  )
endif()
set(PUGL_SOURCES
  "${pugl_SOURCE_DIR}/src/common.c"
  "${pugl_SOURCE_DIR}/src/internal.c"
)
if(APPLE)
  list(APPEND PUGL_SOURCES
    "${pugl_SOURCE_DIR}/src/mac.m"
    "${pugl_SOURCE_DIR}/src/mac_stub.m"
  )
elseif(WIN32)
  list(APPEND PUGL_SOURCES
    "${pugl_SOURCE_DIR}/src/win.c"
    "${pugl_SOURCE_DIR}/src/win_stub.c"
  )
elseif(UNIX AND NOT APPLE)
  list(APPEND PUGL_SOURCES
    "${pugl_SOURCE_DIR}/src/x11.c"
    "${pugl_SOURCE_DIR}/src/x11_stub.c"
  )
endif()
add_library(pugl STATIC ${PUGL_SOURCES})
target_include_directories(pugl PUBLIC "${pugl_SOURCE_DIR}/include")
target_compile_definitions(pugl PUBLIC PUGL_STATIC PUGL_DISABLE_DEPRECATED)
set_target_properties(pugl PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  C_VISIBILITY_PRESET hidden
)
if(APPLE)
  target_link_libraries(pugl PUBLIC "-framework Cocoa" "-framework QuartzCore" "-framework CoreVideo")
elseif(WIN32)
  target_compile_definitions(pugl PRIVATE WIN32_LEAN_AND_MEAN)
  target_link_libraries(pugl PUBLIC gdi32 user32 dwmapi shlwapi)
elseif(UNIX AND NOT APPLE)
  find_package(X11 REQUIRED)
  target_include_directories(pugl PUBLIC ${X11_INCLUDE_DIR})
  target_link_libraries(pugl PUBLIC ${X11_LIBRARIES} Xext Xcursor Xrandr)
endif()

# ------------------------------------------------------------------------------
# 9. AsmJit + Blend2D (zlib)
# ------------------------------------------------------------------------------
FetchContent_GetProperties(asmjit)
rt_amp_maybe_use_prefetched(asmjit asmjit-src)
if(NOT asmjit_POPULATED)
  FetchContent_Populate(
    asmjit
    GIT_REPOSITORY https://github.com/asmjit/asmjit.git
    GIT_TAG        c5e044a02494a0f01c2399940b7cd50e59880d67
  )
endif()

set(ASMJIT_DIR "${asmjit_SOURCE_DIR}" CACHE PATH "AsmJit source dir" FORCE)
set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_FOREIGN ON CACHE BOOL "" FORCE)
set(BLEND2D_STATIC ON CACHE BOOL "" FORCE)
set(BLEND2D_TEST OFF CACHE BOOL "" FORCE)
set(BLEND2D_DEMOS OFF CACHE BOOL "" FORCE)
set(BLEND2D_NO_INSTALL ON CACHE BOOL "" FORCE)
set(BLEND2D_NO_STDCXX OFF CACHE BOOL "" FORCE)

if(DEFINED RT_AMP_PREFETCHED_DEPS_DIR AND EXISTS "${RT_AMP_PREFETCHED_DEPS_DIR}/blend2d-src")
  set(FETCHCONTENT_SOURCE_DIR_BLEND2D "${RT_AMP_PREFETCHED_DEPS_DIR}/blend2d-src" CACHE PATH "" FORCE)
endif()
FetchContent_Declare(
  blend2d
  GIT_REPOSITORY https://github.com/blend2d/blend2d.git
  GIT_TAG        58ca9460b4138af6e793184682e9324e0a8053b2
)
FetchContent_MakeAvailable(blend2d)
