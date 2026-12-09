cmake_minimum_required(VERSION 3.20)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(MinimalAgent LANGUAGES CXX)
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT TARGET ConcreteKit::agent_runtime)
    find_package(ConcreteKit 0.1.0 REQUIRED CONFIG)
endif()

add_library(minimal_agent_composition STATIC minimal_agent.cpp dispatcher.cpp)
target_include_directories(minimal_agent_composition PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(minimal_agent_composition PUBLIC
    ConcreteKit::agent_runtime ConcreteKit::governance ConcreteKit::tools
    ConcreteKit::session ConcreteKit::context ConcreteKit::resource
    ConcreteKit::model ConcreteKit::routing ConcreteKit::decision)
if(COMMAND concrete_compiler_flags)
    concrete_compiler_flags(minimal_agent_composition)
endif()

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR OR CONCRETE_BUILD_EXAMPLES)
    add_executable(concrete_minimal_agent main.cpp)
    target_link_libraries(concrete_minimal_agent PRIVATE minimal_agent_composition)
    if(COMMAND concrete_compiler_flags)
        concrete_compiler_flags(concrete_minimal_agent)
    endif()
endif()
