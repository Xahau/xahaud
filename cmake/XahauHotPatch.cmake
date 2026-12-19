#[===================================================================[
   Hot patch layout (featureHotPatch).

   -Dhotpatch=ON builds an xahaud that can be hot patched:

     * every function starts with a five byte pad
       (-fpatchable-function-entry=5),
     * each part of the code base is linked at a fixed offset in the
       image (cmake/hotpatch.lds.in),
     * the hot patch core is linked into a region of its own, with no
       pads, and is the only code that runs while a patch is written.

   x86-64 Linux only, GNU ld only. Regions are assigned by the path of
   each object file, which a unity build does not preserve, so it needs
   -Dunity=OFF.

   Third party code is only patchable if it was itself compiled with
   -fpatchable-function-entry=5 (add it to the compiler flags of the
   Conan profile). It lands after the last region either way.

   Two binaries have the same ImageID, and can use the same patches, only
   if they are bit for bit the same build.
#]===================================================================]

option(hotpatch "Lay xahaud out so that it can be hot patched" OFF)

# The layout. Changing any of this changes every ImageID.
set(HOTPATCH_ORIGIN      "0x02000000")
set(HOTPATCH_REGION_SIZE "0x02000000")
set(HOTPATCH_ARENA_SIZE  "0x04000000")

# name | where its objects come from. "libxrpl:" directories are under
# src/libxrpl, "xrpld:" directories under src/xrpld. Order is address
# order, and an object goes to the first region that claims it.
set(HOTPATCH_REGIONS
  "basics|libxrpl:basics,beast,json,crypto"
  "protocol|libxrpl:protocol,resource,server,hook"
  "shamap|xrpld:shamap,nodestore"
  "ledger|xrpld:ledger,app/ledger"
  "tx|xrpld:app/tx,app/paths,conditions"
  "hook|xrpld:app/hook"
  "consensus|xrpld:consensus,app/consensus"
  "overlay|xrpld:overlay,peerfinder,net"
  "rpc|xrpld:rpc"
  "app|xrpld:app/main,app/misc,app/rdb,core,perflog"
)

if(NOT hotpatch)
  return()
endif()

if(NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
        CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$"))
  message(FATAL_ERROR "hotpatch=ON is only supported on x86-64 Linux")
endif()
if(NOT (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR
        CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
  message(FATAL_ERROR "hotpatch=ON needs GCC or Clang")
endif()
if(unity)
  message(FATAL_ERROR
    "hotpatch=ON needs -Dunity=OFF: regions are assigned by object file path")
endif()
if(coverage OR san)
  message(FATAL_ERROR
    "hotpatch=ON cannot be combined with coverage or sanitizer builds")
endif()

# The offsets in the linker script are offsets from the image base only
# if the image is position independent.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

target_compile_definitions(opts INTERFACE XAHAU_HOTPATCH=1)
target_compile_options(opts INTERFACE -fpatchable-function-entry=5)

# The core: no pads, and nothing the compiler might turn into a call to
# code outside its own region.
set(hotpatch_core_options
  -fpatchable-function-entry=0 -fno-builtin -fno-stack-protector)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  list(APPEND hotpatch_core_options -fno-tree-loop-distribute-patterns)
endif()
set_source_files_properties(
  "${CMAKE_CURRENT_LIST_DIR}/../src/xrpld/app/misc/detail/HotPatchCore.cpp"
  PROPERTIES
    COMPILE_OPTIONS "${hotpatch_core_options}"
    SKIP_UNITY_BUILD_INCLUSION ON)

# Write the linker script.
set(HP_ORIGIN "${HOTPATCH_ORIGIN}")
set(HP_REGION_SIZE "${HOTPATCH_REGION_SIZE}")
set(HP_ARENA_SIZE "${HOTPATCH_ARENA_SIZE}")
set(HP_REGIONS "")
set(HP_ASSERTS "")
set(hp_index 0)
foreach(region IN LISTS HOTPATCH_REGIONS)
  math(EXPR hp_index "${hp_index} + 1")
  string(REPLACE "|" ";" parts "${region}")
  list(GET parts 0 name)
  list(GET parts 1 sources)
  string(REPLACE ":" ";" sources "${sources}")
  list(GET sources 0 kind)
  list(GET sources 1 dirs)
  string(REPLACE "," ";" dirs "${dirs}")

  string(APPEND HP_REGIONS
    "  .hp.${name} (${HP_ORIGIN} + ${hp_index} * ${HP_REGION_SIZE}) :\n  {\n")
  foreach(dir IN LISTS dirs)
    if(kind STREQUAL "xrpld")
      # objects of the executable keep their path
      string(APPEND HP_REGIONS
        "    *src/xrpld/${dir}/*(.text .text.*)\n")
    else()
      # members of libxrpl.a are known by file name alone
      file(GLOB_RECURSE members CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/libxrpl/${dir}/*.cpp")
      foreach(member IN LISTS members)
        get_filename_component(member "${member}" NAME)
        string(APPEND HP_REGIONS
          "    *libxrpl.a:${member}.o(.text .text.*)\n")
      endforeach()
    endif()
  endforeach()
  string(APPEND HP_REGIONS "  }\n")
  string(APPEND HP_ASSERTS
    "ASSERT(SIZEOF(.hp.${name}) <= ${HP_REGION_SIZE}, \"hotpatch: region ${name} is full\")\n")
endforeach()

set(HOTPATCH_LINKER_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/hotpatch.lds")
configure_file(
  "${CMAKE_CURRENT_LIST_DIR}/hotpatch.lds.in"
  "${HOTPATCH_LINKER_SCRIPT}"
  @ONLY)

# Call once the target exists.
function(xahau_hotpatch_link target)
  target_link_options(${target} PRIVATE
    -pie
    -fuse-ld=bfd
    "LINKER:-T,${HOTPATCH_LINKER_SCRIPT}")
  set_property(TARGET ${target} APPEND PROPERTY
    LINK_DEPENDS "${HOTPATCH_LINKER_SCRIPT}")
endfunction()
