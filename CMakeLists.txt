cmake_minimum_required(VERSION 3.20)
project(OptiGuard LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

# Parse LLVM compile definitions safely into a CMake list
separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})

# ---------------------------------------------------------------------------
# OptiGuard Pass Plugin (libOptiGuard.so)
# ---------------------------------------------------------------------------
add_library(OptiGuard SHARED
  src/PluginRegister.cpp
  src/RedundantGuardElim.cpp
  src/HotPathProfiler.cpp
)

set_target_properties(OptiGuard PROPERTIES
  OUTPUT_NAME "OptiGuard"
  POSITION_INDEPENDENT_CODE ON
)

target_include_directories(OptiGuard
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Mark LLVM headers as SYSTEM so -Werror only enforces strictness on our code
target_include_directories(OptiGuard SYSTEM
  PRIVATE
    ${LLVM_INCLUDE_DIRS}
)

target_compile_definitions(OptiGuard
  PRIVATE
    ${LLVM_DEFINITIONS_LIST}
)

if(MSVC)
  target_compile_options(OptiGuard PRIVATE /W4 /WX)
else()
  target_compile_options(OptiGuard PRIVATE -Wall -Wextra -Werror)
endif()

if(NOT LLVM_ENABLE_RTTI)
  if(MSVC)
    target_compile_options(OptiGuard PRIVATE /GR-)
  else()
    target_compile_options(OptiGuard PRIVATE -fno-rtti)
  endif()
endif()

# On macOS, allow undefined symbols resolved dynamically by opt/clang at load time.
# On Linux, shared libraries allow unresolved symbols by default.
if(APPLE)
  target_link_options(OptiGuard PRIVATE "-undefined" "dynamic_lookup")
elseif(WIN32)
  llvm_map_components_to_libnames(OPTIGUARD_LLVM_LIBS
    Core Support Analysis Passes TransformUtils
  )
  target_link_libraries(OptiGuard PRIVATE ${OPTIGUARD_LLVM_LIBS})
endif()

# ---------------------------------------------------------------------------
# Minimal C Runtime Library (liboptiguard_rt.a)
# ---------------------------------------------------------------------------
add_library(optiguard_rt STATIC
  runtime/profiler_rt.c
)

set_target_properties(optiguard_rt PROPERTIES
  OUTPUT_NAME "optiguard_rt"
  POSITION_INDEPENDENT_CODE ON
)

if(MSVC)
  target_compile_options(optiguard_rt PRIVATE /W4 /WX)
else()
  target_compile_options(optiguard_rt PRIVATE -Wall -Wextra -Werror)
endif()

# ---------------------------------------------------------------------------
# llvm-lit + FileCheck Regression Test Suite (check-optiguard)
# ---------------------------------------------------------------------------
find_program(OPTIGUARD_LIT
  NAMES llvm-lit lit
  HINTS ${LLVM_TOOLS_BINARY_DIR}
)
find_program(OPTIGUARD_OPT
  NAMES opt
  HINTS ${LLVM_TOOLS_BINARY_DIR}
)
find_program(OPTIGUARD_FILECHECK
  NAMES FileCheck
  HINTS ${LLVM_TOOLS_BINARY_DIR}
)
find_program(OPTIGUARD_CLANG
  NAMES clang
  HINTS ${LLVM_TOOLS_BINARY_DIR}
)

if(OPTIGUARD_LIT AND OPTIGUARD_OPT AND OPTIGUARD_FILECHECK)
  set(OPTIGUARD_PLUGIN_PATH "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_SHARED_LIBRARY_PREFIX}OptiGuard${CMAKE_SHARED_LIBRARY_SUFFIX}")
  set(OPTIGUARD_RUNTIME_PATH "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}optiguard_rt${CMAKE_STATIC_LIBRARY_SUFFIX}")
  set(OPTIGUARD_TEST_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/test")
  set(OPTIGUARD_TEST_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/test")

  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/test/lit.site.cfg.py.in"
    "${CMAKE_CURRENT_BINARY_DIR}/test/lit.site.cfg.py"
    @ONLY
  )

  add_custom_target(check-optiguard
    COMMAND ${OPTIGUARD_LIT} -v
      -Dplugin_path=$<TARGET_FILE:OptiGuard>
      -Druntime_path=$<TARGET_FILE:optiguard_rt>
      "${CMAKE_CURRENT_BINARY_DIR}/test"
    DEPENDS OptiGuard optiguard_rt
    COMMENT "Running OptiGuard llvm-lit + FileCheck regression suite"
    USES_TERMINAL
  )
else()
  message(WARNING
    "llvm-lit, opt, or FileCheck not found (found lit='${OPTIGUARD_LIT}', "
    "opt='${OPTIGUARD_OPT}', FileCheck='${OPTIGUARD_FILECHECK}'). "
    "Target 'check-optiguard' will not be configured."
  )
endif()

# ---------------------------------------------------------------------------
# Install rules
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
install(TARGETS OptiGuard optiguard_rt
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
