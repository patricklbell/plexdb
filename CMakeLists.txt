cmake_minimum_required(VERSION 3.28)

project(plexdb)

add_subdirectory(support)
add_subdirectory(core)
add_subdirectory(cql)
add_subdirectory(keyvalue)
add_subdirectory(tools/inspect EXCLUDE_FROM_ALL)
