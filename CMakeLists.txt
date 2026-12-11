cmake_minimum_required(VERSION 3.25.2)

set(SCHNEK_VERSION 1.2.0)

# set the project name
project(Schnek VERSION ${SCHNEK_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(MPI_CXX_SKIP_MPICXX TRUE)

find_package(MPI COMPONENTS CXX)
find_package(HDF5 COMPONENTS C)
find_package(Kokkos CONFIG)
find_package(Boost REQUIRED)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_FLAGS "-Wall -Wextra")
set(CMAKE_CXX_FLAGS_DEBUG "-g")
set(CMAKE_CXX_FLAGS_RELEASE "-O3")

# add the library
add_library(schnek SHARED
    src/diagnostic/diagnostic.cpp
    src/diagnostic/hdfdiagnostic.cpp
    src/decomposition/mpi_context.cpp
    src/functions.cpp
    src/grid/mpisubdivision.cpp
    src/parser/deckscanner.cpp
    src/parser/parser.cpp
    src/parser/parsertoken.cpp
    src/tools/literature.cpp
    src/util/exceptions.cpp
    src/util/factor.cpp
    src/variables/blockclasses.cpp
    src/variables/block.cpp
    src/variables/blockparameters.cpp
    src/variables/dependencies.cpp
    src/variables/function_expression.cpp
    src/variables/variables.cpp
)

target_include_directories(schnek
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/src>
    $<INSTALL_INTERFACE:include>
)

target_compile_features(schnek PUBLIC cxx_std_17)

target_compile_options(schnek PRIVATE
  -Wall -Wextra
)

target_link_libraries(schnek
  PUBLIC
    Boost::boost
)

if(MPI_CXX_FOUND)
  target_link_libraries(schnek PUBLIC MPI::MPI_CXX)
endif()

if(HDF5_FOUND)
  target_link_libraries(schnek PUBLIC HDF5::HDF5)
endif()

function(schnek_mark_kokkos_target target_name)
  if(Kokkos_FOUND AND Kokkos_COMPILE_LANGUAGE)
    set_property(TARGET ${target_name} PROPERTY
      ${Kokkos_COMPILE_LANGUAGE}_ARCHITECTURES
      ${Kokkos_${Kokkos_COMPILE_LANGUAGE}_ARCHITECTURES}
    )

    set_property(TARGET ${target_name} PROPERTY
      ${Kokkos_COMPILE_LANGUAGE}_STANDARD
      ${Kokkos_${Kokkos_COMPILE_LANGUAGE}_STANDARD}
    )
  endif()
endfunction()

if(Kokkos_FOUND)
  message(STATUS "Kokkos_VERSION = ${Kokkos_VERSION}")
  message(STATUS "Kokkos_DIR = ${Kokkos_DIR}")
  message(STATUS "Kokkos_COMPILE_LANGUAGE = ${Kokkos_COMPILE_LANGUAGE}")
  message(STATUS "Kokkos_CUDA_ARCHITECTURES = ${Kokkos_CUDA_ARCHITECTURES}")
  message(STATUS "Kokkos_CUDA_STANDARD = ${Kokkos_CUDA_STANDARD}")
  message(STATUS "CMAKE_CUDA_ARCHITECTURES = ${CMAKE_CUDA_ARCHITECTURES}")

  target_link_libraries(schnek PUBLIC Kokkos::kokkos)
  target_compile_definitions(schnek PUBLIC KOKKOS_DEPENDENCE)

  message(STATUS "Kokkos_COMPILE_LANGUAGE = ${Kokkos_COMPILE_LANGUAGE}")

  if(Kokkos_COMPILE_LANGUAGE)
    enable_language(${Kokkos_COMPILE_LANGUAGE})
  endif()
  schnek_mark_kokkos_target(schnek)
endif()

# Uncomment to see all defined variables

# get_cmake_property(_variableNames VARIABLES)
# list (SORT _variableNames)
# foreach (_variableName ${_variableNames})
#     message(STATUS "${_variableName}=${${_variableName}}")
# endforeach()

set(SCHNEK_HAVE_HDF5 ${HDF5_FOUND})
set(SCHNEK_HAVE_MPI ${MPI_FOUND})
set(SCHNEK_USE_HDF_PARALLEL ${HDF5_IS_PARALLEL})
set(SCHNEK_HAVE_KOKKOS ${Kokkos_FOUND})

set(include_dest_root "include")
set(include_dest "${include_dest_root}/schnek")
set(lib_dest_root "lib")
set(lib_dest "${lib_dest_root}/schnek")

configure_file(src/config.hpp.in src/config.hpp)

install(TARGETS schnek 
  EXPORT schnek 
  LIBRARY DESTINATION "${lib_dest_root}"
  INCLUDES DESTINATION "${include_dest_root}")
install(DIRECTORY src/ DESTINATION "${include_dest}" FILES_MATCHING PATTERN "*.hpp")
install(DIRECTORY src/ DESTINATION "${include_dest}" FILES_MATCHING PATTERN "*.t")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/src/config.hpp" DESTINATION "${include_dest}")
install(EXPORT schnek DESTINATION "${lib_dest}")
install(FILES schnek-config.cmake DESTINATION "${lib_dest_root}/schnek")

###########################################################
# Unit Tests

include(CTest)

# Add test executable
add_executable (schnek_tests EXCLUDE_FROM_ALL
    testsuite/main.cpp
    testsuite/test_array.cpp
    testsuite/test_arrayexpression.cpp
    testsuite/test_parser.cpp
    testsuite/test_range.cpp
    testsuite/utility.cpp
    testsuite/decomposition/test_domaindecomposition.cpp
    testsuite/decomposition/mpi_test_context.cpp
    testsuite/decomposition/test_mpi_cartesian_decomposition.cpp
    testsuite/decomposition/test_kokkos_exchange.cpp
    testsuite/decomposition/test_for_each_cell.cpp
    testsuite/decomposition/test_fill_field.cpp
    testsuite/decomposition/test_serial_decomposition.cpp
    testsuite/decomposition/detail/test_grid_factory.cpp
    testsuite/decomposition/detail/test_grid_transfer.cpp
    testsuite/decomposition/detail/test_grid_visitor.cpp
    testsuite/decomposition/detail/test_particle_factory.cpp
    testsuite/diagnostic/test_hdfdiagnostic.cpp
    testsuite/generic/test_typelist.cpp
    testsuite/grid/test_c_storage.cpp
    testsuite/grid/test_fortran_storage.cpp
    testsuite/grid/test_kokkos_storage.cpp
    testsuite/grid/test_range_c_iteration.cpp
    testsuite/grid/test_range_fortran_iteration.cpp
    testsuite/grid/test_range_kokkos_iteration.cpp
    testsuite/grid/concepts/test_concepts.cpp
    testsuite/particle/test_block_particle_container.cpp
    testsuite/particle/test_cell_binning.cpp
)

if(Kokkos_FOUND)
  target_sources(schnek_tests PRIVATE
      testsuite/decomposition/test_kokkos_redistribution.cpp
      testsuite/particle/test_dense_kokkos_particle_container.cpp
      testsuite/particle/test_device_blocked_particle_container.cpp
  )

  set_source_files_properties(
      testsuite/main.cpp
      testsuite/utility.cpp
      testsuite/decomposition/mpi_test_context.cpp
      testsuite/decomposition/test_domaindecomposition.cpp
      testsuite/decomposition/test_for_each_cell.cpp
      testsuite/decomposition/test_fill_field.cpp
      testsuite/decomposition/test_kokkos_exchange.cpp
      testsuite/decomposition/test_kokkos_redistribution.cpp
      testsuite/decomposition/test_mpi_cartesian_decomposition.cpp
      testsuite/decomposition/test_serial_decomposition.cpp
      testsuite/decomposition/detail/test_grid_transfer.cpp
      testsuite/decomposition/detail/test_particle_factory.cpp
      testsuite/particle/test_block_particle_container.cpp
      testsuite/particle/test_dense_kokkos_particle_container.cpp
      testsuite/particle/test_device_blocked_particle_container.cpp
      testsuite/diagnostic/test_hdfdiagnostic.cpp
      testsuite/grid/test_kokkos_storage.cpp
      testsuite/grid/test_range_kokkos_iteration.cpp
      PROPERTIES LANGUAGE ${Kokkos_COMPILE_LANGUAGE}
  )
  
  schnek_mark_kokkos_target(schnek_tests)
endif()

target_link_libraries(schnek_tests PRIVATE schnek)
target_compile_features(schnek_tests PRIVATE cxx_std_17)

add_test(NAME test COMMAND schnek_tests)
enable_testing()

if(MPI_CXX_FOUND)
  add_executable(schnek_mpi_tests EXCLUDE_FROM_ALL
      testsuite/decomposition/mpi_integration_main.cpp
      testsuite/decomposition/test_mpi_integration.cpp
  )
  target_link_libraries(schnek_mpi_tests PRIVATE schnek)
  target_compile_features(schnek_mpi_tests PRIVATE cxx_std_17)

  if(Kokkos_FOUND)
    if(Kokkos_COMPILE_LANGUAGE)
      set_source_files_properties(
          testsuite/decomposition/mpi_integration_main.cpp
          testsuite/decomposition/test_mpi_integration.cpp
          PROPERTIES LANGUAGE ${Kokkos_COMPILE_LANGUAGE}
      )
    endif()
    schnek_mark_kokkos_target(schnek_mpi_tests)
  endif()

  foreach(process_count IN ITEMS 2 4)
    add_test(
        NAME mpi_np${process_count}
        COMMAND ${MPIEXEC_EXECUTABLE} ${MPIEXEC_NUMPROC_FLAG} ${process_count} ${MPIEXEC_PREFLAGS}
                $<TARGET_FILE:schnek_mpi_tests> ${MPIEXEC_POSTFLAGS}
    )
    set_tests_properties(mpi_np${process_count} PROPERTIES
        PROCESSORS ${process_count}
        TIMEOUT 60
        ENVIRONMENT "OMPI_ALLOW_RUN_AS_ROOT=1;OMPI_ALLOW_RUN_AS_ROOT_CONFIRM=1"
    )
  endforeach()
endif()

if(Kokkos_FOUND AND MPI_CXX_FOUND AND Kokkos_COMPILE_LANGUAGE STREQUAL "CUDA")
  add_test(
      NAME kokkos_redistribution_cuda_two_rank
      COMMAND ${MPIEXEC_EXECUTABLE} ${MPIEXEC_NUMPROC_FLAG} 2 ${MPIEXEC_PREFLAGS}
              $<TARGET_FILE:schnek_tests> ${MPIEXEC_POSTFLAGS}
              --run_test=domain_decomposition/kokkos_redistribution/rebalance_cuda_space_two_rank_real_mpi_1d_2d
  )
  set_tests_properties(kokkos_redistribution_cuda_two_rank PROPERTIES
      LABELS gpu
      PROCESSORS 2
  )
endif()

if(Kokkos_FOUND)
  # Particle container benchmark (EXCLUDE_FROM_ALL; build with `make schnek_particle_bench`).
  execute_process(
      COMMAND git describe --always --dirty
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      OUTPUT_VARIABLE SCHNEK_GIT_REVISION
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
  )
  if(NOT SCHNEK_GIT_REVISION)
    set(SCHNEK_GIT_REVISION "unknown")
  endif()
  if(NOT CMAKE_BUILD_TYPE)
    set(SCHNEK_BUILD_TYPE_NAME "unspecified")
  else()
    set(SCHNEK_BUILD_TYPE_NAME "${CMAKE_BUILD_TYPE}")
  endif()

  add_executable(schnek_particle_bench EXCLUDE_FROM_ALL
      benchmarks/particle_container_bench.cpp
  )
  set_source_files_properties(
      benchmarks/particle_container_bench.cpp
      PROPERTIES LANGUAGE ${Kokkos_COMPILE_LANGUAGE}
  )
  target_compile_definitions(schnek_particle_bench PRIVATE
      SCHNEK_BENCH_GIT_REVISION="${SCHNEK_GIT_REVISION}"
      SCHNEK_BENCH_BUILD_TYPE="${SCHNEK_BUILD_TYPE_NAME}"
  )
  target_link_libraries(schnek_particle_bench PRIVATE schnek)
  target_compile_features(schnek_particle_bench PRIVATE cxx_std_17)
  schnek_mark_kokkos_target(schnek_particle_bench)
endif()

