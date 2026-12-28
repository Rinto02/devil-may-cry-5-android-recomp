cmake_minimum_required(VERSION 3.22)
project(dmc5rt CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_library(dmc5rt STATIC
  src/log.cpp
  src/guest.cpp
  src/win32_shim.cpp
  src/msvcp_shim.cpp
  src/win32_window.cpp
  src/shim_batch3.cpp
  src/shim_batch4.cpp
  src/win32_raw_input.cpp
  src/dx11_vulkan.cpp
  src/input.cpp
  src/audio.cpp
  src/save.cpp
  src/gen_loader.cpp
  src/vulkan_clear.cpp
  src/prepare.cpp
)
target_include_directories(dmc5rt PUBLIC include)
# COM bridge dlopens DXVK (Step 4); dl is in libc on Android/bionic
# and modern glibc, CMAKE_DL_LIBS covers older toolchains.
target_link_libraries(dmc5rt PUBLIC ${CMAKE_DL_LIBS})
if(ANDROID)
  # No -laaudio: audio.cpp dlsyms libaaudio.so (API 26+) so the
  # same source compiles/links at Termux's lower default API level.
  target_link_libraries(dmc5rt PUBLIC log android)
endif()
