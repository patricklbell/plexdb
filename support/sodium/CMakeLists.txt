cmake_minimum_required(VERSION 3.28)

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/options.cmake)

# =============================================================================
# libsodium
#   The installed library, else its release built from source. Used as is through <sodium.h>.
# =============================================================================
add_library(plexdb_support_sodium INTERFACE)
add_library(plexdb::support::sodium ALIAS plexdb_support_sodium)

if(NOT PLEXDB_BUILD_SODIUM)
  include(FindPkgConfig)
  pkg_check_modules(libsodium QUIET IMPORTED_TARGET GLOBAL libsodium>=1.0.18)
endif()

if(TARGET PkgConfig::libsodium)
  target_link_libraries(plexdb_support_sodium INTERFACE PkgConfig::libsodium)
else()
  include(ExternalProject)
  set(SODIUM_PREFIX ${CMAKE_CURRENT_BINARY_DIR}/libsodium)
  ExternalProject_Add(libsodium_build
      URL               https://download.libsodium.org/libsodium/releases/libsodium-1.0.20.tar.gz
      URL_HASH          SHA256=ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19
      PREFIX            ${SODIUM_PREFIX}
      CONFIGURE_COMMAND ${CMAKE_COMMAND} -E env CC=${CMAKE_C_COMPILER}
                        <SOURCE_DIR>/configure --prefix=<INSTALL_DIR> --libdir=<INSTALL_DIR>/lib
                        --disable-shared --enable-static --with-pic
      BUILD_COMMAND     make -j4
      INSTALL_COMMAND   make install
      BUILD_BYPRODUCTS  ${SODIUM_PREFIX}/lib/libsodium.a
      LOG_CONFIGURE     ON
      LOG_BUILD         ON
      LOG_INSTALL       ON
  )
  # @note an imported include directory must exist when the project is configured
  file(MAKE_DIRECTORY ${SODIUM_PREFIX}/include)
  add_library(libsodium_static STATIC IMPORTED GLOBAL)
  set_target_properties(libsodium_static PROPERTIES
      IMPORTED_LOCATION             ${SODIUM_PREFIX}/lib/libsodium.a
      INTERFACE_INCLUDE_DIRECTORIES ${SODIUM_PREFIX}/include
  )
  add_dependencies(libsodium_static libsodium_build)
  add_dependencies(plexdb_support_sodium libsodium_build)
  target_link_libraries(plexdb_support_sodium INTERFACE libsodium_static)
endif()
