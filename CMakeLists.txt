cmake_minimum_required(VERSION 3.20)
project(wwmi12 LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "wwmi12 is x64 only. Configure with -A x64.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
# SOURCE_SUBDIR points nowhere so MinHook's own (old) CMakeLists is not run.
FetchContent_Declare(minhook_src
  GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
  GIT_TAG v1.3.4
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR _no_cmake)
FetchContent_MakeAvailable(minhook_src)

add_library(minhook STATIC
  ${minhook_src_SOURCE_DIR}/src/buffer.c
  ${minhook_src_SOURCE_DIR}/src/hook.c
  ${minhook_src_SOURCE_DIR}/src/trampoline.c
  ${minhook_src_SOURCE_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${minhook_src_SOURCE_DIR}/include)

# Hash code shared by the DLL and the tests.
# Windows SDK tools: dxc.exe builds the DXIL test shaders, and dxcompiler.dll is
# shipped next to wwmi12.dll to disassemble the game's pixel shaders.
set(WWMI12_DXC_DIR "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64" CACHE PATH "Folder with dxc.exe, dxcompiler.dll and dxil.dll")

add_library(wwmi12_hash STATIC src/hash.cpp src/skeleton.cpp src/rabbitfx.cpp src/shapekeys.cpp src/hashfix.cpp)
target_include_directories(wwmi12_hash PUBLIC src)
target_compile_options(wwmi12_hash PRIVATE /W4)

add_library(wwmi12 SHARED
  src/dllmain.cpp
  src/log.cpp
  src/tracker.cpp
  src/pso.cpp
  src/modindex.cpp
  src/modobject.cpp
  src/replace.cpp
  src/descriptors.cpp
  src/dxil.cpp
  src/capture.cpp
  src/report.cpp
  src/hooks.cpp
  src/thumbs.cpp
  src/vtidx.cpp)
target_link_libraries(wwmi12 PRIVATE wwmi12_hash minhook d3d12 dxgi dxguid)
target_compile_definitions(wwmi12 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
# /EHa: destructors also run when a hardware fault is caught by Guard().
target_compile_options(wwmi12 PRIVATE /W4 /EHa /Zi /utf-8)
target_link_options(wwmi12 PRIVATE /DEBUG /OPT:REF /OPT:ICF)
add_custom_command(TARGET wwmi12 POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${WWMI12_DXC_DIR}/dxcompiler.dll" "${WWMI12_DXC_DIR}/dxil.dll" "$<TARGET_FILE_DIR:wwmi12>")

add_executable(wwmi12_inject inject/inject.cpp)
target_compile_definitions(wwmi12_inject PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(wwmi12_inject PRIVATE /W4)
target_link_options(wwmi12_inject PRIVATE "/MANIFESTUAC:level='requireAdministrator'")

# The injector's ini writer, run on a copy of a file rather than the game's.
add_executable(test_ini tests/test_ini.cpp)
target_compile_definitions(test_ini PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

add_executable(test_hash tests/test_hash.cpp)
target_link_libraries(test_hash PRIVATE wwmi12_hash)
target_compile_definitions(test_hash PRIVATE WWMI12_TEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests")

add_executable(test_hashfix tests/test_hashfix.cpp)
target_link_libraries(test_hashfix PRIVATE wwmi12_hash)

# Renders with DX12 and checks the DLL end to end, without the game.
add_executable(smoketest tests/smoketest.cpp)
target_compile_definitions(smoketest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(smoketest PRIVATE wwmi12_hash d3d12 dxgi dxguid)
set(SMOKE_HLSL "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke.hlsl")
set(SMOKE_VS "${CMAKE_CURRENT_BINARY_DIR}/smoke_vs.cso")
set(SMOKE_PS "${CMAKE_CURRENT_BINARY_DIR}/smoke_ps.cso")
add_custom_command(OUTPUT "${SMOKE_VS}" "${SMOKE_PS}"
  COMMAND "${WWMI12_DXC_DIR}/dxc.exe" -nologo -T vs_6_0 -E VS "${SMOKE_HLSL}" -Fo "${SMOKE_VS}"
  COMMAND "${WWMI12_DXC_DIR}/dxc.exe" -nologo -T ps_6_0 -E PS "${SMOKE_HLSL}" -Fo "${SMOKE_PS}"
  DEPENDS "${SMOKE_HLSL}")
add_custom_target(smoke_shaders DEPENDS "${SMOKE_VS}" "${SMOKE_PS}")
add_dependencies(smoketest smoke_shaders)
target_compile_definitions(smoketest PRIVATE WWMI12_SMOKE_SHADERS="${CMAKE_CURRENT_BINARY_DIR}")
