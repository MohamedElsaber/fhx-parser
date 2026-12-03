cmake_minimum_required(VERSION 3.26...4.0)

project(fhx_parser LANGUAGES CXX)

option(FHX_BUILD_PYTHON "Build the CPython extension module" ON)
option(FHX_BUILD_TESTS "Build the C++ core tests" OFF)

# ---------------------------------------------------------------- core (header-only)
add_library(fhx_core INTERFACE)
add_library(fhx::core ALIAS fhx_core)
target_include_directories(fhx_core INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(fhx_core INTERFACE cxx_std_14)

# ---------------------------------------------------------------- Python extension
if(FHX_BUILD_PYTHON)
  # scikit-build-core sets SKBUILD_SABI_COMPONENT / SKBUILD_SABI_VERSION from
  # tool.scikit-build.wheel.py-api; both are empty on free-threaded CPython.
  find_package(Python 3.10 REQUIRED
               COMPONENTS Interpreter Development.Module ${SKBUILD_SABI_COMPONENT})

  if(NOT "${SKBUILD_SABI_VERSION}" STREQUAL "")
    python_add_library(fhx_parser MODULE WITH_SOABI USE_SABI ${SKBUILD_SABI_VERSION}
                       bindings/python/fhx_parser.cpp)
  else()
    python_add_library(fhx_parser MODULE WITH_SOABI bindings/python/fhx_parser.cpp)
  endif()

  target_link_libraries(fhx_parser PRIVATE fhx::core)
  target_compile_features(fhx_parser PRIVATE cxx_std_17)
  set_target_properties(fhx_parser PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  install(TARGETS fhx_parser LIBRARY DESTINATION .)
  install(FILES bindings/python/fhx_parser.pyi DESTINATION .)
endif()

# ---------------------------------------------------------------- C++ tests
if(FHX_BUILD_TESTS)
  enable_testing()

  add_executable(fhx_core_test tests/core/core_test.cpp)
  target_link_libraries(fhx_core_test PRIVATE fhx::core)
  add_test(NAME fhx_core_test COMMAND fhx_core_test)

  # A tiny block size forces every token across a read boundary.
  add_executable(fhx_core_test_tiny_buffer tests/core/core_test.cpp)
  target_link_libraries(fhx_core_test_tiny_buffer PRIVATE fhx::core)
  target_compile_definitions(fhx_core_test_tiny_buffer PRIVATE FHX_BUFFER_SIZE=3)
  add_test(NAME fhx_core_test_tiny_buffer COMMAND fhx_core_test_tiny_buffer)
endif()
