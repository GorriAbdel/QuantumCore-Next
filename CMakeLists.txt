cmake_minimum_required(VERSION 3.24)
project(quantum_core_next LANGUAGES C CXX RC)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

set(DEPS "${CMAKE_SOURCE_DIR}/deps")

add_library(minhook STATIC
  ${DEPS}/minhook/src/buffer.c
  ${DEPS}/minhook/src/hook.c
  ${DEPS}/minhook/src/trampoline.c
  ${DEPS}/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${DEPS}/minhook/include)

add_library(qcn SHARED
  src/addon.cpp
  src/dx12_util.cpp
  src/graph.cpp
  src/hooks.cpp
  src/log.cpp
  src/ngx_nr.cpp
  src/settings.cpp
  src/ui.cpp
  src/version.rc)

set_target_properties(qcn PROPERTIES OUTPUT_NAME "QuantumCoreNext" SUFFIX ".addon64")
target_include_directories(qcn PRIVATE
  src
  ${DEPS}/reshade/include
  ${DEPS}/reshade/deps/imgui
  ${DEPS}/dlss/include)

if(DEFINED QCN_BUILD_NUMBER)
  target_compile_definitions(qcn PRIVATE QCN_BUILD_NUMBER=${QCN_BUILD_NUMBER})
endif()

target_compile_definitions(qcn PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(qcn PRIVATE /W4 /permissive- /utf-8 /EHsc)
target_link_libraries(qcn PRIVATE minhook d3d12 dxgi version)
