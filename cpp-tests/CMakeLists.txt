cmake_minimum_required(VERSION 3.10)
project(binding-tests VERSION 1.0.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Keep fixture assertions active in Release builds.
if (MSVC)
    add_compile_options(/permissive- /UNDEBUG)
else()
    add_compile_options(-pedantic-errors -UNDEBUG)
endif()

include(CTest)
enable_testing()

find_package(Threads REQUIRED)

set(BINDINGS_BUILD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../target/debug)
set(BINDINGS_SRC_DIR ${BINDINGS_BUILD_DIR}/bindings)

if (WIN32)
    set(UNIFFI_FIXTURES_LIB uniffi_bindgen_cpp_fixtures.dll)
    set(ADDITIONAL_LIBS ws2_32 userenv advapi32 ntdll crypt32 Bcrypt synchronization)
elseif(UNIX AND NOT APPLE)
    set(UNIFFI_FIXTURES_LIB libuniffi_bindgen_cpp_fixtures.so)
    set(ADDITIONAL_LIBS)
else()
    set(UNIFFI_FIXTURES_LIB libuniffi_bindgen_cpp_fixtures.dylib)
    set(ADDITIONAL_LIBS)
endif()

find_program(VALGRIND "valgrind")
macro(memcheck_test TEST_NAME)
if (VALGRIND)
    add_test(NAME ${TEST_NAME}-test-memcheck
    COMMAND valgrind
        --error-exitcode=1
        --tool=memcheck
        --leak-check=full
        --errors-for-leak-kinds=definite
        --show-leak-kinds=definite $<TARGET_FILE:${TEST_NAME}>)
endif()
endmacro(memcheck_test)

# Compile the runtime template directly for tests that need no generated bindings.
function(runtime_test TEST_NAME)
    add_executable(${TEST_NAME}-test tests/${TEST_NAME}/main.cpp ${ARGN})
    target_include_directories(${TEST_NAME}-test PRIVATE include
        ../bindgen/src/bindings/cpp/templates
        ../bindgen/src/bindings/cpp/runtime)
    target_link_libraries(${TEST_NAME}-test PRIVATE Threads::Threads)
    add_test(NAME ${TEST_NAME}-test COMMAND ${TEST_NAME}-test)
    set_tests_properties(${TEST_NAME}-test PROPERTIES TIMEOUT 45)
    memcheck_test(${TEST_NAME}-test)
    if(VALGRIND)
        set_tests_properties(${TEST_NAME}-test-test-memcheck PROPERTIES TIMEOUT 90)
    endif()
endfunction()

runtime_test(async_executor_unit tests/async_executor_unit/peer.cpp)
add_test(NAME async_executor-concurrent-first-access
    COMMAND async_executor_unit-test concurrent-first-access)
set_tests_properties(async_executor-concurrent-first-access PROPERTIES TIMEOUT 45)
runtime_test(async_futures_unit)
runtime_test(async_exit_from_continuation)
set_tests_properties(async_exit_from_continuation-test PROPERTIES TIMEOUT 15)
if(VALGRIND)
    set_tests_properties(async_exit_from_continuation-test-test-memcheck PROPERTIES TIMEOUT 30)
endif()

# Additional sources can supply the generated bindings for tests that reuse a fixture.
macro(test_case TEST_NAME)
set(TEST_SOURCES ${ARGN})
if(NOT TEST_SOURCES)
    set(TEST_SOURCES ${BINDINGS_SRC_DIR}/${TEST_NAME}.cpp)
    list(APPEND BINDING_FILES ${TEST_SOURCES})
endif()
add_executable(${TEST_NAME}-test tests/${TEST_NAME}/main.cpp ${TEST_SOURCES})

target_include_directories(${TEST_NAME}-test PRIVATE ${BINDINGS_SRC_DIR} include)
target_link_directories(${TEST_NAME}-test PRIVATE ${BINDINGS_BUILD_DIR})
target_link_libraries(${TEST_NAME}-test uniffi_bindgen_cpp_fixtures Threads::Threads ${ADDITIONAL_LIBS})
target_compile_definitions(${TEST_NAME}-test PRIVATE UNIFFI_BINDING_DIR="${BINDINGS_SRC_DIR}")

add_test(NAME ${TEST_NAME}-test COMMAND ${TEST_NAME}-test)
memcheck_test(${TEST_NAME}-test)

add_dependencies(${TEST_NAME}-test bindings)

endmacro(test_case)

test_case(arithmetic)
test_case(callbacks)
test_case(fixture_callbacks)
test_case(chronological)
test_case(custom_types)
test_case(geometry)
test_case(rondpoint)
test_case(sprites)
test_case(todolist)
test_case(traits)
test_case(coverall)
test_case(uniffi_docstring)
test_case(trait_methods)
test_case(custom_types_builtin)
test_case(enum_style_test)
test_case(empty_type)
test_case(error_types_builtin)
test_case(reserved_field_name)
test_case(type_flattening)
list(APPEND BINDING_FILES ${BINDINGS_SRC_DIR}/async_calls.cpp)
test_case(futures)
target_sources(futures-test PRIVATE ${BINDINGS_SRC_DIR}/async_calls.cpp)
test_case(async_api_client)
test_case(async_executor tests/async_executor/ffi_lifecycle.cpp tests/async_executor/peer.cpp
    ${BINDINGS_SRC_DIR}/futures.cpp)
test_case(async_pending_at_exit ${BINDINGS_SRC_DIR}/async_calls.cpp)

add_executable(ext_types_import-test
    tests/ext_types_import/main.cpp
    ${BINDINGS_SRC_DIR}/ext_types_export.cpp
    ${BINDINGS_SRC_DIR}/ext_types_import.cpp)
target_include_directories(ext_types_import-test PRIVATE ${BINDINGS_SRC_DIR} include)
target_link_directories(ext_types_import-test PRIVATE ${BINDINGS_BUILD_DIR})
target_link_libraries(ext_types_import-test uniffi_bindgen_cpp_fixtures Threads::Threads ${ADDITIONAL_LIBS})
add_test(NAME ext_types_import-test COMMAND ext_types_import-test)
memcheck_test(ext_types_import-test)
add_dependencies(ext_types_import-test bindings)
list(APPEND BINDING_FILES
    ${BINDINGS_SRC_DIR}/ext_types_export.cpp
    ${BINDINGS_SRC_DIR}/ext_types_import.cpp)

# Special multilib test that only needs to compile to check for potential symbol clashes
add_executable(multilib-test 
    tests/multilib/main.cpp
    ${BINDINGS_SRC_DIR}/arithmetic.cpp
    ${BINDINGS_SRC_DIR}/coverall.cpp
    ${BINDINGS_SRC_DIR}/sprites.cpp
)
target_include_directories(multilib-test PRIVATE ${BINDINGS_SRC_DIR} include)
target_link_directories(multilib-test PRIVATE ${BINDINGS_BUILD_DIR})
target_link_libraries(multilib-test uniffi_bindgen_cpp_fixtures Threads::Threads ${ADDITIONAL_LIBS})
add_dependencies(multilib-test bindings)

add_custom_target(libs ALL
    BYPRODUCTS ${BINDING_FILES}
    COMMAND cargo build
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/../
    COMMENT "Generating libs"
)

add_custom_target(bindings ALL
    DEPENDS libs
    COMMAND ./uniffi-bindgen-cpp --library ${UNIFFI_FIXTURES_LIB} --out-dir bindings
    WORKING_DIRECTORY ${BINDINGS_BUILD_DIR}
    COMMENT "Generating bindings"
)

set_tests_properties(futures-test async_api_client-test async_executor-test PROPERTIES TIMEOUT 45)
set_tests_properties(async_pending_at_exit-test PROPERTIES TIMEOUT 15)
if(VALGRIND)
    set_tests_properties(futures-test-test-memcheck async_api_client-test-test-memcheck
        async_executor-test-test-memcheck PROPERTIES TIMEOUT 90)
    set_tests_properties(async_pending_at_exit-test-test-memcheck PROPERTIES TIMEOUT 30)
endif()
