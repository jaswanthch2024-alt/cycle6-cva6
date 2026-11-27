# The Cycle6 CVA6 core with a matchlib AXI4 port, as the library cycle6_core.
#
#   add_subdirectory(path/to/riscv-vp/core)
#   target_link_libraries(my_soc PRIVATE cycle6_core)
#   #include "cycle6/cycle6_cva6.h"
#
# Your target gets only core/include, matchlib and SystemC. The model's own
# headers stay private. SystemC and spdlog targets that already exist are used.
cmake_minimum_required(VERSION 3.10)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(cycle6_core CXX)
endif()
if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17) # the same standard SystemC is built with
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

get_filename_component(CYCLE6_ROOT "${CMAKE_CURRENT_SOURCE_DIR}" DIRECTORY)

set(MATCHLIB_ROOT "${CYCLE6_ROOT}/third_party/matchlib_kit" CACHE PATH "MatchLib kit used by the AXI builds")
get_filename_component(MATCHLIB_KIT "${MATCHLIB_ROOT}" ABSOLUTE)
if(NOT EXISTS "${MATCHLIB_KIT}/matchlib-main/cmod/include/axi/AxiArbiter.h")
  message(FATAL_ERROR "cycle6_core needs a matchlib kit at ${MATCHLIB_KIT}, see MATCHLIB_ROOT (missing).")
endif()
message(STATUS "MatchLib: ${MATCHLIB_KIT}")

if(NOT TARGET SystemC::systemc)
  option(USE_LOCAL_SYSTEMC "Use the vendored SystemC in systemc/ (OFF: use an installed SystemC)" ON)
  if(USE_LOCAL_SYSTEMC)
    add_subdirectory("${CYCLE6_ROOT}/systemc" "${CMAKE_CURRENT_BINARY_DIR}/systemc")
    if(NOT TARGET SystemC::systemc)
      add_library(SystemC::systemc ALIAS systemc)
    endif()
  else()
    list(APPEND CMAKE_MODULE_PATH "${CYCLE6_ROOT}/cmake")
    find_package(SystemC REQUIRED)
  endif()
endif()

if(NOT TARGET spdlog::spdlog AND NOT TARGET spdlog::spdlog_header_only)
  if(EXISTS "${CYCLE6_ROOT}/spdlog/CMakeLists.txt")
    add_subdirectory("${CYCLE6_ROOT}/spdlog" "${CMAKE_CURRENT_BINARY_DIR}/spdlog")
  else()
    find_package(spdlog CONFIG REQUIRED)
  endif()
endif()

# model/ holds the CPU's own headers, they stay private. The other .cpp files
# in src/ are only used by the VP's other CPU models.
add_library(cycle6_core
  src/cpu_handle.cpp
  src/CPU.cpp
  src/CPU_P64_6_Cycle.cpp
  src/Instruction.cpp
  src/MemoryInterface.cpp
  src/Performance.cpp
  src/Registers.cpp
)
set_property(TARGET cycle6_core PROPERTY POSITION_INDEPENDENT_CODE ON)
target_compile_features(cycle6_core PUBLIC cxx_std_17)

# What your code sees.
target_include_directories(cycle6_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  ${MATCHLIB_KIT}/matchlib_examples/include
  ${MATCHLIB_KIT}/matchlib-main/cmod/include
  ${MATCHLIB_KIT}/matchlib_connections-master/include
  ${MATCHLIB_KIT}/ac_types-master/include
  ${MATCHLIB_KIT}/ac_simutils-master/include
  ${MATCHLIB_KIT}/ac_math-master/include
  ${MATCHLIB_KIT}/rapidjson-master/include
  ${MATCHLIB_KIT}/Boost-Preprocessor-master/include
)
target_compile_definitions(cycle6_core PUBLIC
  CONNECTIONS_ACCURATE_SIM=1 HLS_CATAPULT=1 ENABLE_AC_VCD_TRACE=0)

# Only for building the model itself.
target_include_directories(cycle6_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/model")
target_compile_definitions(cycle6_core PRIVATE
  ENABLE_PIPELINED_ISS=1 ENABLE_CYCLE6_MODEL=1 ENABLE_AXI_CONTENTION=1 ENABLE_AXI_PORT=1
  SC_ALLOW_DEPRECATED_IEEE_API)

target_link_libraries(cycle6_core PUBLIC SystemC::systemc)
if(TARGET spdlog::spdlog)
  target_link_libraries(cycle6_core PRIVATE spdlog::spdlog)
else()
  target_link_libraries(cycle6_core PRIVATE spdlog::spdlog_header_only)
endif()
if(NOT MSVC)
  target_compile_options(cycle6_core PRIVATE -O3 -g -Wno-unused-parameter -Wno-unused-variable
                         -Wno-deprecated-declarations)
endif()
