cmake_minimum_required(VERSION 3.16)
project(tiered_index_migration CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ─── Build type ───────────────────────────────────────────────
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# ─── Compiler flags ───────────────────────────────────────────
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -DNDEBUG")
set(CMAKE_CXX_FLAGS_DEBUG   "-O0 -g -fsanitize=address,undefined")

# ─── Include dirs ─────────────────────────────────────────────
include_directories(include)

# ─── Optional: libnuma ────────────────────────────────────────
# If libnuma is present, real NUMA migration is enabled.
# Without it, the code compiles and runs with simulated placement.
find_library(NUMA_LIB numa)
if(NUMA_LIB)
  message(STATUS "libnuma found: ${NUMA_LIB}  →  real NUMA migration enabled")
  add_compile_definitions(NUMA_AVAILABLE)
  set(EXTRA_LIBS ${NUMA_LIB})
else()
  message(STATUS "libnuma NOT found  →  simulation mode (no real page migration)")
  set(EXTRA_LIBS "")
endif()

# ─── Executables ──────────────────────────────────────────────

# Pre-experiment: hotness distribution
add_executable(exp_hotness
    exp_hotness_distribution.cpp)
target_link_libraries(exp_hotness ${EXTRA_LIBS})

# Workload generator
add_executable(gen_workload
    gen_workload.cpp)
target_link_libraries(gen_workload ${EXTRA_LIBS})

# Main benchmark (all 4 methods)
add_executable(benchmark
    benchmark.cpp)
target_link_libraries(benchmark ${EXTRA_LIBS})

# Sensitivity analysis
add_executable(exp_sensitivity
    exp_sensitivity.cpp)
target_link_libraries(exp_sensitivity ${EXTRA_LIBS})

# ─── Install targets (optional) ───────────────────────────────
install(TARGETS exp_hotness gen_workload benchmark exp_sensitivity
        RUNTIME DESTINATION bin)
