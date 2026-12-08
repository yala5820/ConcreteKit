# Also check link-only edges of static archives. A passing link smoke test
# alone would miss an accidental library whose symbols nobody calls yet.
function(check_component_links target)
    foreach(property IN ITEMS LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
        get_target_property(links ${target} ${property})
        if(links)
            foreach(link IN LISTS links)
                string(REGEX REPLACE "^\\$<LINK_ONLY:([^>]+)>$" "\\1" dep "${link}")
                if(NOT dep IN_LIST ARGN)
                    message(FATAL_ERROR "${target} has a forbidden ${property} dependency: ${link}")
                endif()
            endforeach()
        endif()
    endforeach()
endfunction()

function(add_component_smoke component source)
    set(target ck_test_${component})
    add_executable(${target} ${source} support/ck_test_main.cpp)
    target_include_directories(${target} PRIVATE support)
    target_link_libraries(${target} PRIVATE ConcreteKit::${component})
    concrete_compiler_flags(${target})
    add_test(NAME smoke.${component} COMMAND ${target})
endfunction()

check_component_links(concrete_contracts)
check_component_links(concrete_api ConcreteKit::contracts)
check_component_links(concrete_runtime ConcreteKit::contracts Threads::Threads)
add_component_smoke(contracts contracts/version_test.cpp)
add_executable(ck_test_core
    contracts/primitives_test.cpp
    contracts/value_result_test.cpp
    contracts/task_test.cpp
    contracts/protocol_test.cpp
    support/ck_test_main.cpp)
target_include_directories(ck_test_core PRIVATE support)
target_link_libraries(ck_test_core PRIVATE ConcreteKit::contracts)
concrete_compiler_flags(ck_test_core)
add_test(NAME contracts.core COMMAND ck_test_core)

add_executable(ck_test_model
    contracts/model_types_test.cpp
    contracts/model_seam_test.cpp
    support/ck_test_main.cpp)
target_include_directories(ck_test_model PRIVATE support)
target_link_libraries(ck_test_model PRIVATE ConcreteKit::contracts)
concrete_compiler_flags(ck_test_model)
add_test(NAME contracts.model COMMAND ck_test_model)

add_component_smoke(api api/api_info_test.cpp)
add_component_smoke(runtime runtime/runtime_info_test.cpp)
if(CONCRETE_BUILD_RUNTIME_PIPELINE)
    check_component_links(concrete_runtime_pipeline ConcreteKit::contracts)
    add_component_smoke(runtime_pipeline runtime/pipeline_info_test.cpp)
endif()

find_package(Python3 3.7 REQUIRED COMPONENTS Interpreter)
add_test(NAME boundary.sdk COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/scripts/check_boundaries.py" --root "${PROJECT_SOURCE_DIR}")
add_test(NAME boundary.selftest COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/boundary/test_check_boundaries.py")
