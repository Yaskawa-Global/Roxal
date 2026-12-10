
# Minimum version
cmake_minimum_required(VERSION 3.10)

# This CMakeLists was originally used to build the dataflow engine as a
# standalone test application.  When included from the main Roxal build we
# simply create a library that can be linked against.

project(dataflow LANGUAGES CXX C)

enable_testing()

#find_package( Protobuf REQUIRED CONFIG )
#find_package( gRPC CONFIG REQUIRED )


# Add the source files

set(DATAFLOW_SOURCES
    Signal.cpp
    FuncNode.cpp
    DataflowEngine.cpp
)

# include the project root directory
include_directories(${roxal_SOURCE_DIR})

# Build the library containing the engine implementation
add_library(dataflow ${DATAFLOW_SOURCES})

target_link_libraries(dataflow
    PUBLIC
        pthread
        # Signal.cpp / DataflowEngine.cpp / FuncNode.cpp include compiler/Object.h
        # and compiler/Thread.h, so this target MUST see the same ABI defines as
        # roxalcore -- without them it compiled ActorInstance and Thread without
        # their ROXAL_COMPUTE_SERVER members, an ODR violation -Wodr reports at
        # LTO link time.  See the roxal_abi target in the top-level CMakeLists.
        roxal_abi
)


# Set compile options based on the build type
target_compile_options(dataflow PRIVATE
    $<$<CONFIG:DEBUG>:-fPIC -Wno-attributes -Werror=return-type -g -fmax-errors=1>
    $<$<CONFIG:RELEASE>:-O3>
)

# Set compile definitions based on the build type
target_compile_definitions(dataflow PRIVATE
    $<$<CONFIG:DEBUG>:DEBUG_BUILD>
)
