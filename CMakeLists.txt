cmake_minimum_required(VERSION 3.16)

option(DUST_HOST_TEST "Build host unit test for Mach-O loader and dyld relocator" OFF)

if(DUST_HOST_TEST)
  project(dust_loader_test C)

  set(CMAKE_C_STANDARD 11)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wno-unused-parameter -O2 -g")

  add_executable(dust_loader_test
    src/loader/host_test_main.c
    src/loader/macho_loader.c
    src/loader/dyld_resolver.c
  )

  target_compile_definitions(dust_loader_test PRIVATE DUST_HOST_TEST=1)
  target_include_directories(dust_loader_test PRIVATE
    ${CMAKE_SOURCE_DIR}/src
  )
else()
  if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VITASDK})
      set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain")
    else()
      message(FATAL_ERROR "VITASDK environment variable is not set")
    endif()
  endif()

  project(dust_vita C CXX ASM)
  include("${VITASDK}/share/vita.cmake" REQUIRED)

  set(VITA_APP_NAME "Dust: An Elysian Tail")
  set(VITA_TITLEID  "DUST00001")
  set(VITA_VERSION  "01.00")
  set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12 -s STITLE=Dust")

  add_definitions(
    -D_GNU_SOURCE
    -D__POSIX_VISIBLE=999999
    -DDATA_PATH="ux0:data/dust/"
  )

  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -ffixed-r9 -ffunction-sections -fdata-sections -std=gnu11 -O3 -fno-tree-vectorize -g -Wall -Wno-unused-function -Wno-unused-parameter -Wno-pointer-sign -Wno-incompatible-pointer-types")
  set(CMAKE_ASM_FLAGS "${CMAKE_ASM_FLAGS} -marm -march=armv7-a")
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-q,--wrap,memcpy,--wrap,memset -Wl,--gc-sections -Wl,--defsym=__sce_headroom=0x10000")

  add_executable(${PROJECT_NAME}
    src/main.c
    src/loader/macho_loader.c
    src/loader/dyld_resolver.c
    src/loader/abi_bridge.S
    src/objc/objc_runtime.c
    src/objc/foundation_shim.c
    src/objc/uikit_shim.c
    src/reimpl/logger.c
    src/reimpl/mem_profiler.c
    src/reimpl/mach_gc_shim.c
    src/reimpl/posix_darwin.c
    src/reimpl/crypto_shim.c
    src/reimpl/gles2_vita.c
    src/reimpl/openal_vita.c
    src/reimpl/input_mfi.c
    src/reimpl/video_avplayer.c
  )

  target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/third_party/kubridge
  )

  target_link_libraries(${PROJECT_NAME}
    vitaGL
    "${CMAKE_SOURCE_DIR}/third_party/kubridge/libkubridge_stub_weak.a"
    vitashark
    SceShaccCgExt
    mathneon
    z
    -Wl,--whole-archive pthread -Wl,--no-whole-archive
    SceDisplay_stub
    SceCtrl_stub
    SceTouch_stub
    SceAudio_stub
    SceAvPlayer_stub
    SceGxm_stub
    SceSysmodule_stub
    ScePower_stub
    SceCommonDialog_stub
    SceAppMgr_stub
    SceAppUtil_stub
    SceRtc_stub
    SceSysmem_stub
    SceKernelThreadMgr_stub
    SceIofilemgr_stub
    SceProcessmgr_stub
    SceLibKernel_stub
    SceKernelDmacMgr_stub
    SceShaccCg_stub_weak
    taihen_stub
    stdc++
    m
  )

  vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME} UNSAFE NOASLR)
  vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} ${PROJECT_NAME}.self
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
    FILE sce_sys/icon0.png sce_sys/icon0.png
    FILE sce_sys/pic0.png sce_sys/pic0.png
    FILE sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
    FILE sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
    FILE sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  )
endif()
