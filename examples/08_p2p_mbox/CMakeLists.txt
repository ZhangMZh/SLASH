# ##################################################################################################
#  The MIT License (MIT)
#  Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
# ##################################################################################################

cmake_minimum_required(VERSION 3.20)
project(08_p2p_mbox LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(SLASH_USE_REPO "Build against the local repo tree instead of installed packages" ON)
option(SLASH_ENABLE_HW_TARGETS "Configure Vivado/Vitis HLS and VBIN targets" OFF)
option(USE_HIP "Build peer GPU P2P benchmark with ROCm HIP" OFF)
option(USE_CUDA "Build peer GPU P2P benchmark with CUDA" OFF)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." REALPATH)

if(SLASH_USE_REPO)
  if(NOT TARGET slash)
    add_subdirectory(${REPO_ROOT}/driver/libslash ${CMAKE_CURRENT_BINARY_DIR}/libslash)
  endif()
  set(_SLASH_LIBS slash)
else()
  find_package(slash REQUIRED CONFIG)
  set(_SLASH_LIBS slash::slash)
endif()

if(SLASH_ENABLE_HW_TARGETS)
  list(APPEND CMAKE_MODULE_PATH "${REPO_ROOT}/cmake")
  include(SlashTools)

  set(DEVICE "xcv80-lsva4737-2MHP-e-S" CACHE STRING "Target device")
  build_hls_dir(
    TARGET      hls
    ROOT        "${CMAKE_CURRENT_SOURCE_DIR}/hls"
    DEVICE      "${DEVICE}"
    KERNELS     p2p_mbox_loopback
    OUT_KERNELS _KERNELS
  )

  set(CFG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/config.cfg")
  add_vbin(TARGET "p2p_mbox_hw"  PLATFORM "hw"  CFG "${CFG_FILE}" KERNELS ${_KERNELS})
  add_vbin(TARGET "p2p_mbox_sim" PLATFORM "sim" CFG "${CFG_FILE}" KERNELS ${_KERNELS})
endif()

find_package(Threads REQUIRED)

add_executable(${PROJECT_NAME} 08_p2p_mbox.cpp)
target_link_libraries(${PROJECT_NAME} PRIVATE ${_SLASH_LIBS} Threads::Threads)

if(USE_HIP)
  find_package(hip REQUIRED)
  set_source_files_properties(08_p2p_mbox.cpp PROPERTIES LANGUAGE HIP)
  enable_language(HIP)
  target_compile_definitions(${PROJECT_NAME} PRIVATE USE_HIP=1)
  target_link_libraries(${PROJECT_NAME} PRIVATE hip::device)
elseif(USE_CUDA)
  enable_language(CUDA)
  set_source_files_properties(08_p2p_mbox.cpp PROPERTIES LANGUAGE CUDA)
  target_compile_definitions(${PROJECT_NAME} PRIVATE USE_CUDA=1)
endif()
