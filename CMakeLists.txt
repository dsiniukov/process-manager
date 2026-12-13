cmake_minimum_required(VERSION 3.21)

project(process_manager
    DESCRIPTION "Launch, watch and restart Windows processes (Win32, C++17)"
    LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR
        "process_manager uses the Win32 process API and only builds for Windows targets.")
endif()

option(PM_BUILD_EXAMPLES "Build the example program" ON)
option(PM_BUILD_TESTS "Build the unit and integration tests" ON)
option(PM_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(PM_BUILD_DOCS "Add a 'pm_docs' target that runs Doxygen on the public headers" OFF)

# Settings shared by every target in this project.
function(pm_configure_target target)
    target_compile_features(${target} PRIVATE cxx_std_17)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
    # Unicode Win32 API, trimmed windows.h, Windows 10 API level.
    target_compile_definitions(${target} PRIVATE
        UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
        if(PM_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(PM_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

add_library(process_manager STATIC
    src/command_line.cpp
    src/encoding.cpp
    src/errors.cpp
    src/logger.cpp
    src/process.cpp
    src/restart_policy.cpp
    src/win32_support.cpp
    src/win32_support.h
)
add_library(process_manager::process_manager ALIAS process_manager)
target_include_directories(process_manager PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(process_manager PUBLIC cxx_std_17)
pm_configure_target(process_manager)

if(PM_BUILD_EXAMPLES)
    add_executable(process_manager_demo examples/demo.cpp)
    target_link_libraries(process_manager_demo PRIVATE process_manager shell32)
    pm_configure_target(process_manager_demo)
endif()

if(PM_BUILD_TESTS)
    enable_testing()

    # Child program driven by the integration tests. Static CRT so that a copy placed
    # in a temporary directory runs without the runtime DLLs next to it.
    add_executable(pm_test_child tests/child/test_child.cpp)
    target_link_libraries(pm_test_child PRIVATE shell32)
    set_target_properties(pm_test_child PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    if(MINGW)
        # Same reason for MinGW toolchains (not tested in CI): no libstdc++ DLLs.
        target_link_options(pm_test_child PRIVATE -static)
    endif()
    pm_configure_target(pm_test_child)

    add_executable(pm_unit_tests tests/unit_tests.cpp tests/test_framework.h)
    target_link_libraries(pm_unit_tests PRIVATE process_manager shell32)
    pm_configure_target(pm_unit_tests)

    add_executable(pm_integration_tests
        tests/integration_tests.cpp tests/test_framework.h tests/test_support.h)
    target_link_libraries(pm_integration_tests PRIVATE process_manager shell32)
    add_dependencies(pm_integration_tests pm_test_child)
    pm_configure_target(pm_integration_tests)

    add_test(NAME unit COMMAND pm_unit_tests)
    add_test(NAME integration
        COMMAND pm_integration_tests --child "$<TARGET_FILE:pm_test_child>")
    # Each test waits with explicit bounds; this is only a last-resort guard.
    set_tests_properties(unit integration PROPERTIES TIMEOUT 300)
endif()

if(PM_BUILD_DOCS)
    find_package(Doxygen REQUIRED)
    set(DOXYGEN_PROJECT_NAME "process_manager")
    set(DOXYGEN_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/docs")
    set(DOXYGEN_GENERATE_LATEX NO)
    set(DOXYGEN_EXTRACT_ALL YES)
    set(DOXYGEN_STRIP_FROM_INC_PATH "${CMAKE_CURRENT_SOURCE_DIR}/include")
    doxygen_add_docs(pm_docs "${CMAKE_CURRENT_SOURCE_DIR}/include/process_manager"
        COMMENT "Generating API reference into ${CMAKE_CURRENT_BINARY_DIR}/docs")
endif()
