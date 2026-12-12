cmake_minimum_required(VERSION 3.16)

project(pqov
  LANGUAGES C
)

#[=========================================================[
   UOV post-quantum signatures, OV(256,119,45) with compressed
   public keys ("uov-Ip-pkc"), from https://github.com/pqov/pqov.
   The upstream sources are not in this tree: the Conan recipe in
   this directory delivers them, pinned by hash. See README.md.

   Two static libraries are built from the same sources:

     pqov_portable  plain 64-bit C, always built
     pqov_avx2      AVX2 + AES-NI, built on x86-64 only

   Each is compiled with its own pqov implementation namespace
   and its own shim prefix (pqov_portable_*, pqov_avx2_*), so
   both link into one binary. The caller picks one at run time
   from the CPU's features; they compute the same function.

   PQOV_HAVE_AVX2 and PQOV_HAVE_NEON are exported so the caller
   knows which symbol sets exist. NEON is not built: xahaud is
   only supported on x86-64, and other architectures get the
   portable variant.
#]=========================================================]

if(PROJECT_NAME STREQUAL CMAKE_PROJECT_NAME)
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/output/$<CONFIG>/lib")
endif()

if(NOT TARGET OpenSSL::Crypto)
  find_package(OpenSSL REQUIRED)
endif()

# Where upstream's src/ and utils/ are. The Conan package sets this through
# find_package; pass -DPQOV_UPSTREAM_DIR=<pqov checkout> to build without it.
if(NOT PQOV_UPSTREAM_DIR)
  find_package(pqov_upstream QUIET)
  if(NOT pqov_upstream_FOUND)
    message(FATAL_ERROR
      "pqov sources not found. Run\n"
      "  conan export external/pqov --user xahaud --channel stable\n"
      "and then `conan install` again.")
  endif()
  set(PQOV_UPSTREAM_DIR "${pqov_upstream_INCLUDE_DIR}")
endif()
if(NOT EXISTS "${PQOV_UPSTREAM_DIR}/src/ov.c")
  message(FATAL_ERROR "No pqov sources in PQOV_UPSTREAM_DIR=${PQOV_UPSTREAM_DIR}")
endif()

set(pqov_common_sources
  "${PQOV_UPSTREAM_DIR}/src/blas_matrix.c"
  "${PQOV_UPSTREAM_DIR}/src/gf16.c"
  "${PQOV_UPSTREAM_DIR}/src/ov.c"
  "${PQOV_UPSTREAM_DIR}/src/ov_keypair.c"
  "${PQOV_UPSTREAM_DIR}/src/ov_keypair_computation.c"
  "${PQOV_UPSTREAM_DIR}/src/ov_publicmap.c"
  "${PQOV_UPSTREAM_DIR}/src/parallel_matrix_op.c"
  "${PQOV_UPSTREAM_DIR}/src/ref/blas_matrix_ref.c"
  "${PQOV_UPSTREAM_DIR}/utils/utils_hash.c"
  "${PQOV_UPSTREAM_DIR}/utils/utils_prng.c"
  pqov_shim.c
)

# The parameter set and key format. These decide the test vectors; changing
# either is a new pq::KeyType, never an edit here.
set(pqov_param_definitions
  _OV256_119_45
  _OV_PKC
)

function(pqov_add_variant name)
  add_library(pqov_${name} STATIC ${ARGN})
  target_compile_definitions(pqov_${name} PRIVATE
    ${pqov_param_definitions}
    PQOV_SHIM_VARIANT=${name}
  )
  target_include_directories(pqov_${name} PRIVATE
    "${PQOV_UPSTREAM_DIR}/src"
    "${PQOV_UPSTREAM_DIR}/src/ref"
    "${PQOV_UPSTREAM_DIR}/src/amd64"
    "${PQOV_UPSTREAM_DIR}/utils"
  )
  set_target_properties(pqov_${name} PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON
    POSITION_INDEPENDENT_CODE ON
  )
  # Signature verification is on the transaction path. An unoptimised build
  # of this code is tens of times slower, so it is optimised in every
  # configuration, like a system library would be.
  #
  # Upstream reads and writes byte arrays through uint32_t and uint64_t
  # lvalues wherever the pointers are aligned (blas_u32.h, blas_u64.h).
  # Alignment does not make that defined, so the code is compiled with the
  # rule it breaks turned off, as the kernel and other such code are.
  if(NOT MSVC)
    target_compile_options(pqov_${name} PRIVATE -O3 -fno-strict-aliasing)
  endif()
  target_link_libraries(pqov_${name} PUBLIC OpenSSL::Crypto)
endfunction()

# Give the few upstream symbols that pqov does not namespace a prefix of
# their own, so nothing here can meet another library's symbol at link time.
function(pqov_rename_symbols name)
  foreach(symbol IN LISTS ARGN)
    target_compile_definitions(pqov_${name} PRIVATE
      ${symbol}=pqov_${name}_${symbol})
  endforeach()
endfunction()

# Plain C on 64-bit words. (gf16.c, in the common sources, holds the one
# global of the library. It is used only where the compiler has no inline
# assembly, and pqov namespaces it by implementation, so each variant has
# its own.)
pqov_add_variant(portable
  ${pqov_common_sources}
  "${PQOV_UPSTREAM_DIR}/utils/aes128_4r_ffs.c"
)
target_compile_definitions(pqov_portable PRIVATE _BLAS_UINT64_)
# Upstream leaves the bitsliced AES helpers outside its namespace.
pqov_rename_symbols(portable
  aes128_4r_encrypt_ffs
  aes128_4r_keyschedule_ffs_lut
  aes128_encrypt_ffs
  aes128_keyschedule_ffs_lut
)

set(pqov_have_avx2 0)
if(NOT MSVC AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  set(pqov_have_avx2 1)
  pqov_add_variant(avx2
    ${pqov_common_sources}
    "${PQOV_UPSTREAM_DIR}/src/ssse3/blas_matrix_sse.c"
    "${PQOV_UPSTREAM_DIR}/src/ssse3/gf16_tabs.c"
    "${PQOV_UPSTREAM_DIR}/src/avx2/blas_matrix_avx2.c"
    "${PQOV_UPSTREAM_DIR}/src/avx2/gf256_tabs.c"
    "${PQOV_UPSTREAM_DIR}/utils/x86aesni/x86aesni.c"
  )
  target_compile_definitions(pqov_avx2 PRIVATE
    _BLAS_AVX2_
    _MUL_WITH_MULTAB_
    _UTILS_AESNI_
  )
  target_include_directories(pqov_avx2 PRIVATE
    "${PQOV_UPSTREAM_DIR}/src/ssse3"
    "${PQOV_UPSTREAM_DIR}/src/avx2"
    "${PQOV_UPSTREAM_DIR}/utils/x86aesni"
  )
  # Upstream leaves the AES-NI helpers and two SSE products outside its
  # namespace.
  pqov_rename_symbols(avx2
    AES128_4R_CTR_Encrypt
    AES128_4R_Key_Expansion
    AES128_CTR_Encrypt
    AES128_Key_Expansion
    AES256_CTR_Encrypt
    AES256_Key_Expansion
    gf256mat_prod_multab_sse
    gf256mat_prod_sse
  )
  # Only these translation units may use AVX2. Nothing here runs unless the
  # caller has checked the CPU first.
  target_compile_options(pqov_avx2 PRIVATE -mavx2 -maes -mssse3)
endif()

add_library(pqov INTERFACE)
add_library(pqov::pqov ALIAS pqov)
target_compile_definitions(pqov INTERFACE
  PQOV_HAVE_AVX2=${pqov_have_avx2}
  PQOV_HAVE_NEON=0
)
if(pqov_have_avx2)
  target_link_libraries(pqov INTERFACE pqov_avx2)
endif()
target_link_libraries(pqov INTERFACE pqov_portable)

include(GNUInstallDirs)

set(pqov_install_targets pqov pqov_portable)
if(pqov_have_avx2)
  list(APPEND pqov_install_targets pqov_avx2)
endif()

install(
  TARGETS ${pqov_install_targets}
  EXPORT ${PROJECT_NAME}-exports
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
)
install(
  EXPORT ${PROJECT_NAME}-exports
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}"
  FILE ${PROJECT_NAME}-targets.cmake
  NAMESPACE ${PROJECT_NAME}::
)

#[=========================================================[
   Self test. Built on request (-Dpqov_tests=ON), or when this
   directory is configured on its own.
#]=========================================================]
option(pqov_tests "Build the pqov shim self test" OFF)
if(pqov_tests OR PROJECT_NAME STREQUAL CMAKE_PROJECT_NAME)
  enable_testing()
  add_executable(pqov_selftest test/pqov_selftest.c)
  target_link_libraries(pqov_selftest PRIVATE pqov)
  add_test(NAME pqov_selftest COMMAND pqov_selftest)
endif()
