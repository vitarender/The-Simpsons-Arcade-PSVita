# The Simpsons Arcade for PS Vita (unofficial port of the iOS game 1.1.43).
# Requires the soft-float VitaSDK (vitasdk-softfp): iOS armv6 passes floats in
# core registers.
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to the vitasdk-softfp SDK")
  endif()
endif()

project(simpsons C ASM)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "The Simpsons Arcade")
set(VITA_TITLEID  "SMPA00001")
set(VITA_VERSION  "01.20")

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -g0 -Wall -fsigned-char -fno-fast-math -mcpu=cortex-a9 -mtune=cortex-a9 -ffunction-sections -fdata-sections")
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")

# vita.cmake splits the packing arguments on spaces: the build directory must
# not contain any, and sce_sys is packed from a copy inside it.
if(CMAKE_BINARY_DIR MATCHES " ")
  message(FATAL_ERROR "The build directory must not contain spaces: ${CMAKE_BINARY_DIR}")
endif()
file(GLOB_RECURSE SCE_SYS_FILES ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/*)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SCE_SYS_FILES})
file(COPY sce_sys DESTINATION ${CMAKE_BINARY_DIR})
set(SYS ${CMAKE_BINARY_DIR}/sce_sys)

# 365 MiB of main memory instead of 256 (budget in src/main.c)
if(NOT VITA_MKSFOEX_FLAGS MATCHES "ATTRIBUTE2=12")
  set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12" CACHE STRING "vita-mksfoex flags" FORCE)
endif()

# Import table and HLE classes: one stub per imported symbol and HLE method
# from every .def file (tools/gen_imports.py).
find_package(Python3 REQUIRED COMPONENTS Interpreter)
# re/: imports.txt and relocs.bin (symbol names and offsets only, no game code)
set(RE ${CMAKE_CURRENT_SOURCE_DIR}/re)
file(GLOB_RECURSE DEF_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.def)
list(SORT DEF_FILES)
add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/imports_gen.c ${CMAKE_BINARY_DIR}/imports_gen.S
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_imports.py
          ${RE}/imports.txt ${CMAKE_BINARY_DIR}/imports_gen.c ${CMAKE_BINARY_DIR}/imports_gen.S ${DEF_FILES}
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_imports.py ${DEF_FILES} ${RE}/imports.txt
  COMMENT "Generating the import table and the HLE classes")

# Offline relocation table for the non-PIE executable (tools/reloc_scan.py, macho.c)
add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/relocs_gen.c
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/bin2c.py
          ${RE}/relocs.bin ${CMAKE_BINARY_DIR}/relocs_gen.c reloc_table
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/bin2c.py ${RE}/relocs.bin
  COMMENT "Embedding the relocation table")

# HLE modules
file(GLOB_RECURSE HLE_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/src/sys/*.c ${CMAKE_CURRENT_SOURCE_DIR}/src/sys/*.S
  ${CMAKE_CURRENT_SOURCE_DIR}/src/objc/*.c ${CMAKE_CURRENT_SOURCE_DIR}/src/objc/*.S
  ${CMAKE_CURRENT_SOURCE_DIR}/src/foundation/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/uikit/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/cg/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/gl/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/audio/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/img/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/fs/*.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/services/*.c)
list(SORT HLE_SOURCES)

add_executable(${PROJECT_NAME}
  src/main.c
  src/macho.c
  src/ipa.c
  src/imports.c
  src/abi.S
  src/platform/log.c
  src/platform/gfx.c
  src/platform/font.c
  src/platform/input.c
  src/platform/video.c
  ${HLE_SOURCES}
  ${CMAKE_BINARY_DIR}/imports_gen.c
  ${CMAKE_BINARY_DIR}/imports_gen.S
  ${CMAKE_BINARY_DIR}/relocs_gen.c
)

# Recompile main.c on every build so the build timestamp stays current
add_custom_target(touch_build_stamp ALL
  COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_BINARY_DIR}/build_stamp.txt
  BYPRODUCTS ${CMAKE_BINARY_DIR}/build_stamp.txt)
set_source_files_properties(src/main.c PROPERTIES OBJECT_DEPENDS ${CMAKE_BINARY_DIR}/build_stamp.txt)
add_dependencies(${PROJECT_NAME} touch_build_stamp)

target_include_directories(${PROJECT_NAME} PRIVATE src src/platform src/objc third_party)
set_source_files_properties(src/platform/gfx.c PROPERTIES COMPILE_FLAGS "-Wno-unused-function")
set_source_files_properties(${CMAKE_BINARY_DIR}/imports_gen.c PROPERTIES COMPILE_FLAGS "-Wno-unused-function -O1")
set_source_files_properties(
  src/img/png.c
  src/gl/gles.c
  src/audio/decoder.c
  src/macho.c
  src/objc/runtime.c
  PROPERTIES COMPILE_FLAGS "-O3 -mfpu=neon"
)

if(NOT DEFINED VITARENDER_DIR)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../Vitarender-public/CMakeLists.txt")
    set(VITARENDER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Vitarender-public" CACHE PATH "Path to VitaRender")
  else()
    set(VITARENDER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Vitarender" CACHE PATH "Path to VitaRender")
  endif()
endif()
set(VITARENDER_BUILD_DEMO OFF CACHE BOOL "" FORCE)
set(VITARENDER_DEV_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory("${VITARENDER_DIR}" "${CMAKE_BINARY_DIR}/VitaRender")

target_link_options(${PROJECT_NAME} PRIVATE -Wl,--gc-sections)
target_link_libraries(${PROJECT_NAME}
  VitaRender
  SceKernelDmacMgr_stub SceAppMgr_stub
  kubridge_stub_weak SceVshBridge_stub
  z m
  SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub SceGxm_stub ScePower_stub
  SceAppUtil_stub SceCommonDialog_stub ScePvf_stub SceSysmodule_stub SceIofilemgr_stub
  SceAvPlayer_stub
)
vren_enable_input_intercept(${PROJECT_NAME})

# kubridge memory blocks require an unsafe eboot
vita_create_self(eboot.bin ${PROJECT_NAME} UNSAFE)

vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${SYS}/icon0.png sce_sys/icon0.png
  FILE ${SYS}/pic0.png sce_sys/pic0.png
  FILE ${SYS}/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE ${SYS}/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE ${SYS}/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
)
