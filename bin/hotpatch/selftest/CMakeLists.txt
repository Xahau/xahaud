# Self test for the hot patch core. See run.sh.
cmake_minimum_required(VERSION 3.16)
project(hotpatch_selftest CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(repo "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
list(APPEND CMAKE_MODULE_PATH "${repo}/cmake")

# What XahauHotPatch.cmake expects of the xahaud build.
set(hotpatch ON CACHE BOOL "" FORCE)
set(unity OFF)
add_library(opts INTERFACE)
include(XahauHotPatch)

# Named and laid out as in xahaud, so that the generated linker script
# sorts these files into regions the way it sorts the real ones.
add_library(xrpl.libxrpl STATIC src/libxrpl/protocol/p.cpp)
set_target_properties(xrpl.libxrpl PROPERTIES OUTPUT_NAME xrpl)
target_link_libraries(xrpl.libxrpl PUBLIC opts)
target_include_directories(xrpl.libxrpl PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}" "${repo}/include" "${repo}/src")

add_executable(rippled
  main.cpp
  src/xrpld/app/tx/detail/tx.cpp
  src/xrpld/rpc/handlers/rpc.cpp
  "${repo}/src/xrpld/app/misc/detail/HotPatchCore.cpp")
find_package(OpenSSL REQUIRED)
target_link_libraries(rippled
  opts xrpl.libxrpl OpenSSL::Crypto pthread -static-libstdc++ -static-libgcc)
target_compile_options(rippled PRIVATE -Wno-deprecated-declarations)
xahau_hotpatch_link(rippled)
