cmake_minimum_required(VERSION 3.20)
project(ConcreteKit VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(cmake/ConcreteKitOptions.cmake)
include(cmake/ConcreteKitCompilerFlags.cmake)

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Use the same component names for add_subdirectory and installed packages.
function(concrete_export_component name visibility headers)
    set(target concrete_${name})
    set(installed_headers "${CMAKE_INSTALL_INCLUDEDIR}/ConcreteKit/${name}")
    add_library(ConcreteKit::${name} ALIAS ${target})
    set_target_properties(${target} PROPERTIES EXPORT_NAME ${name})
    target_include_directories(${target} ${visibility}
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${headers}>"
        "$<INSTALL_INTERFACE:${installed_headers}>")
    install(TARGETS ${target} EXPORT ConcreteKitTargets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
    install(DIRECTORY "${headers}/" DESTINATION "${installed_headers}"
        FILES_MATCHING PATTERN "*.hpp")
endfunction()

add_library(concrete_contracts INTERFACE)
target_compile_features(concrete_contracts INTERFACE cxx_std_17)
concrete_export_component(contracts INTERFACE contracts/include)

add_library(concrete_governance STATIC governance/fingerprint.cpp governance/monotonic_guard.cpp)
target_link_libraries(concrete_governance PUBLIC ConcreteKit::contracts)
set_target_properties(concrete_governance PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_governance)
concrete_export_component(governance PUBLIC governance/include)

add_library(concrete_tools STATIC
    modules/tools/static_tool_registry.cpp
    modules/tools/schema_validator.cpp
    modules/tools/tool_renderer.cpp
    modules/tools/tool_pipeline.cpp)
target_link_libraries(concrete_tools PUBLIC ConcreteKit::contracts ConcreteKit::governance PRIVATE Threads::Threads)
set_target_properties(concrete_tools PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_tools)
concrete_export_component(tools PUBLIC modules/tools/include)

add_library(concrete_session STATIC modules/session/append_only_session_log.cpp)
target_link_libraries(concrete_session PUBLIC ConcreteKit::contracts PRIVATE Threads::Threads)
set_target_properties(concrete_session PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_session)
concrete_export_component(session PUBLIC modules/session/include)

add_library(concrete_context STATIC
    modules/context/canonical.cpp
    modules/context/token_estimator.cpp
    modules/context/history.cpp
    modules/context/default_context_builder.cpp)
target_link_libraries(concrete_context PUBLIC ConcreteKit::contracts)
set_target_properties(concrete_context PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_context)
concrete_export_component(context PUBLIC modules/context/include)

add_library(concrete_resource STATIC
    modules/resource/device_profile_loader.cpp
    modules/resource/profile_json.cpp
    modules/resource/fixed_device_resource_manager.cpp)
target_link_libraries(concrete_resource PUBLIC ConcreteKit::contracts PRIVATE Threads::Threads)
set_target_properties(concrete_resource PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_resource)
concrete_export_component(resource PUBLIC modules/resource/include)

add_library(concrete_model STATIC
    modules/model/exchange.cpp
    modules/model/json.cpp
    modules/model/openai_request.cpp
    modules/model/openai_response.cpp
    modules/model/openai_http_provider.cpp
    modules/model/replay_model_provider.cpp
    modules/model/local_engine_boundary.cpp
    modules/model/inference_service.cpp)
target_link_libraries(concrete_model PUBLIC ConcreteKit::contracts PRIVATE Threads::Threads)
target_compile_definitions(concrete_model PRIVATE CONCRETE_LLAMA_CPP_ENABLED=$<BOOL:${CONCRETE_ENABLE_LLAMA_CPP}>)
set_target_properties(concrete_model PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_model)
concrete_export_component(model PUBLIC modules/model/include)

add_library(concrete_routing STATIC
    modules/routing/model_router.cpp)
target_link_libraries(concrete_routing PUBLIC ConcreteKit::contracts)
set_target_properties(concrete_routing PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_routing)
concrete_export_component(routing PUBLIC modules/routing/include)

add_library(concrete_decision STATIC
    modules/decision/react_decision_policy.cpp
    modules/decision/completion_validators.cpp)
target_link_libraries(concrete_decision PUBLIC ConcreteKit::contracts PRIVATE Threads::Threads)
set_target_properties(concrete_decision PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_decision)
concrete_export_component(decision PUBLIC modules/decision/include)

add_library(concrete_runtime STATIC
    runtime/runtime_info.cpp
    runtime/task/operation_tracker.cpp
    runtime/task/runtime_control.cpp
    runtime/task/task_machine.cpp
    runtime/scheduler/executor.cpp
    runtime/scheduler/subtask_join.cpp
    runtime/scheduler/task_scheduler.cpp
    runtime/loop/hook_chain.cpp
    runtime/loop/fingerprint.cpp
    runtime/loop/loop_core.cpp)
target_link_libraries(concrete_runtime PUBLIC ConcreteKit::contracts PRIVATE Threads::Threads)
set_target_properties(concrete_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_runtime)
concrete_export_component(runtime PUBLIC runtime/include)

if(CONCRETE_BUILD_RUNTIME_PIPELINE)
    add_library(concrete_runtime_pipeline STATIC runtime/pipeline/pipeline_info.cpp runtime/pipeline/pipeline_runner.cpp)
    target_link_libraries(concrete_runtime_pipeline PUBLIC ConcreteKit::contracts ConcreteKit::runtime)
    set_target_properties(concrete_runtime_pipeline PROPERTIES POSITION_INDEPENDENT_CODE ON)
    concrete_compiler_flags(concrete_runtime_pipeline)
    concrete_export_component(runtime_pipeline PUBLIC runtime/pipeline/include)
endif()

add_library(concrete_api INTERFACE)
target_link_libraries(concrete_api INTERFACE ConcreteKit::contracts)
concrete_export_component(api INTERFACE api/include)

add_library(concrete_agent_runtime STATIC api/runtime/agent_runtime.cpp)
target_link_libraries(concrete_agent_runtime PUBLIC ConcreteKit::api ConcreteKit::runtime)
set_target_properties(concrete_agent_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
concrete_compiler_flags(concrete_agent_runtime)
concrete_export_component(agent_runtime PUBLIC api/runtime/include)

set(concrete_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/ConcreteKit")
install(EXPORT ConcreteKitTargets NAMESPACE ConcreteKit:: DESTINATION "${concrete_package_dir}")
include(CMakePackageConfigHelpers)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/ConcreteKitConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
install(FILES cmake/ConcreteKitConfig.cmake "${CMAKE_CURRENT_BINARY_DIR}/ConcreteKitConfigVersion.cmake"
    DESTINATION "${concrete_package_dir}")

if(CONCRETE_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
if(CONCRETE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
