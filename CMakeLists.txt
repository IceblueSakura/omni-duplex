cmake_minimum_required(VERSION 3.20)
project(omni_duplex_runtime VERSION 0.1.0 LANGUAGES CXX)

option(OMNI_BUILD_EXAMPLES "Build the deterministic protocol driver" ON)
set(OMNI_SANITIZER "none" CACHE STRING "Sanitizer: none, address, or thread")
set_property(CACHE OMNI_SANITIZER PROPERTY STRINGS none address thread)

find_package(Threads REQUIRED)

add_library(omni_runtime
    src/runtime.cpp
    src/trace.cpp
    src/manual_backend.cpp
    src/kv_interleave.cpp
    src/vision_policy.cpp
)
add_library(omni::runtime ALIAS omni_runtime)
target_compile_features(omni_runtime PUBLIC cxx_std_20)
set_target_properties(omni_runtime PROPERTIES CXX_EXTENSIONS OFF EXPORT_NAME runtime)
target_include_directories(omni_runtime PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(omni_runtime PUBLIC Threads::Threads)

if(MSVC)
    target_compile_options(omni_runtime PRIVATE /W4 /permissive-)
else()
    target_compile_options(omni_runtime PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(NOT OMNI_SANITIZER STREQUAL "none")
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "Sanitizer options require a GCC or Clang toolchain")
    endif()
    if(OMNI_SANITIZER STREQUAL "address")
        target_compile_options(omni_runtime PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(omni_runtime PUBLIC -fsanitize=address,undefined)
    elseif(OMNI_SANITIZER STREQUAL "thread")
        target_compile_options(omni_runtime PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(omni_runtime PUBLIC -fsanitize=thread)
    else()
        message(FATAL_ERROR "OMNI_SANITIZER must be none, address, or thread")
    endif()
endif()

if(OMNI_BUILD_EXAMPLES)
    add_executable(omni_runtime_demo examples/omni_runtime_demo.cpp)
    target_link_libraries(omni_runtime_demo PRIVATE omni::runtime)
endif()

set(OMNI_LLAMA_CPP_OMNI_SOURCE "" CACHE PATH "Opt in to the native audio backend using the pinned llama.cpp-omni checkout")
include(CTest)
if(OMNI_LLAMA_CPP_OMNI_SOURCE)
    include(cmake/llama-cpp-omni.cmake)
endif()

if(BUILD_TESTING)
    add_executable(omni_vision_policy_tests tests/vision_policy_tests.cpp)
    target_link_libraries(omni_vision_policy_tests PRIVATE omni::runtime)
    add_test(NAME vision_policy COMMAND omni_vision_policy_tests)
    add_executable(omni_kv_interleave_tests tests/kv_interleave_tests.cpp)
    target_link_libraries(omni_kv_interleave_tests PRIVATE omni::runtime)
    add_test(NAME kv_interleave COMMAND omni_kv_interleave_tests)
    add_executable(omni_runtime_tests tests/runtime_tests.cpp)
    target_link_libraries(omni_runtime_tests PRIVATE omni::runtime)
    add_test(NAME runtime_protocol COMMAND omni_runtime_tests)
    add_executable(omni_adapter_tests tests/adapter_tests.cpp)
    target_link_libraries(omni_adapter_tests PRIVATE omni::runtime)
    target_include_directories(omni_adapter_tests PRIVATE integrations/llama-cpp-omni)
    add_test(NAME backend_adapter COMMAND omni_adapter_tests)
endif()

install(TARGETS omni_runtime EXPORT omniRuntimeTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(DIRECTORY include/ DESTINATION include
    PATTERN "duplex.h" EXCLUDE
)
install(EXPORT omniRuntimeTargets NAMESPACE omni:: DESTINATION lib/cmake/omni_runtime)
include(CMakePackageConfigHelpers)
configure_package_config_file(
    cmake/omni_runtimeConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/omni_runtimeConfig.cmake
    INSTALL_DESTINATION lib/cmake/omni_runtime
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/omni_runtimeConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/omni_runtimeConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/omni_runtimeConfigVersion.cmake
    DESTINATION lib/cmake/omni_runtime
)
