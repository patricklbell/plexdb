include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/options.cmake)

# =============================================================================
# tcmalloc
#   The installed library, else its release built from source.
# @note linking it replaces malloc and operator new in the whole process
# =============================================================================
add_library(plexdb_support_tcmalloc INTERFACE)
add_library(plexdb::support::tcmalloc ALIAS plexdb_support_tcmalloc)

if(NOT PLEXDB_ENABLE_TCMALLOC)
  return()
endif()

if(NOT PLEXDB_BUILD_TCMALLOC)
  include(FindPkgConfig)
  pkg_check_modules(libtcmalloc QUIET IMPORTED_TARGET GLOBAL libtcmalloc_minimal>=2.15)
endif()

if(TARGET PkgConfig::libtcmalloc)
  target_link_libraries(plexdb_support_tcmalloc INTERFACE PkgConfig::libtcmalloc)
else()
  # @note without this its options go to the cache, where they also apply to our targets
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(BUILD_SHARED_LIBS OFF)
  set(BUILD_TESTING OFF)
  set(gperftools_build_minimal ON)
  set(gperftools_build_benchmark OFF)
  set(gperftools_sized_delete ON)

  include(FetchContent)
  FetchContent_Declare(
      gperftools
      GIT_REPOSITORY https://github.com/gperftools/gperftools.git
      GIT_TAG        gperftools-2.19.3
      GIT_SHALLOW    TRUE
      EXCLUDE_FROM_ALL
  )
  FetchContent_MakeAvailable(gperftools)
  target_include_directories(plexdb_support_tcmalloc SYSTEM INTERFACE ${gperftools_SOURCE_DIR}/src)
  target_link_libraries(plexdb_support_tcmalloc INTERFACE tcmalloc_minimal)
endif()
