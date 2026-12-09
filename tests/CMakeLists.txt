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
check_component_links(concrete_governance ConcreteKit::contracts)
check_component_links(concrete_tools ConcreteKit::contracts ConcreteKit::governance Threads::Threads)
check_component_links(concrete_session ConcreteKit::contracts Threads::Threads)
check_component_links(concrete_context ConcreteKit::contracts)
check_component_links(concrete_resource ConcreteKit::contracts Threads::Threads)
check_component_links(concrete_model ConcreteKit::contracts Threads::Threads)
check_component_links(concrete_routing ConcreteKit::contracts)
check_component_links(concrete_decision ConcreteKit::contracts Threads::Threads)
check_component_links(concrete_api ConcreteKit::contracts)
check_component_links(concrete_runtime ConcreteKit::contracts Threads::Threads)
add_component_smoke(contracts contracts/version_test.cpp)
function(add_contract_test suite)
    set(target ck_test_${suite})
    add_executable(${target} ${ARGN} support/ck_test_main.cpp)
    target_include_directories(${target} PRIVATE support)
    target_link_libraries(${target} PRIVATE ConcreteKit::contracts)
    concrete_compiler_flags(${target})
    add_test(NAME contracts.${suite} COMMAND ${target})
endfunction()

add_contract_test(core
    contracts/primitives_test.cpp
    contracts/value_result_test.cpp
    contracts/task_test.cpp
    contracts/protocol_test.cpp)
add_contract_test(model
    contracts/model_types_test.cpp
    contracts/model_seam_test.cpp)
add_contract_test(tool contracts/tool_test.cpp)
add_contract_test(session_context contracts/session_test.cpp contracts/context_test.cpp)
add_contract_test(decision contracts/decision_test.cpp)
add_contract_test(resource contracts/resource_test.cpp)
add_contract_test(data_telemetry contracts/data_telemetry_test.cpp)

function(add_api_test target suite source)
    add_executable(${target} ${source} support/ck_test_main.cpp)
    target_include_directories(${target} PRIVATE support)
    target_link_libraries(${target} PRIVATE ConcreteKit::api)
    concrete_compiler_flags(${target})
    add_test(NAME ${suite} COMMAND ${target})
endfunction()
add_api_test(ck_test_api_contracts api.contracts api/agent_engine_test.cpp)
add_api_test(ck_test_gate1_integration contracts.gate1_integration contracts/gate1_integration_test.cpp)

# Compile each public header on its own, also in the no-exceptions build.
function(add_header_checks target)
    set(header_checks)
    foreach(component IN LISTS ARGN)
        set(include_root "${PROJECT_SOURCE_DIR}/${component}/include")
        file(GLOB_RECURSE headers CONFIGURE_DEPENDS RELATIVE "${include_root}" "${include_root}/*.hpp")
        foreach(header IN LISTS headers)
            set(probe "${CMAKE_CURRENT_BINARY_DIR}/header_checks/${header}.cpp")
            file(GENERATE OUTPUT "${probe}" CONTENT "#include <${header}>\n")
            list(APPEND header_checks "${probe}")
        endforeach()
    endforeach()
    add_library(${target} OBJECT ${header_checks})
    set_target_properties(${target} PROPERTIES UNITY_BUILD OFF)
    foreach(component IN LISTS ARGN)
        if(component STREQUAL "api/runtime")
            set(component agent_runtime)
        elseif(component STREQUAL "runtime/pipeline")
            set(component runtime_pipeline)
        elseif(component MATCHES "^modules/([^/]+)$")
            set(component "${CMAKE_MATCH_1}")
        endif()
        target_link_libraries(${target} PRIVATE ConcreteKit::${component})
    endforeach()
    concrete_compiler_flags(${target})
endfunction()
add_header_checks(ck_test_contract_headers contracts api)
add_header_checks(ck_test_governance_headers governance)
add_header_checks(ck_test_tools_headers modules/tools)
add_header_checks(ck_test_session_headers modules/session)
add_header_checks(ck_test_context_headers modules/context)
add_header_checks(ck_test_resource_headers modules/resource)
add_header_checks(ck_test_model_headers modules/model)
add_header_checks(ck_test_routing_headers modules/routing)
add_header_checks(ck_test_decision_headers modules/decision)
add_header_checks(ck_test_runtime_headers runtime)
add_header_checks(ck_test_agent_runtime_headers api/runtime)
check_component_links(concrete_agent_runtime ConcreteKit::api ConcreteKit::runtime)

foreach(component IN ITEMS governance tools session context resource model routing decision)
    set(target ck_test_modules_${component})
    add_executable(${target} modules/${component}_test.cpp support/ck_test_main.cpp)
    target_include_directories(${target} PRIVATE support)
    target_link_libraries(${target} PRIVATE ConcreteKit::${component})
    concrete_compiler_flags(${target})
    add_test(NAME modules.${component} COMMAND ${target})
    set_tests_properties(modules.${component} PROPERTIES TIMEOUT 45)
endforeach()

target_compile_definitions(ck_test_modules_model PRIVATE CK_TEST_LLAMA_ENABLED=$<BOOL:${CONCRETE_ENABLE_LLAMA_CPP}>)

add_executable(ck_test_runtime_task
    runtime/operation_tracker_test.cpp
    runtime/runtime_control_test.cpp
    runtime/task_machine_test.cpp
    support/ck_test_main.cpp)
target_include_directories(ck_test_runtime_task PRIVATE support)
target_link_libraries(ck_test_runtime_task PRIVATE ConcreteKit::runtime)
concrete_compiler_flags(ck_test_runtime_task)
add_test(NAME runtime.task COMMAND ck_test_runtime_task)

add_executable(ck_test_runtime_scheduler
    runtime/scheduler_test.cpp
    runtime/scheduler_concurrency_test.cpp
    support/ck_test_main.cpp)
target_include_directories(ck_test_runtime_scheduler PRIVATE support)
target_link_libraries(ck_test_runtime_scheduler PRIVATE ConcreteKit::runtime)
concrete_compiler_flags(ck_test_runtime_scheduler)
add_test(NAME runtime.scheduler COMMAND ck_test_runtime_scheduler)
set_tests_properties(runtime.scheduler PROPERTIES TIMEOUT 45)

add_executable(ck_test_runtime_loop runtime/loop_test.cpp runtime/hook_chain_test.cpp support/ck_test_main.cpp)
target_include_directories(ck_test_runtime_loop PRIVATE support)
target_link_libraries(ck_test_runtime_loop PRIVATE ConcreteKit::runtime)
concrete_compiler_flags(ck_test_runtime_loop)
add_test(NAME runtime.loop COMMAND ck_test_runtime_loop)
set_tests_properties(runtime.loop PROPERTIES TIMEOUT 45)

add_component_smoke(api api/api_info_test.cpp)
add_component_smoke(runtime runtime/runtime_info_test.cpp)
if(CONCRETE_BUILD_RUNTIME_PIPELINE)
    add_header_checks(ck_test_pipeline_headers runtime/pipeline)
    check_component_links(concrete_runtime_pipeline ConcreteKit::contracts ConcreteKit::runtime)
    add_component_smoke(runtime_pipeline runtime/pipeline_info_test.cpp)
endif()

find_package(Python3 3.7 REQUIRED COMPONENTS Interpreter)
add_test(NAME boundary.sdk COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/scripts/check_boundaries.py" --root "${PROJECT_SOURCE_DIR}")
add_test(NAME boundary.selftest COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/boundary/test_check_boundaries.py")

function(add_runtime_integration target suite source)
    add_executable(${target} ${source} support/ck_test_main.cpp)
    target_include_directories(${target} PRIVATE support)
    target_link_libraries(${target} PRIVATE ${ARGN})
    concrete_compiler_flags(${target})
    add_test(NAME ${suite} COMMAND ${target})
    set_tests_properties(${suite} PROPERTIES TIMEOUT 45)
endfunction()

add_runtime_integration(ck_test_agent_runtime runtime.agent_runtime runtime/agent_runtime_test.cpp ConcreteKit::agent_runtime)
if(CONCRETE_BUILD_RUNTIME_PIPELINE)
    add_runtime_integration(ck_test_pipeline runtime.pipeline runtime/pipeline_test.cpp
        ConcreteKit::agent_runtime ConcreteKit::runtime_pipeline)
    set(pipeline_symbols "-DPIPELINE=$<TARGET_FILE:concrete_runtime_pipeline>")
endif()
add_test(NAME runtime.symbol_isolation COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
    "-DBINARY=$<TARGET_FILE:ck_test_agent_runtime>" ${pipeline_symbols} -P "${CMAKE_CURRENT_SOURCE_DIR}/runtime/check_symbols.cmake")

if(NOT TARGET minimal_agent_composition)
    add_subdirectory(../examples/minimal_agent minimal_agent)
endif()
check_component_links(minimal_agent_composition ConcreteKit::agent_runtime ConcreteKit::governance
    ConcreteKit::tools ConcreteKit::session ConcreteKit::context ConcreteKit::resource
    ConcreteKit::model ConcreteKit::routing ConcreteKit::decision)
add_runtime_integration(ck_test_integration_minimal_agent integration.minimal_agent
    integration/minimal_agent_test.cpp minimal_agent_composition)
if(TARGET concrete_minimal_agent)
    add_test(NAME examples.minimal_agent_run COMMAND $<TARGET_FILE:concrete_minimal_agent>)
    set(example_symbols "-DEXAMPLE=$<TARGET_FILE:concrete_minimal_agent>")
endif()
add_test(NAME integration.minimal_symbol_pruning COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
    "-DBINARY=$<TARGET_FILE:ck_test_integration_minimal_agent>" "-DMODEL=$<TARGET_FILE:concrete_model>"
    ${example_symbols} ${pipeline_symbols} -P "${CMAKE_CURRENT_SOURCE_DIR}/integration/check_minimal_symbols.cmake")
