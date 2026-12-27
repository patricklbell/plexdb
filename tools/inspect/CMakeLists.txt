add_executable(plexdb_inspect main.cpp)

target_compile_features(plexdb_inspect PRIVATE cxx_std_23)

target_link_libraries(plexdb_inspect
    PRIVATE
        plexdb::compiler_config
        plexdb::core::macros
        plexdb::cql
        plexdb::keyvalue
)
