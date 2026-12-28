include_guard(GLOBAL)

# =============================================================================
# Recast host executable discovery and fallback builder
# =============================================================================
#
# Include this module from a downstream project that vendors Recast as a
# submodule (for example `include(deps/recast/cmake/RecastHost.cmake)`), set any
# desired RECAST_* variables, and call `recast_prepare_host()`:
#
#   include("${CMAKE_SOURCE_DIR}/deps/recast/cmake/RecastHost.cmake")
#   set(RECAST_MIN_VERSION "0.2.0")
#   recast_prepare_host()
#   recast_targets(my_target)
#
# Configuration variables:
#   RECAST_MIN_VERSION          Minimum required Recast version (e.g. 0.2.0)
#   RECAST_USE_INSTALLED        Prefer an installed `recast` on PATH /
#                               ~/.local/bin (Unix) or ~/bin (Windows); default ON
#   RECAST_NATIVE_BINARY        Explicit prebuilt host Recast binary
#   RECAST_TOOL_ROOT            Path to the Recast checkout (defaults to this
#                               submodule root)
#   RECAST_HOST_CC              Host C compiler for building Recast
#   RECAST_HOST_CXX             Host C++ compiler for building Recast
#   RECAST_HOST_BUILD_CACHE_DIR Persistent cache directory for host Recast builds
#                               (defaults to ${DEPENDENCY_CACHE_BUILD_DIR}/host-tools
#                               or ${CMAKE_BINARY_DIR}/recast-host-cache)
#   RECAST_DEPS_CACHE_DIR       Persistent dependency cache passed to Recast
#                               (defaults to ${DEPENDENCY_CACHE_ROOT} when set)
#   RECAST_LLVM_DEV_ROOT        LLVM development root (also reads ENV)
#   RECAST_CMAKE_UTILS_DIR      Optional cmake-utils path for host linker selection
#                               and offline FetchContent reuse
#   RECAST_HOST_GENERATOR       CMake generator for host Recast builds (default Ninja)
#   RECAST_HOST_EXTRA_CMAKE_ARGS Extra CMake arguments for host Recast configure
#
# Outputs:
#   `recast` / `recast-native`  Imported executable target (and `recast-host`
#                               ExternalProject when built from bundled source)
#   RECAST_HOST_BINARY          Resolved host Recast executable path

get_filename_component(_RECAST_HOST_CMAKE_DIR "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_RECAST_HOST_SUBMODULE_ROOT "${_RECAST_HOST_CMAKE_DIR}/.." ABSOLUTE)

if(NOT RECAST_TOOL_ROOT)
  set(RECAST_TOOL_ROOT "${_RECAST_HOST_SUBMODULE_ROOT}" CACHE PATH "Recast source tree")
endif()

include("${_RECAST_HOST_SUBMODULE_ROOT}/Recast.cmake")
include(ExternalProject)

option(
  RECAST_USE_INSTALLED
  "Use an installed recast executable when it meets RECAST_MIN_VERSION"
  ON)

# recast_check_version(<executable> <min_version> <out_ok> <out_version>)
#
# Query `<executable> --version` and verify it reports `recast X.Y.Z` >=
# <min_version>. When <min_version> is empty, any successful `--version`
# invocation is accepted.
function(recast_check_version executable min_version out_ok out_version)
  set(_ok FALSE)
  set(_ver "")
  if(executable AND EXISTS "${executable}")
    execute_process(
      COMMAND "${executable}" --version
      OUTPUT_VARIABLE _out
      ERROR_VARIABLE _err
      RESULT_VARIABLE _rc
      OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_rc EQUAL 0)
      if(_out MATCHES "recast[ \t]+([0-9]+\\.[0-9]+\\.[0-9]+)")
        set(_ver "${CMAKE_MATCH_1}")
        if(NOT min_version OR _ver VERSION_GREATER_EQUAL "${min_version}")
          set(_ok TRUE)
        endif()
      elseif(NOT min_version)
        set(_ok TRUE)
      endif()
    endif()
  endif()
  set(${out_ok} "${_ok}" PARENT_SCOPE)
  set(${out_version} "${_ver}" PARENT_SCOPE)
endfunction()

function(_recast_find_installed result)
  set(_hints)
  if(CMAKE_HOST_WIN32)
    if(DEFINED ENV{USERPROFILE} AND NOT "$ENV{USERPROFILE}" STREQUAL "")
      list(APPEND _hints "$ENV{USERPROFILE}/bin")
    endif()
    if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
      list(APPEND _hints "$ENV{HOME}/bin")
    endif()
  else()
    if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
      list(APPEND _hints "$ENV{HOME}/.local/bin")
    endif()
  endif()
  unset(_recast_installed_candidate CACHE)
  find_program(_recast_installed_candidate
    NAMES recast
    HINTS ${_hints}
    NO_CMAKE_FIND_ROOT_PATH)
  set(_found "${_recast_installed_candidate}")
  unset(_recast_installed_candidate CACHE)
  if(_found)
    set(${result} "${_found}" PARENT_SCOPE)
  else()
    set(${result} "" PARENT_SCOPE)
  endif()
endfunction()

function(_recast_resolve_cmake_utils result)
  foreach(_candidate IN ITEMS
      "${RECAST_CMAKE_UTILS_DIR}"
      "${_RECAST_HOST_SUBMODULE_ROOT}/deps/cmake-utils"
      "${CMAKE_SOURCE_DIR}/deps/cmake-utils")
    if(_candidate AND EXISTS "${_candidate}/CxxApi.cmake")
      cmake_path(ABSOLUTE_PATH _candidate NORMALIZE)
      set(${result} "${_candidate}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(${result} "" PARENT_SCOPE)
endfunction()

function(_recast_host_compilers out_cc out_cxx)
  set(_cc "${RECAST_HOST_CC}")
  set(_cxx "${RECAST_HOST_CXX}")
  if(NOT _cc)
    unset(_recast_host_c_probe CACHE)
    if(CMAKE_HOST_WIN32)
      find_program(_recast_host_c_probe NAMES clang clang-cl cl cc
        NO_CMAKE_FIND_ROOT_PATH)
    else()
      find_program(_recast_host_c_probe NAMES clang-23 clang-22 clang-21 clang cc
        NO_CMAKE_FIND_ROOT_PATH)
    endif()
    set(_cc "${_recast_host_c_probe}")
    unset(_recast_host_c_probe CACHE)
  endif()
  if(NOT _cxx)
    unset(_recast_host_cxx_probe CACHE)
    if(CMAKE_HOST_WIN32)
      find_program(_recast_host_cxx_probe NAMES clang++ clang-cl cl c++
        NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    else()
      find_program(_recast_host_cxx_probe NAMES clang++-23 clang++-22 clang++-21 clang++ c++ g++
        NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    endif()
    set(_cxx "${_recast_host_cxx_probe}")
    unset(_recast_host_cxx_probe CACHE)
  endif()
  if(CMAKE_HOST_APPLE
     AND EXISTS "/usr/bin/clang++"
     AND NOT _cxx MATCHES "^(/opt/homebrew|/usr/local)")
    # Downloaded LLVM tarballs ship libclang.dylib linked against system libc++,
    # while their static libc++.a conflicts if mixed; use AppleClang for recast.
    set(_cc "/usr/bin/clang")
    set(_cxx "/usr/bin/clang++")
  endif()
  set(${out_cc} "${_cc}" PARENT_SCOPE)
  set(${out_cxx} "${_cxx}" PARENT_SCOPE)
endfunction()

function(_recast_host_link_flags out_flags)
  set(_flags "")
  if(CMAKE_HOST_UNIX AND NOT CMAKE_HOST_APPLE)
    # Ubuntu's shared libLLVM exposes optional backends whose dependencies are
    # not encoded as transitive linker inputs. Recast is a host tool, so link
    # those host libraries explicitly; these flags never enter a target build.
    set(_lib_paths
      "/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
      "/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
      /usr/lib
      /lib)
    foreach(_lib IN ITEMS ffi z3 z zstd xml2 tinfo icuuc icudata edit bsd md)
      unset(_recast_host_link_path CACHE)
      find_library(_recast_host_link_path
        NAMES "${_lib}"
        PATHS ${_lib_paths}
        NO_DEFAULT_PATH
        NO_CMAKE_FIND_ROOT_PATH)
      if(_recast_host_link_path)
        string(APPEND _flags " ${_recast_host_link_path}")
      endif()
      unset(_recast_host_link_path CACHE)
    endforeach()
  elseif(CMAKE_HOST_APPLE)
    string(APPEND _flags " -lc++ -lc++abi")
  endif()
  set(${out_flags} "${_flags}" PARENT_SCOPE)
endfunction()

function(_recast_compute_host_build_config out_build_dir out_meta_dir out_binary out_cmake_args out_generator)
  _recast_host_compilers(_host_cc _host_cxx)

  set(_cmake_utils_dir "")
  _recast_resolve_cmake_utils(_cmake_utils_dir)
  set(_linker_cmake_args)
  if(_cmake_utils_dir AND EXISTS "${_cmake_utils_dir}/build_system/HostLinker.cmake")
    include("${_cmake_utils_dir}/build_system/HostLinker.cmake")
    if(COMMAND cmake_utils_host_linker_cmake_args)
      cmake_utils_host_linker_cmake_args(_linker_cmake_args)
    endif()
  endif()

  _recast_host_link_flags(_link_flags)

  set(_llvm_root "${RECAST_LLVM_DEV_ROOT}")
  if(NOT _llvm_root AND DEFINED ENV{RECAST_LLVM_DEV_ROOT} AND NOT "$ENV{RECAST_LLVM_DEV_ROOT}" STREQUAL "")
    set(_llvm_root "$ENV{RECAST_LLVM_DEV_ROOT}")
  endif()
  if(CMAKE_HOST_WIN32 AND NOT _llvm_root AND DEPENDENCY_CACHE_ROOT)
    set(_llvm_root "${DEPENDENCY_CACHE_ROOT}/llvm-dev-23.1.3")
  endif()

  set(_deps_cache "${RECAST_DEPS_CACHE_DIR}")
  if(NOT _deps_cache AND DEPENDENCY_CACHE_ROOT)
    set(_deps_cache "${DEPENDENCY_CACHE_ROOT}")
  endif()

  set(_build_cache "${RECAST_HOST_BUILD_CACHE_DIR}")
  if(NOT _build_cache)
    if(DEPENDENCY_CACHE_BUILD_DIR)
      set(_build_cache "${DEPENDENCY_CACHE_BUILD_DIR}/host-tools")
    else()
      set(_build_cache "${CMAKE_BINARY_DIR}/recast-host-cache")
    endif()
  endif()

  set(_generator "${RECAST_HOST_GENERATOR}")
  if(NOT _generator)
    unset(_recast_ninja_probe CACHE)
    find_program(_recast_ninja_probe NAMES ninja NO_CMAKE_FIND_ROOT_PATH)
    if(_recast_ninja_probe)
      set(_generator "Ninja")
    else()
      set(_generator "${CMAKE_GENERATOR}")
    endif()
    unset(_recast_ninja_probe CACHE)
  endif()
  string(MAKE_C_IDENTIFIER "${_generator}" _gen_id)
  string(TOLOWER "${_gen_id}" _gen_id)

  set(_source_dir "${RECAST_TOOL_ROOT}")
  cmake_path(ABSOLUTE_PATH _source_dir NORMALIZE)
  set(_revision "source")
  find_package(Git QUIET)
  if(GIT_FOUND)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${_source_dir}" rev-parse HEAD
      RESULT_VARIABLE _git_rc
      OUTPUT_VARIABLE _git_rev
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
    if(_git_rc EQUAL 0 AND _git_rev)
      set(_revision "${_git_rev}")
    endif()
  endif()

  string(SHA256 _key
    "${_source_dir};${_revision};${CMAKE_HOST_SYSTEM_NAME};${CMAKE_HOST_SYSTEM_PROCESSOR};${_host_cxx};${_llvm_root};${_linker_cmake_args}")
  string(SUBSTRING "${_key}" 0 12 _key)

  set(_root "${_build_cache}/recast/${_gen_id}/${_key}")
  set(_build_dir "${_root}/build")
  set(_meta_dir "${_root}/metadata")

  set(_exe_suffix "")
  if(CMAKE_HOST_WIN32)
    set(_exe_suffix ".exe")
  endif()
  if(_generator MATCHES "Visual Studio|Xcode|Multi-Config")
    set(_binary "${_build_dir}/bin/Release/recast${_exe_suffix}")
  else()
    set(_binary "${_build_dir}/bin/recast${_exe_suffix}")
  endif()

  set(_cmake_args
    -DCMAKE_BUILD_TYPE=Release
    "-DRECAST_HOST_CXX=${_host_cxx}"
    "-DCMAKE_CXX_COMPILER=${_host_cxx}"
    -DRECAST_BUILD_DOCS=OFF
    -DBUILD_TESTING=OFF
    -DRECAST_STATIC_LIBCLANG=OFF)
  if(_host_cc)
    list(APPEND _cmake_args "-DCMAKE_C_COMPILER=${_host_cc}")
  endif()
  if(_link_flags)
    list(APPEND _cmake_args "-DCMAKE_EXE_LINKER_FLAGS=${_link_flags}")
  endif()
  if(_linker_cmake_args)
    list(APPEND _cmake_args ${_linker_cmake_args})
  endif()
  if(_deps_cache)
    list(APPEND _cmake_args "-DRECAST_DEPS_CACHE_DIR:PATH=${_deps_cache}")
  endif()
  if(_llvm_root)
    list(APPEND _cmake_args "-DRECAST_LLVM_DEV_ROOT:PATH=${_llvm_root}")
  endif()
  if(_cmake_utils_dir)
    list(APPEND _cmake_args "-DFETCHCONTENT_SOURCE_DIR_RECAST_CMAKE_UTILS:PATH=${_cmake_utils_dir}")
  endif()
  if(RECAST_HOST_EXTRA_CMAKE_ARGS)
    list(APPEND _cmake_args ${RECAST_HOST_EXTRA_CMAKE_ARGS})
  endif()

  set(${out_build_dir} "${_build_dir}" PARENT_SCOPE)
  set(${out_meta_dir} "${_meta_dir}" PARENT_SCOPE)
  set(${out_binary} "${_binary}" PARENT_SCOPE)
  set(${out_cmake_args} "${_cmake_args}" PARENT_SCOPE)
  set(${out_generator} "${_generator}" PARENT_SCOPE)
endfunction()

# recast_prepare_host([MIN_VERSION <ver>] [BUILD_IMMEDIATELY]
#   [BINARY_VARIABLE <var>])
#
# Resolves an existing/installed host Recast binary meeting MIN_VERSION (or
# RECAST_MIN_VERSION), or sets up a host build of the bundled Recast checkout.
# Creates the `recast-native` imported target and `recast` alias target, sets
# `RECAST_HOST_BINARY`, and optionally stores the binary path in
# <BINARY_VARIABLE>.
#
# Pass BUILD_IMMEDIATELY when the executable must exist on disk during configure
# (for example before configuring a child Emscripten/WASM build).
function(recast_prepare_host)
  cmake_parse_arguments(PARSE_ARGV 0 ARG "BUILD_IMMEDIATELY" "MIN_VERSION;BINARY_VARIABLE" "")
  if(ARG_UNPARSED_ARGUMENTS OR ARG_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "Invalid arguments for recast_prepare_host")
  endif()
  if(NOT RECAST_BACKEND STREQUAL "NATIVE")
    return()
  endif()

  set(_min_ver "${ARG_MIN_VERSION}")
  if(NOT _min_ver AND RECAST_MIN_VERSION)
    set(_min_ver "${RECAST_MIN_VERSION}")
  endif()

  # If already resolved and (when BUILD_IMMEDIATELY is set) already on disk, reuse it.
  if(RECAST_HOST_BINARY AND (NOT ARG_BUILD_IMMEDIATELY OR EXISTS "${RECAST_HOST_BINARY}"))
    if(ARG_BINARY_VARIABLE)
      set(${ARG_BINARY_VARIABLE} "${RECAST_HOST_BINARY}" PARENT_SCOPE)
    endif()
    return()
  endif()

  set(_managed FALSE)
  if(RECAST_NATIVE_BINARY)
    foreach(_cache_root IN ITEMS "${RECAST_HOST_BUILD_CACHE_DIR}" "${DEPENDENCY_CACHE_ROOT}" "${CMAKE_BINARY_DIR}/recast-host-cache")
      if(_cache_root)
        cmake_path(IS_PREFIX _cache_root "${RECAST_NATIVE_BINARY}" NORMALIZE _is_in_cache)
        if(_is_in_cache)
          set(_managed TRUE)
          break()
        endif()
      endif()
    endforeach()
  endif()

  set(_resolved_binary "")
  set(_need_host_build TRUE)

  if(RECAST_NATIVE_BINARY AND EXISTS "${RECAST_NATIVE_BINARY}" AND NOT _managed)
    recast_check_version("${RECAST_NATIVE_BINARY}" "${_min_ver}" _explicit_ok _explicit_ver)
    if(NOT _explicit_ok)
      set(_found_desc "${_explicit_ver}")
      if(NOT _found_desc)
        set(_found_desc "unknown version")
      endif()
      message(FATAL_ERROR
        "RECAST_NATIVE_BINARY ('${RECAST_NATIVE_BINARY}') is ${_found_desc}, "
        "which does not meet the minimum required recast version ${_min_ver}.")
    endif()
    message(STATUS "Using configured recast ${_explicit_ver}: ${RECAST_NATIVE_BINARY}")
    set(_resolved_binary "${RECAST_NATIVE_BINARY}")
    set(_need_host_build FALSE)
  elseif(RECAST_USE_INSTALLED)
    _recast_find_installed(_installed)
    if(_installed)
      recast_check_version("${_installed}" "${_min_ver}" _installed_ok _installed_ver)
      if(_installed_ok)
        message(STATUS "Using installed recast ${_installed_ver}: ${_installed}")
        set(_resolved_binary "${_installed}")
        set(_need_host_build FALSE)
      else()
        set(_found_desc "${_installed_ver}")
        if(NOT _found_desc)
          set(_found_desc "unknown version")
        endif()
        message(STATUS
          "Installed recast at ${_installed} (${_found_desc}) is below minimum "
          "${_min_ver}; building bundled recast")
      endif()
    endif()
  endif()

  if(_need_host_build)
    _recast_compute_host_build_config(
      _host_build_dir _host_meta_dir _host_binary _host_cmake_args _host_generator)
    set(_resolved_binary "${_host_binary}")

    if(ARG_BUILD_IMMEDIATELY)
      if(NOT EXISTS "${_host_binary}")
        execute_process(
          COMMAND "${CMAKE_COMMAND}"
            -S "${RECAST_TOOL_ROOT}"
            -B "${_host_build_dir}"
            -G "${_host_generator}"
            ${_host_cmake_args}
          RESULT_VARIABLE _cfg_rc
          OUTPUT_VARIABLE _cfg_out
          ERROR_VARIABLE _cfg_err)
        if(NOT _cfg_rc EQUAL 0)
          message(FATAL_ERROR
            "Native Recast host configure failed:\n${_cfg_out}\n${_cfg_err}")
        endif()
        execute_process(
          COMMAND "${CMAKE_COMMAND}"
            --build "${_host_build_dir}"
            --target recast
            --config Release
          RESULT_VARIABLE _bld_rc
          OUTPUT_VARIABLE _bld_out
          ERROR_VARIABLE _bld_err)
        if(NOT _bld_rc EQUAL 0 OR NOT EXISTS "${_host_binary}")
          message(FATAL_ERROR
            "Native Recast host build failed:\n${_bld_out}\n${_bld_err}")
        endif()
      endif()
    elseif(NOT TARGET recast-host)
      ExternalProject_Add(recast-host
        SOURCE_DIR "${RECAST_TOOL_ROOT}"
        BINARY_DIR "${_host_build_dir}"
        PREFIX "${_host_meta_dir}"
        CMAKE_GENERATOR "${_host_generator}"
        CMAKE_ARGS ${_host_cmake_args}
        BUILD_COMMAND "${CMAKE_COMMAND}" --build "<BINARY_DIR>" --target recast --config Release
        BUILD_ALWAYS TRUE
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS "${_host_binary}"
        USES_TERMINAL_CONFIGURE
        USES_TERMINAL_BUILD)
      ExternalProject_Add_Step(recast-host verify-version
        COMMAND "${_host_binary}" --version
        DEPENDEES build
        ALWAYS TRUE
        USES_TERMINAL)
    endif()
  endif()

  if(NOT TARGET recast-native)
    add_executable(recast-native IMPORTED GLOBAL)
    set_target_properties(recast-native PROPERTIES IMPORTED_LOCATION "${_resolved_binary}")
    if(TARGET recast-host)
      add_dependencies(recast-native recast-host)
    endif()
  endif()
  if(NOT TARGET recast)
    add_executable(recast ALIAS recast-native)
  endif()

  # Clear RECAST_NATIVE_BINARY so recast_targets() uses TARGET recast instead of
  # requiring the ExternalProject output file to exist at configure time.
  set(RECAST_NATIVE_BINARY "" CACHE FILEPATH "Recast host executable" FORCE)
  set(RECAST_HOST_BINARY "${_resolved_binary}" PARENT_SCOPE)
  if(ARG_BINARY_VARIABLE)
    set(${ARG_BINARY_VARIABLE} "${_resolved_binary}" PARENT_SCOPE)
  endif()
endfunction()
