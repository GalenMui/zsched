cmake_minimum_required(VERSION 3.16)
project(zsched C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Charter §4.2: warnings are errors in project-owned code.
add_compile_options(
  -Wall -Wextra -Werror
  -Wshadow -Wcast-qual -Wpointer-arith -Wstrict-prototypes
  -Wmissing-prototypes -Wwrite-strings -Wredundant-decls
  -Wvla -Wdouble-promotion -Wformat=2
)

option(ZS_SANITIZE_ADDRESS "Build with AddressSanitizer + UBSan" OFF)
option(ZS_SANITIZE_THREAD  "Build with ThreadSanitizer"          OFF)
option(ZS_COVERAGE         "Build with coverage instrumentation" OFF)
option(ZS_WITH_MMIO        "Build the Linux driver/MMIO hardware backend" ON)

if(ZS_SANITIZE_ADDRESS AND ZS_SANITIZE_THREAD)
  message(FATAL_ERROR "ASan and TSan cannot be combined; pick one")
endif()

if(ZS_SANITIZE_ADDRESS)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

if(ZS_SANITIZE_THREAD)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()

if(ZS_COVERAGE)
  add_compile_options(--coverage -O0 -g)
  add_link_options(--coverage)
endif()

find_package(Threads REQUIRED)

set(ZSCHED_SOURCES
  runtime/util.c
  runtime/event.c
  runtime/queue.c
  runtime/runtime.c
  policies/registry.c
  policies/builtin.c
  backends/builtin.c
  backends/sim.c
)

if(ZS_WITH_MMIO)
  list(APPEND ZSCHED_SOURCES backends/mmio.c)
endif()

add_library(zsched STATIC ${ZSCHED_SOURCES})
target_include_directories(zsched
  PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(zsched PUBLIC Threads::Threads)
target_compile_definitions(zsched PRIVATE ZS_WITH_MMIO=$<BOOL:${ZS_WITH_MMIO}>)

# ---------------------------------------------------------------- tests

enable_testing()

function(zs_add_test name path)
  add_executable(${name} ${path})
  target_link_libraries(${name} PRIVATE zsched)
  target_include_directories(${name} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
  )
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 120)
endfunction()

zs_add_test(test_state       tests/unit/test_state.c)
zs_add_test(test_policy      tests/unit/test_policy.c)
zs_add_test(test_container   tests/unit/test_container.c)
zs_add_test(test_runtime     tests/integration/test_runtime.c)
zs_add_test(test_preemption  tests/integration/test_preemption.c)
zs_add_test(test_concurrency tests/concurrency/test_concurrency.c)
zs_add_test(test_faults      tests/fault_injection/test_faults.c)
if(ZS_WITH_MMIO)
  zs_add_test(test_mmio_backend tests/unit/test_mmio_backend.c)
endif()

# ---------------------------------------------------------------- tools

add_executable(zsbench benchmarks/zsbench.c)
target_link_libraries(zsbench PRIVATE zsched)
target_include_directories(zsbench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(zsctl tools/zsctl.c)
target_link_libraries(zsctl PRIVATE zsched)
target_include_directories(zsctl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

if(ZS_WITH_MMIO)
  add_executable(zs-hil tools/zs_hil.c)
  target_link_libraries(zs-hil PRIVATE zsched)
  target_include_directories(zs-hil PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()

# ---------------------------------------------------------------- rtl sim

find_program(IVERILOG_EXE iverilog)
if(IVERILOG_EXE)
  add_custom_target(rtl-sim
    COMMAND ${IVERILOG_EXE} -g2012 -o ${CMAKE_BINARY_DIR}/tb_preempt
            -s tb_preempt_equivalence
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/shell/zs_preempt_ctrl.v
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/accelerators/zs_accel_scan.v
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/sim/tb_preempt_equivalence.v
    COMMAND ${CMAKE_BINARY_DIR}/tb_preempt
    COMMAND ${IVERILOG_EXE} -g2012 -o ${CMAKE_BINARY_DIR}/tb_axi_checkpoint
            -s tb_axi_checkpoint_integration
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/shell/zs_preempt_ctrl.v
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/accelerators/zs_accel_scan.v
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/shell/zs_accel_shell_axi.v
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/sim/tb_axi_checkpoint_integration.v
    COMMAND ${CMAKE_BINARY_DIR}/tb_axi_checkpoint
    COMMAND ${IVERILOG_EXE} -g2012 -o ${CMAKE_BINARY_DIR}/tb_queue_subsystem
            -s tb_queue_subsystem
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/shell/zs_queue_subsystem_axi.v
            ${CMAKE_CURRENT_SOURCE_DIR}/rtl/sim/tb_queue_subsystem.v
    COMMAND ${CMAKE_BINARY_DIR}/tb_queue_subsystem
    COMMENT "Running legacy checkpoint and ABI-v3 queue RTL testbenches"
    VERBATIM)
  add_test(NAME rtl_checkpoint_integration
           COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target rtl-sim)
endif()
