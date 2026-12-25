cmake_minimum_required(VERSION 3.28)

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/compiler_config.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/options.cmake)

# =============================================================================
# Library
#   Without PLEXDB_ENABLE_TLS neither OpenSSL's headers nor its libraries are needed.
# =============================================================================
add_library(plexdb_support_openssl)
add_library(plexdb::support::openssl ALIAS plexdb_support_openssl)

target_compile_features(plexdb_support_openssl PUBLIC cxx_std_23)

target_sources(plexdb_support_openssl
    PUBLIC
        FILE_SET CXX_MODULES TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            tls.cppm
    PRIVATE
        $<IF:$<BOOL:${PLEXDB_ENABLE_TLS}>,tls.cpp,tls_disabled.cpp>
)

target_link_libraries(plexdb_support_openssl
    PRIVATE
        plexdb::compiler_config
        plexdb::core::macros
        plexdb::core
)

if(PLEXDB_ENABLE_TLS)
  find_package(OpenSSL 3.0 REQUIRED GLOBAL)
  target_link_libraries(plexdb_support_openssl PRIVATE OpenSSL::SSL)
endif()
