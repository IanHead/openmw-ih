# Vendored subset of meshoptimizer (MIT), see README.md for provenance.
add_library(meshoptimizer STATIC
    src/allocator.cpp
    src/indexanalyzer.cpp
    src/overdrawoptimizer.cpp
    src/vcacheoptimizer.cpp
    src/vfetchoptimizer.cpp
)
target_include_directories(meshoptimizer SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(meshoptimizer PROPERTIES POSITION_INDEPENDENT_CODE ON)
