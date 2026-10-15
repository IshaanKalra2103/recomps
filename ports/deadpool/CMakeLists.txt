cmake_minimum_required(VERSION 3.24)
project(DeadpoolRecomp LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_DEPLOYMENT_TARGET 13.3)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Generated code: the recompiled guest modules (run tools/recompile.py first).
file(GLOB GENERATED_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/generated/*/fn_*.cpp
  ${CMAKE_SOURCE_DIR}/generated/*/big_*.cpp
  ${CMAKE_SOURCE_DIR}/generated/*/huge_*.cpp
  ${CMAKE_SOURCE_DIR}/generated/*/table.cpp
  ${CMAKE_SOURCE_DIR}/generated/hle_stubs.cpp)
add_library(guest OBJECT ${GENERATED_SOURCES})
target_include_directories(guest PRIVATE runtime/include generated)
# -O2 matters: flag capture/locals rely on clang's SSA cleanup. No debug info keeps it fast.
target_compile_options(guest PRIVATE -O2 -gline-tables-only -w -fwrapv -fno-strict-aliasing -mcpu=apple-m1)
file(GLOB BIG_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/*/big_*.cpp)
file(GLOB HUGE_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/*/huge_*.cpp)
set_source_files_properties(${BIG_SOURCES} PROPERTIES COMPILE_OPTIONS "-O1")
set_source_files_properties(${HUGE_SOURCES} PROPERTIES COMPILE_OPTIONS "-O0")

file(GLOB RUNTIME_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/runtime/src/*.cpp
  ${CMAKE_SOURCE_DIR}/runtime/src/*.mm
  ${CMAKE_SOURCE_DIR}/runtime/src/hle/*.cpp
  ${CMAKE_SOURCE_DIR}/runtime/src/hle/*.mm
  ${CMAKE_SOURCE_DIR}/runtime/src/d3d9/*.cpp
  ${CMAKE_SOURCE_DIR}/runtime/src/d3d9/*.mm)
add_executable(DeadpoolRecomp ${RUNTIME_SOURCES} $<TARGET_OBJECTS:guest>)
target_include_directories(DeadpoolRecomp PRIVATE runtime/include runtime/src generated)
target_compile_options(DeadpoolRecomp PRIVATE -Wall -Wno-unused-function -Wno-unused-variable -fwrapv
  $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)

find_package(SDL3 REQUIRED CONFIG)
target_link_libraries(DeadpoolRecomp PRIVATE SDL3::SDL3
  "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreAudio" "-framework AudioToolbox" "-framework ImageIO" "-framework CoreGraphics" "-framework AppKit" "-framework MetalFX")
