cmake_minimum_required(VERSION 3.25)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/cmake-utils/Toolchain.cmake")
  include("${CMAKE_CURRENT_SOURCE_DIR}/deps/cmake-utils/Toolchain.cmake")
  cmake_utils_toolchain_pre_project()
endif()
project(recast VERSION 0.2.0 LANGUAGES CXX)
if(COMMAND cmake_utils_toolchain_post_project)
  cmake_utils_toolchain_post_project()
endif()

option(RECAST_STATIC_LIBCLANG "Link libclang and LLVM statically" OFF)
option(RECAST_FULLY_STATIC_EXECUTABLE "Link the executable without shared libraries (musl Linux)" OFF)
option(RECAST_BUILD_DOCS "Build Recast documentation targets" ON)

include(GNUInstallDirs)
include(CTest)
include(CMakePackageConfigHelpers)
include(FetchContent)
include(cmake/LLVMDevelopment.cmake)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/cmake-utils/CxxApi.cmake")
  include("${CMAKE_CURRENT_SOURCE_DIR}/deps/cmake-utils/CxxApi.cmake")
else()
  FetchContent_Declare(recast_cmake_utils
    GIT_REPOSITORY https://github.com/zfogg/cmake-utils.git
    GIT_TAG 21fbbab5ae83fb6002c3e57c768707192b5d75de)
  FetchContent_MakeAvailable(recast_cmake_utils)
  include("${recast_cmake_utils_SOURCE_DIR}/CxxApi.cmake")
endif()

recast_find_llvm_development()

find_package(Threads REQUIRED)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Recast.cmake")

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/Recast.cmake" _recast_cmake_content)
string(LENGTH "${_recast_cmake_content}" _recast_cmake_length)
set(RECAST_CMAKE_CONTENT "")
set(_recast_cmake_offset 0)

while(_recast_cmake_offset LESS _recast_cmake_length)
  math(EXPR _recast_cmake_remaining "${_recast_cmake_length} - ${_recast_cmake_offset}")
  if(_recast_cmake_remaining GREATER 8000)
    set(_recast_cmake_chunk_length 8000)
  else()
    set(_recast_cmake_chunk_length ${_recast_cmake_remaining})
  endif()
  string(SUBSTRING "${_recast_cmake_content}" ${_recast_cmake_offset} ${_recast_cmake_chunk_length} _recast_cmake_chunk)
  string(APPEND RECAST_CMAKE_CONTENT "R\"defer_cmake(${_recast_cmake_chunk})defer_cmake\" ")
  math(EXPR _recast_cmake_offset "${_recast_cmake_offset} + ${_recast_cmake_chunk_length}")
endwhile()

configure_file(cmake/embed.h.in generated/defer_cmake.h @ONLY)

set(_core
  lib/api.cpp
  lib/closure_transform.cpp
  lib/driver.cpp
  lib/macro_expansion.cpp
  lib/manifest.cpp
  lib/plan.cpp
  lib/transform.cpp
)

function(recast_add_objects target)
  add_library(${target} OBJECT ${_core})
  target_compile_features(${target} PUBLIC cxx_std_23)
  target_include_directories(${target} PUBLIC include)
  if(USE_MUSL AND ALPINE_LIBCXX_INCLUDE_DIR)
    target_include_directories(${target} SYSTEM PRIVATE "${ALPINE_LIBCXX_INCLUDE_DIR}")
  endif()

  if(MSVC)
    target_compile_options(${target} PRIVATE /Zc:char8_t-)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # GCC 15 exposes filesystem UTF-8 paths as char8_t in C++23, while the
    # libclang/LLVM APIs consumed by Recast still take narrow strings.
    target_compile_options(${target} PRIVATE -fno-char8_t)
  endif()

  set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
  cmake_utils_set_explicit_api(${target})
  recast_configure_llvm_host_tool(${target})
  target_link_libraries(${target} PUBLIC recast-llvm-support recast-libclang)
endfunction()

recast_add_objects(recast-objects)
set(recast_shared_objects recast-objects)
if(WIN32)
  # Keep DLL export directives out of the static archive.
  recast_add_objects(recast-dll-objects)
  target_compile_definitions(recast-dll-objects PRIVATE RECAST_BUILD_SHARED)
  set(recast_shared_objects recast-dll-objects)
endif()

add_library(recast-static STATIC $<TARGET_OBJECTS:recast-objects>)
add_library(recast-shared SHARED $<TARGET_OBJECTS:${recast_shared_objects}>)
cmake_utils_set_explicit_api(recast-shared)

foreach(target recast-static recast-shared)
  target_include_directories(${target} PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>)
  target_link_libraries(${target} PUBLIC recast-llvm-support recast-libclang ${CMAKE_DL_LIBS})
endforeach()

cmake_utils_assert_exports(recast-exports TARGET recast-shared CONFIGURATIONS Release
  REQUIRED defer_transform_source defer_free_buffer)

add_executable(recast
  src/main.cpp
)

set_target_properties(recast PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
target_compile_features(recast PRIVATE cxx_std_23)
target_compile_definitions(recast PRIVATE "RECAST_VERSION=\"${PROJECT_VERSION}\"")
target_include_directories(recast PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated")
if(USE_MUSL AND ALPINE_LIBCXX_INCLUDE_DIR)
  target_include_directories(recast SYSTEM PRIVATE "${ALPINE_LIBCXX_INCLUDE_DIR}")
endif()

if(MSVC)
  target_compile_options(recast PRIVATE /Zc:char8_t-)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(recast PRIVATE -fno-char8_t)
endif()

recast_configure_llvm_host_tool(recast)
target_link_libraries(recast PRIVATE recast-static Threads::Threads)

if(APPLE AND NOT RECAST_STATIC_LIBCLANG)
  set_property(TARGET recast recast-shared APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:recast-libclang>")
  set_property(TARGET recast recast-shared APPEND PROPERTY INSTALL_RPATH "$<TARGET_FILE_DIR:recast-libclang>")
endif()

if(RECAST_FULLY_STATIC_EXECUTABLE)
  if(NOT RECAST_STATIC_LIBCLANG OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "RECAST_FULLY_STATIC_EXECUTABLE requires static libclang on Linux")
  endif()
  target_link_options(recast PRIVATE -static)
endif()

if(WIN32 AND NOT RECAST_STATIC_LIBCLANG)
  add_custom_command(TARGET recast POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:recast-libclang>" "$<TARGET_FILE_DIR:recast>")
endif()

if(BUILD_TESTING)
  if(WIN32 AND NOT CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
  endif()
  FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.16.1
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(Catch2)

  foreach(_test api text clang transform scope_guard manifest)
    add_executable(recast-${_test}-test tests/${_test}_test.cpp)
    target_compile_features(recast-${_test}-test PRIVATE cxx_std_23)
    target_compile_definitions(recast-${_test}-test PRIVATE "RECAST_TEST_INCLUDE=\"${CMAKE_CURRENT_SOURCE_DIR}/include\"")
    recast_configure_llvm_host_tool(recast-${_test}-test)
    target_link_libraries(recast-${_test}-test PRIVATE recast-static Catch2::Catch2)
    if(APPLE AND NOT RECAST_STATIC_LIBCLANG)
      set_property(TARGET recast-${_test}-test APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:recast-libclang>")
    endif()
    add_test(NAME recast-${_test} COMMAND recast-${_test}-test)
  endforeach()
  add_executable(recast-api-shared-test tests/api_test.cpp)
  target_compile_features(recast-api-shared-test PRIVATE cxx_std_23)
  target_compile_definitions(recast-api-shared-test PRIVATE "RECAST_TEST_INCLUDE=\"${CMAKE_CURRENT_SOURCE_DIR}/include\"")
  recast_configure_llvm_host_tool(recast-api-shared-test)
  target_link_libraries(recast-api-shared-test PRIVATE recast-shared Catch2::Catch2)
  add_dependencies(recast-api-shared-test recast-exports)
  if(APPLE AND NOT RECAST_STATIC_LIBCLANG)
    set_property(TARGET recast-api-shared-test APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:recast-libclang>")
  endif()
  if(WIN32 AND NOT RECAST_STATIC_LIBCLANG)
    add_custom_command(TARGET recast-api-shared-test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "$<TARGET_FILE:recast-libclang>" "$<TARGET_FILE_DIR:recast-api-shared-test>")
  endif()
  add_test(NAME recast-api-shared COMMAND recast-api-shared-test)

  get_filename_component(_recast_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
  find_program(_recast_test_clang NAMES clang clang.exe HINTS "${_recast_compiler_dir}")
  add_executable(recast-closure-test tests/closure_test.cpp)
  target_compile_features(recast-closure-test PRIVATE cxx_std_23)
  target_compile_definitions(recast-closure-test PRIVATE
    "RECAST_TEST_INCLUDE=\"${CMAKE_CURRENT_SOURCE_DIR}/include\""
    "RECAST_TEST_CLANG=\"${_recast_test_clang}\""
    "RECAST_TEST_BUILD_DIR=\"${CMAKE_CURRENT_BINARY_DIR}\"")
  recast_configure_llvm_host_tool(recast-closure-test)
  target_link_libraries(recast-closure-test PRIVATE recast-static Catch2::Catch2WithMain)
  if(APPLE AND NOT RECAST_STATIC_LIBCLANG)
    set_property(TARGET recast-closure-test APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:recast-libclang>")
  endif()
  if(WIN32 AND NOT RECAST_STATIC_LIBCLANG)
    add_custom_command(TARGET recast-closure-test POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "$<TARGET_FILE:recast-libclang>" "$<TARGET_FILE_DIR:recast-closure-test>")
  endif()
  add_test(NAME recast-closure COMMAND recast-closure-test)
endif()

install(TARGETS recast recast-static recast-shared
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  BUNDLE DESTINATION ${CMAKE_INSTALL_BINDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
set(RECAST_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/recast")
configure_package_config_file(
  cmake/recastConfig.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/recastConfig.cmake"
  INSTALL_DESTINATION "${RECAST_CMAKE_INSTALL_DIR}")
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/recastConfigVersion.cmake"
  COMPATIBILITY SameMajorVersion)
install(FILES
  Recast.cmake
  cmake/RecastHost.cmake
  "${CMAKE_CURRENT_BINARY_DIR}/recastConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/recastConfigVersion.cmake"
  DESTINATION "${RECAST_CMAKE_INSTALL_DIR}")
set(RECAST_PC_LINKAGE static)
configure_file(pkgconfig/recast.pc.in "${CMAKE_CURRENT_BINARY_DIR}/recast-static.pc" @ONLY)
set(RECAST_PC_LINKAGE shared)
configure_file(pkgconfig/recast.pc.in "${CMAKE_CURRENT_BINARY_DIR}/recast-shared.pc" @ONLY)
install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/recast-static.pc"
  "${CMAKE_CURRENT_BINARY_DIR}/recast-shared.pc"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")

if(WIN32 AND NOT RECAST_STATIC_LIBCLANG)
  install(FILES "$<TARGET_FILE:recast-libclang>" DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

if(RECAST_BUILD_DOCS)
  if(PROJECT_IS_TOP_LEVEL)
    add_subdirectory(docs)
  endif()
endif()
