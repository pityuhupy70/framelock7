cmake_minimum_required(VERSION 3.20)
project(FrameLock VERSION 2.0.1 LANGUAGES C CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Portable unit tests build on any host. The recorder itself (hook DLL + launcher) is Windows/MSVC only.
if(WIN32)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")   # static CRT: no VC++ redistributable needed

  if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(FL_SUFFIX 64)
  else()
    set(FL_SUFFIX 32)
  endif()

  # Common settings for every FrameLock Windows target. Release already uses /O2; no optimization flag is forced so
  # Debug builds (which use /RTC1) still configure and compile.
  function(fl_configure_target target)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE)
    target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    if(MSVC)
      target_compile_options(${target} PRIVATE /utf-8 /W3 /MP /Zi)
      target_link_options(${target} PRIVATE /DEBUG "$<$<NOT:$<CONFIG:Debug>>:/OPT:REF;/OPT:ICF>")
    endif()
  endfunction()

  # ---- third-party sources, downloaded once at configure time (sources only; their CMake projects are not built)
  include(FetchContent)
  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
  endif()
  FetchContent_Declare(minhook
    URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.3.zip
    SOURCE_SUBDIR _framelock_sources_only)
  FetchContent_MakeAvailable(minhook)
  add_library(minhook_static STATIC
    ${minhook_SOURCE_DIR}/src/buffer.c
    ${minhook_SOURCE_DIR}/src/hook.c
    ${minhook_SOURCE_DIR}/src/trampoline.c
    ${minhook_SOURCE_DIR}/src/hde/hde32.c
    ${minhook_SOURCE_DIR}/src/hde/hde64.c)
  target_include_directories(minhook_static PUBLIC ${minhook_SOURCE_DIR}/include)

  # Vulkan-Headers (header-only) for the Vulkan capture layer. OFF -> stub layer, no download.
  option(FL_ENABLE_VULKAN "Build the Vulkan capture layer" ON)
  if(FL_ENABLE_VULKAN)
    FetchContent_Declare(vulkan_headers
      URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.3.290.zip
      SOURCE_SUBDIR _framelock_sources_only)
    FetchContent_MakeAvailable(vulkan_headers)
  endif()

  # ---- hook DLL (injected into the game)
  add_library(FrameLockHook SHARED
    src/hook/dllmain.cpp
    src/hook/runtime.cpp
    src/hook/virtual_clock.cpp
    src/hook/take.cpp
    src/hook/encoder.cpp
    src/hook/pixel_format.cpp
    src/hook/capture_dxgi.cpp
    src/hook/capture_d3d9.cpp
    src/hook/capture_gl.cpp
    src/hook/vk_layer.cpp
    src/hook/FrameLockHook.def
    src/hook/hook_common.h
    src/hook/runtime.h
    src/hook/virtual_clock.h
    src/hook/take.h
    src/hook/encoder.h
    src/hook/pixel_format.h
    src/hook/capture.h
    src/hook/flcore.h
    src/core/clock_math.h
    src/core/present_gate.h
    src/common/shared.h
    src/common/version.h)
  fl_configure_target(FrameLockHook)
  target_include_directories(FrameLockHook PRIVATE ${PROJECT_SOURCE_DIR}/src/hook)
  if(FL_ENABLE_VULKAN)
    target_include_directories(FrameLockHook PRIVATE ${vulkan_headers_SOURCE_DIR}/include)
  else()
    target_compile_definitions(FrameLockHook PRIVATE FL_NO_VULKAN)
  endif()
  set_target_properties(FrameLockHook PROPERTIES OUTPUT_NAME FrameLockHook${FL_SUFFIX})
  target_link_libraries(FrameLockHook PRIVATE minhook_static ole32 oleaut32 windowscodecs uuid dxguid user32 gdi32 shell32)

  # ---- launcher GUI
  add_executable(FrameLock WIN32
    src/launcher/main.cpp
    src/launcher/injector.cpp
    src/launcher/vulkan_layer_registration.cpp
    src/launcher/injector.h
    src/launcher/vulkan_layer_registration.h
    src/common/shared.h
    src/common/fps_parse.h
    src/common/version.h)
  fl_configure_target(FrameLock)
  set_target_properties(FrameLock PROPERTIES OUTPUT_NAME FrameLock${FL_SUFFIX})
  target_link_libraries(FrameLock PRIVATE user32 gdi32 shell32 comdlg32 ole32 advapi32)
endif()

# ---- tests
# Portable deterministic tests: clock arithmetic, the save-before-advance state machine, FPS parsing and pixel
# conversion. They do not substitute for Windows, GPU or game-runtime testing.
if(BUILD_TESTING)
  find_package(Threads REQUIRED)

  # Python 3 runs the DLL export verifier (tools/check_pe_exports.py) and its self-test.
  option(FL_REQUIRE_PYTHON_TESTS "Fail the configure when Python 3 is missing instead of skipping the export tests" OFF)
  if(FL_REQUIRE_PYTHON_TESTS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
  else()
    find_package(Python3 COMPONENTS Interpreter)
  endif()
  set(FL_PYTHON_OK ${Python3_Interpreter_FOUND})
  if(FL_PYTHON_OK)
    add_test(NAME FrameLockExportCheckerSelfTest
      COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tests/tools/test_check_pe_exports.py)
  else()
    message(WARNING "Python 3 not found: the hook DLL export tests are NOT registered")
  endif()

  add_executable(FrameLockClockTests tests/unit/clock_test.cpp)
  target_include_directories(FrameLockClockTests PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(FrameLockClockTests PRIVATE Threads::Threads)
  add_test(NAME FrameLockClockTests COMMAND FrameLockClockTests)

  add_executable(FrameLockPixelTests tests/unit/pixel_test.cpp src/hook/pixel_format.cpp)
  target_include_directories(FrameLockPixelTests PRIVATE ${PROJECT_SOURCE_DIR}/src)
  add_test(NAME FrameLockPixelTests COMMAND FrameLockPixelTests)

  # Windows runtime harness: injects the real hook DLL into itself, renders through a real graphics API, records a
  # LOCKED take and verifies every saved frame against the exact clock schedule. Not registered with ctest (it needs
  # a desktop session and the DLL path); CI runs it explicitly.
  if(WIN32)
    # Export check of the BUILT hook DLL: exact export set, undecorated names, no ordinal-only or forwarded exports,
    # correct machine type. Reads the PE file only (the DLL is never loaded). It needs Python 3; CI passes
    # -DFL_REQUIRE_PYTHON_TESTS=ON so a missing interpreter fails the configure instead of silently skipping it.
    if(FL_PYTHON_OK)
      if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(FL_PE_MACHINE x64)
      else()
        set(FL_PE_MACHINE x86)
      endif()
      add_test(NAME FrameLockHookExports
        COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/check_pe_exports.py $<TARGET_FILE:FrameLockHook>
                --machine ${FL_PE_MACHINE} --expect vkNegotiateLoaderLayerInterfaceVersion)
    endif()

    add_executable(fltest tests/runtime/fltest.cpp)
    fl_configure_target(fltest)
    set_target_properties(fltest PROPERTIES OUTPUT_NAME fltest${FL_SUFFIX})
    target_link_libraries(fltest PRIVATE d3d9 d3d11 d3d12 dxgi opengl32 windowscodecs ole32 user32 gdi32)
    add_dependencies(fltest FrameLockHook)
  endif()
endif()
