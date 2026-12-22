cmake_minimum_required(VERSION 3.10)
project(pinsight)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_VERBOSE_MAKEFILE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to an optimized build with debug info (-O2 -g).  PInsight runs inside
# the application on every traced event, so an unoptimized library inflates the
# overhead it reports (measured 2026-12: its own per-event cost is roughly 1.4x
# to 1.8x higher at -O0).  Until 2026-12 this file forced Debug, which also
# made -DCMAKE_BUILD_TYPE on the command line have no effect.
# For debugging: cmake -DCMAKE_BUILD_TYPE=Debug ..
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING
        "Build type: RelWithDebInfo (default), Release, Debug, MinSizeRel" FORCE)
endif()
message(STATUS "PInsight build type: ${CMAKE_BUILD_TYPE}")

set(PINSIGHT_VERSION_MAJOR 0)
set(PINSIGHT_VERSION_MINOR 1)
set(PINSIGHT_VERSION ${PINSIGHT_VERSION_MAJOR}.${PINSIGHT_VERSION_MINOR})

option(PINSIGHT_OPENMP       "Build with OpenMP support"       TRUE)
option(PINSIGHT_MPI          "Build with MPI support"          TRUE)
option(PINSIGHT_CUDA         "Build with CUDA support"         TRUE)
option(PINSIGHT_HIP          "Build with HIP/ROCm support"     FALSE)
option(PINSIGHT_ENERGY       "Build with Energy tracing"       FALSE)
option(PINSIGHT_ENERGY_AMD_GPU "AMD GPU/APU energy via AMD-SMI" FALSE)
option(PINSIGHT_ENERGY_VARIORUM "Node energy via Variorum (portable, stub)" FALSE)
# The calling context of a record: the chain of calls that led to it, as the
# id of a node of a call tree (src/calling_context.h). Built in by default;
# at run time it is off unless the configuration turns it on.
option(PINSIGHT_CALLING_CONTEXT "Build with calling context support" TRUE)
# The thread-local pointer to a thread's object in the initial-exec TLS model:
# read with two loads and no call. Needs 16 bytes of the static TLS
# area when libpinsight.so is loaded with dlopen (OMP_TOOL_LIBRARIES, Python).
option(PINSIGHT_THREAD_TLS_INITIAL_EXEC "Thread pointer in the initial-exec TLS model" FALSE)
if (PINSIGHT_THREAD_TLS_INITIAL_EXEC)
    add_compile_definitions(PINSIGHT_THREAD_TLS_INITIAL_EXEC)
endif()
option(PINSIGHT_PYTHON       "Build with Python tracing support" FALSE)

# Backend-specific energy options imply the master PINSIGHT_ENERGY flag.
# This MUST happen before configure_file() below, or pinsight_config.h is
# generated from the stale cached value and the energy code is compiled in
# but never invoked (enter_exit.c's #ifdef PINSIGHT_ENERGY sees it undefined).
if (PINSIGHT_ENERGY_AMD_GPU OR PINSIGHT_ENERGY_VARIORUM)
    set(PINSIGHT_ENERGY TRUE)
endif()

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/pinsight_config.h.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/src/pinsight_config.h" @ONLY)

set(SOURCE_FILES
        src/pinsight.h
        src/pinsight.c
        src/pinsight_thread.h
        src/pinsight_thread.c
        src/pinsight_control_thread.h
        src/pinsight_control_thread.c
        src/bitset.c
        src/bitset.h
        src/trace_config.c
        src/trace_config_parse.c
        src/trace_config.h
        src/pinsight_sampler.c
        src/pinsight_sampler.h
        src/trace_domain_dsl.h
        src/trace_domain_loader.h
        src/trace_domain_loader.c
        src/enter_exit.c
        src/enter_exit_lttng_ust_tracepoint.h
        src/manifest.c
        src/manifest.h
        src/manifest_lttng_ust_tracepoint.h
        src/pinsight_thread_record.c
        src/pinsight_thread_lttng_ust_tracepoint.h
        src/common_tp_fields_global_lttng_ust_tracepoint.h
        src/app_knob.h
        src/app_knob.c
        )

## For OpenMP, PInsight requires OMPT support in an OpenMP runtime. But buidling PInsight only needs omp.h and ompt.h,
## i.e. no need libomp.so, or -fopenmp flag when compiling or linking PInsight.
if (PINSIGHT_OPENMP)
#    find_package(OpenMP REQUIRED)
#    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${OpenMP_CXX_FLAGS}")
    # if not hardcode here, should be set in cmake as -DOMPLIB_INSTALL=/home/yanyh/tools/llvm-openmp-install
    # only omp.h and ompt.h are needed for building
    set(OPENMP_INCLUDE_PATH "src" CACHE PATH
            "Path to an include folder that contains omp.h and omp-tools.h headers for OpenMP support. By default, the two headers files are provided.")

    include_directories(${OPENMP_INCLUDE_PATH})
    list(APPEND SOURCE_FILES
            src/ompt_lttng_ust_tracepoint.h
            src/ompt_callback.c
            src/trace_domain_OpenMP.h
            )
    # libomp to link (libpinsight calls omp_get_thread_num): the linker's
    # default paths first, so a machine whose libomp.so is there links as with
    # '-lomp'; else an LLVM installation's lib folder (Ubuntu's libomp-dev puts
    # libomp.so only in /usr/lib/llvm-<N>/lib); or -DPINSIGHT_OMP_LIBRARY=path
    file(GLOB PINSIGHT_LLVM_LIB_DIRS /usr/lib/llvm-*/lib /usr/local/opt/llvm/lib)
    find_library(PINSIGHT_OMP_LIBRARY NAMES omp
                 PATHS ${PINSIGHT_LLVM_LIB_DIRS} ENV LIBRARY_PATH)
    if (NOT PINSIGHT_OMP_LIBRARY)
        message(FATAL_ERROR "PINSIGHT_OPENMP: libomp (libomp.so) not found: install "
                "LLVM's OpenMP runtime (Ubuntu: libomp-dev), set "
                "-DPINSIGHT_OMP_LIBRARY=/path/to/libomp.so, or -DPINSIGHT_OPENMP=OFF")
    endif()
endif()

## MPI implementation supporting PMPI
if (PINSIGHT_MPI)
    find_package(MPI REQUIRED)
    include_directories(${MPI_C_INCLUDE_PATH} ${MPI_CXX_INCLUDE_PATH})
    #list(APPEND PINSIGHT_EXTERNAL_LIBS ${MPI_C_LIBRARIES} ${MPI_CXX_LIBRARIES})
    list(APPEND SOURCE_FILES
            src/pmpi_lttng_ust_tracepoint.h
            src/pmpi_mpi.c
            src/trace_domain_MPI.h
            )
endif()

## CUDA support, which requires cupti
if (PINSIGHT_CUDA)
    find_package(CUDAToolkit REQUIRED)
    
    include_directories(${CUDAToolkit_INCLUDE_DIRS})
    list(APPEND SOURCE_FILES
            src/cupti_lttng_ust_tracepoint.h
            src/cupti_callback.c
            src/trace_domain_CUDA.h
            )
endif()

## HIP/ROCm support via ROCTracer
if (PINSIGHT_HIP)
    # ROCM_PATH defaults to /opt/rocm if not set in the environment
    if (NOT DEFINED ROCM_PATH)
        set(ROCM_PATH "$ENV{ROCM_PATH}")
        if (NOT ROCM_PATH)
            set(ROCM_PATH "/opt/rocm")
        endif()
    endif()

    find_package(hip REQUIRED HINTS ${ROCM_PATH})

    find_library(ROCTRACER_LIB
        NAMES roctracer64 roctracer
        HINTS ${ROCM_PATH}/lib ${ROCM_PATH}/lib64
        REQUIRED)

    include_directories(${ROCM_PATH}/include)
    list(APPEND SOURCE_FILES
        src/roctracer_lttng_ust_tracepoint.h
        src/roctracer_callback.c
        src/trace_domain_HIP.h
        )
endif()

## Calling context: the walk of the stack uses _Unwind_Backtrace of the
## compiler's runtime library, no other library is needed.
if (PINSIGHT_CALLING_CONTEXT)
    list(APPEND SOURCE_FILES
            src/calling_context.h
            src/calling_context.c
            src/calling_context_lttng_ust_tracepoint.h
            )
endif()

## Energy tracing — dedicated energy.c coordinator + pluggable backends, each
## behind its own option, all emitting through one LTTng provider.
##   CPU (powercap/amd_energy) : sysfs, no external library
##   AMD GPU/APU               : AMD-SMI  (PINSIGHT_ENERGY_AMD_GPU)
##   Node (Variorum, stub)     : libvariorum (PINSIGHT_ENERGY_VARIORUM)
## GPU/Variorum options imply PINSIGHT_ENERGY (enforced before configure_file,
## near the option() declarations). The old RAPL piggy-back code (src/rapl.*)
## has been removed.
if (PINSIGHT_ENERGY)
    list(APPEND SOURCE_FILES
            src/energy.c
            src/energy.h
            src/energy_backend.h
            src/energy_sysfs.c
            src/energy_amd_smi.c
            src/energy_variorum.c
            src/energy_lttng_ust_tracepoint.h
            )
    if (PINSIGHT_ENERGY_AMD_GPU)
        # ROCM_PATH defaults to /opt/rocm if not set in the environment
        if (NOT DEFINED ROCM_PATH)
            set(ROCM_PATH "$ENV{ROCM_PATH}")
            if (NOT ROCM_PATH)
                set(ROCM_PATH "/opt/rocm")
            endif()
        endif()
        # Only the amdsmi.h header is needed at build time — libamd_smi is loaded
        # at runtime with dlopen(RTLD_LOCAL) (see energy_amd_smi.c) to avoid its
        # amd::smi:: symbols colliding with the host stack's librocm_smi64 (hwloc).
        if (NOT EXISTS "${ROCM_PATH}/include/amd_smi/amdsmi.h")
            message(FATAL_ERROR "PINSIGHT_ENERGY_AMD_GPU=TRUE but ${ROCM_PATH}/include/amd_smi/amdsmi.h not found")
        endif()
        include_directories(${ROCM_PATH}/include)
        list(APPEND ENERGY_LIBS ${CMAKE_DL_LIBS})  # dlopen/dlsym
    endif()
    if (PINSIGHT_ENERGY_VARIORUM)
        find_library(VARIORUM_LIB variorum)
        if (VARIORUM_LIB)
            list(APPEND ENERGY_LIBS ${VARIORUM_LIB})
        else()
            message(WARNING "PINSIGHT_ENERGY_VARIORUM=TRUE but libvariorum not found; backend stub will not link a library")
        endif()
    endif()
endif()


add_library(pinsight SHARED ${SOURCE_FILES})
include_directories(${CMAKE_CURRENT_BINARY_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(pinsight m dl lttng-ust pthread)

if (PINSIGHT_OPENMP)
    target_link_libraries(pinsight ${PINSIGHT_OMP_LIBRARY})
endif()

if (PINSIGHT_MPI)
	# Use the find_package(MPI) imported target rather than a hardcoded -lmpi:
	# portable across OpenMPI/MPICH and Cray MPICH (whose lib is libmpi_cray.so,
	# not libmpi.so).
	target_link_libraries(pinsight MPI::MPI_C)
endif()

if (PINSIGHT_CUDA)
    target_link_libraries(pinsight CUDA::cudart CUDA::cupti)
endif()

if (PINSIGHT_HIP)
    target_link_libraries(pinsight hip::host ${ROCTRACER_LIB})
    target_compile_definitions(pinsight PRIVATE PINSIGHT_HIP)
endif()

if (PINSIGHT_ENERGY AND ENERGY_LIBS)
    target_link_libraries(pinsight ${ENERGY_LIBS})
endif()

## Python tracing via sys.monitoring (PEP 669, Python 3.12+)
## Must come after add_library(pinsight) since _pinsight_python links against it.
if (PINSIGHT_PYTHON)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pysysmon_globals.c: domain globals + pysysmon_get_thread_id.
    # No Python.h dependency — compiled into libpinsight.so so the symbols
    # are present when the constructor calls register_Python_trace_domain().
    target_sources(pinsight PRIVATE src/pysysmon_globals.c src/trace_domain_Python.h)
    Python3_add_library(_pinsight_python MODULE src/pysysmon_callback.c src/pysysmon_sampler.c)
    target_include_directories(_pinsight_python PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(_pinsight_python PRIVATE pinsight lttng-ust)

    # Copy the Python launcher to the build directory for easy testing
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/pinsight.py
                   ${CMAKE_CURRENT_BINARY_DIR}/pinsight/__init__.py COPYONLY)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/pinsight.py
                   ${CMAKE_CURRENT_BINARY_DIR}/pinsight/__main__.py COPYONLY)
endif()


install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/src/pinsight_config.h
        DESTINATION include)

install(TARGETS pinsight
        LIBRARY DESTINATION lib
        )

message("============================================================")
if (PINSIGHT_OPENMP)
    message("Build with OpenMP Support:     TRUE")
    message("    OPENMP_INCLUDE_PATH: ${OPENMP_INCLUDE_PATH}")
    message("    PINSIGHT_OMP_LIBRARY: ${PINSIGHT_OMP_LIBRARY}")
else()
    message("Build with OpenMP Support:     FALSE")
endif()

if (PINSIGHT_MPI)
    message("Build with MPI Support:        TRUE")
#    message("    MPI_C_INCLUDE_PATH: ${MPI_C_INCLUDE_PATH}")
#    message("    MPI_CXX_INCLUDE_PATH: ${MPI_CXX_INCLUDE_PATH}")
else()
    message("Build with MPI Support:        FALSE")
endif()

if (PINSIGHT_CUDA)
    message("Build with CUDA Support:       TRUE")
    message("    CUDA_TOOLKIT_ROOT_DIR: ${CUDAToolkit_BIN_DIR}/..")
else()
    message("Build with CUDA Support:       FALSE")
endif()
if (PINSIGHT_HIP)
    message("Build with HIP/ROCm Support:   TRUE")
    message("    ROCM_PATH: ${ROCM_PATH}")
    message("    ROCTRACER_LIB: ${ROCTRACER_LIB}")
else()
    message("Build with HIP/ROCm Support:   FALSE")
endif()
if (PINSIGHT_CALLING_CONTEXT)
    message("Build with calling context:    TRUE")
else()
    message("Build with calling context:    FALSE")
endif()
if (PINSIGHT_PYTHON)
    message("Build with Python Support:     TRUE (Python ${Python3_VERSION})")
    message("    Python3_EXECUTABLE: ${Python3_EXECUTABLE}")
else()
    message("Build with Python Support:     FALSE")
endif()
message("============================================================")
set(test_config_parser_sources
    test/trace_config_parse/test_config_parser.c
    src/trace_config_parse.c
    src/trace_config.c
    src/bitset.c
    src/trace_domain_loader.c
    src/app_knob.c
)
if (PINSIGHT_PYTHON)
    # pysysmon_globals.c keeps the Python thread number in the thread registry
    list(APPEND test_config_parser_sources src/pysysmon_globals.c src/pinsight_thread.c)
endif()
add_executable(test_config_parser ${test_config_parser_sources})
target_include_directories(test_config_parser PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR}/src)
target_link_libraries(test_config_parser m ${CMAKE_DL_LIBS})

# Tests that need no LTTng session, run by 'ctest' in the build directory
# (and by CI). The other tests are scripts that record a session: see
# test/README.md. Exit status 77 is a test that could not run.
enable_testing()
add_test(NAME config_parser COMMAND test_config_parser)
set_tests_properties(config_parser PROPERTIES
    ENVIRONMENT "PINSIGHT_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME thread_registry
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test/thread_registry/thread_registry_test.sh)
set_tests_properties(thread_registry PROPERTIES
    ENVIRONMENT "PINSIGHT_BUILD=${CMAKE_CURRENT_BINARY_DIR}"
    SKIP_RETURN_CODE 77)
