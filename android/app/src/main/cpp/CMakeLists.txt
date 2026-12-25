cmake_minimum_required(VERSION 3.22)
project(dmc5recomp_shell CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Repo root is five levels up: android/app/src/main/cpp -> repo root.
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)

# Existing host/Android runtime (log, guest, shims, input, ...). Its
# CMakeLists links `log` + `android` publicly when ANDROID is set.
add_subdirectory("${REPO_ROOT}/runtime" "${CMAKE_CURRENT_BINARY_DIR}/dmc5rt")

add_library(dmc5recomp_shell SHARED
  native_main.cpp
  # Host-tested clear/present accounting; not yet in runtime/CMakeLists,
  # so it is compiled into the shell directly.
  "${REPO_ROOT}/runtime/src/vulkan_clear.cpp"
)
target_include_directories(dmc5recomp_shell PRIVATE "${REPO_ROOT}/runtime/include")
# vulkan: NDK sysroot libvulkan.so (loader stub; real driver at runtime).
target_link_libraries(dmc5recomp_shell PRIVATE dmc5rt android log vulkan)
