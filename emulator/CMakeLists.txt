cmake_minimum_required(VERSION 3.20)
project(emulator)

option(GPERFTOOLS_BUILD "Enable profiling with gperftools" OFF)
option(USE_CLANG_TIDY "Use clang-tidy for static analysis" OFF)

# SDL3
find_package(SDL3 REQUIRED)

# RtMidi -- Optional
find_package(RtMidi QUIET)
if (RtMidi_FOUND)
    message(STATUS "RtMidi found, adding MIDI support")
    add_compile_definitions(HAVE_MIDI)
else()
    message(STATUS "RtMidi not found, MIDI support disabled")
endif()

add_subdirectory(../graphics_state graphics_state)

# Sources shared between emulator and headless_emulator (no main()).
set(emulator_COMMON_SOURCES
    address_space.cc
    cpu6301.cc
    graphics.cc
    hd6301_serial.cc
    hd6301_thing.cc
    ioport.cc
    mcp7940n.cc
    ps2_keyboard_6301.cc
    ram.cc
    rom.cc
    sd_card_spi.cc
    sound_opl3.cc
    spi.cc
    timer.cc
    tl16c2550.cc
    w65c22.cc
    w65c22_to_spi_glue.cc
)
if (RtMidi_FOUND)
    list(APPEND emulator_COMMON_SOURCES midi_to_serial.cc)
endif()

set(emulator_SOURCES ${emulator_COMMON_SOURCES} emulator.cc)

set(EMULATOR_CLANG_TIDY_CHECKS
    abseil-*
    modernize-*
    -modernize-use-trailing-return-type
    -modernize-use-bool-literals
    performance-*
    readability-*
    -readability-identifier-length
    -readability-function-cognitive-complexity
    -readability-magic-numbers
    -readability-implicit-bool-conversion
)
list(JOIN EMULATOR_CLANG_TIDY_CHECKS "," EMULATOR_CLANG_TIDY_CHECKS)
if (USE_CLANG_TIDY)
    message(STATUS "Using clang-tidy for static analysis")
    set(CMAKE_CXX_CLANG_TIDY "clang-tidy;-checks=${EMULATOR_CLANG_TIDY_CHECKS}")
else()
    message(STATUS "Not using clang-tidy for static analysis")
endif()

add_library(hexdump_lib STATIC
    hexdump.cc
)
target_link_libraries(hexdump_lib
    absl::strings
)

add_executable(emulator ${emulator_SOURCES})

target_include_directories(emulator PUBLIC "${PROJECT_SOURCE_DIR}")

target_compile_options(emulator PRIVATE -Wall -Wextra -Werror -Wno-gcc-compat)

target_link_libraries(emulator
    SDL3::SDL3
    absl::flags_parse
    absl::log
    absl::log_initialize
    $<LINK_LIBRARY:WHOLE_ARCHIVE,absl::log_flags>
    absl::status
    absl::statusor
    absl::synchronization
    imgui
    nuked-opl3
    disassembler_lib
    graphics_state_lib
    hexdump_lib
)
if (RtMidi_FOUND)
    target_link_libraries(emulator RtMidi::rtmidi)
endif()
if (GPERFTOOLS_BUILD)
    find_library(PROFILER_LIB profiler)
    if (NOT PROFILER_LIB)
        message(FATAL_ERROR "GPERFTOOLS_BUILD enabled but libprofiler not found")
    endif()
    target_link_libraries(emulator ${PROFILER_LIB})
endif()

add_executable(headless_emulator
    ${emulator_COMMON_SOURCES}
    headless_emulator.cc
)
target_include_directories(headless_emulator PUBLIC "${PROJECT_SOURCE_DIR}")
target_compile_options(headless_emulator PRIVATE -Wall -Wextra -Werror -Wno-gcc-compat)
target_link_libraries(headless_emulator
    SDL3::SDL3
    absl::flags_parse
    absl::log
    absl::log_initialize
    $<LINK_LIBRARY:WHOLE_ARCHIVE,absl::log_flags>
    absl::status
    absl::statusor
    absl::synchronization
    imgui
    nuked-opl3
    disassembler_lib
    graphics_state_lib
    hexdump_lib
)
if (RtMidi_FOUND)
    target_link_libraries(headless_emulator RtMidi::rtmidi)
endif()

enable_testing()

include(GoogleTest)
add_executable(emulator_tests
    address_space.cc
    cpu6301.cc
    cpu6301_test.cc
    hd6301_serial.cc
    hexdump_test.cc
    ioport.cc
    ioport_test.cc
    hexdump.cc
    mcp7940n.cc
    mcp7940n_test.cc
    spi.cc
    spi_test.cc
    timer.cc
    w65c22.cc
    w65c22_test.cc
    w65c22_to_spi_glue.cc
    w65c22_to_spi_glue_test.cc
)
target_link_libraries(emulator_tests
    GTest::gtest_main
    GTest::gmock
    hexdump_lib
    absl::strings
    absl::flags_parse
    absl::log
    absl::log_initialize
    absl::log_flags
    absl::status
    absl::statusor
    absl::synchronization
)
gtest_discover_tests(emulator_tests)

# Declarative instruction tests
set(INSTRUCTION_TESTDATA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/testdata")
add_executable(instruction_tests
    address_space.cc
    cpu6301.cc
    hd6301_serial.cc
    ioport.cc
    timer.cc
    instruction_test_parser.cc
    instruction_test_runner.cc
)
target_compile_definitions(instruction_tests PRIVATE
    TESTDATA_DIR="${INSTRUCTION_TESTDATA_DIR}"
)
target_link_libraries(instruction_tests
    GTest::gtest_main
    GTest::gmock
    absl::strings
    absl::flags_parse
    absl::log
    absl::log_initialize
    absl::log_flags
    absl::status
    absl::statusor
    absl::synchronization
)
gtest_discover_tests(instruction_tests)

# CPU benchmark
if(TARGET benchmark::benchmark)
    add_executable(cpu6301_benchmark
        address_space.cc
        cpu6301.cc
        cpu6301_benchmark.cc
        hd6301_serial.cc
        ioport.cc
        timer.cc
    )
    target_link_libraries(cpu6301_benchmark
        benchmark::benchmark
        absl::strings
        absl::log
        absl::log_initialize
        absl::log_flags
        absl::status
        absl::statusor
        absl::synchronization
    )
    if (GPERFTOOLS_BUILD)
        target_link_libraries(cpu6301_benchmark profiler)
    endif()

    # Full-system benchmark (all peripherals active)
    add_executable(full_system_benchmark
        address_space.cc
        cpu6301.cc
        full_system_benchmark.cc
        graphics.cc
        hd6301_serial.cc
        ioport.cc
        ram.cc
        rom.cc
        sd_card_spi.cc
        sound_opl3.cc
        spi.cc
        timer.cc
        tl16c2550.cc
        w65c22.cc
        w65c22_to_spi_glue.cc
    )
    target_link_libraries(full_system_benchmark
        benchmark::benchmark
        SDL3::SDL3
        nuked-opl3
        graphics_state_lib
        hexdump_lib
        absl::strings
        absl::log
        absl::log_initialize
        absl::log_flags
        absl::status
        absl::statusor
        absl::synchronization
    )
    if (GPERFTOOLS_BUILD)
        target_link_libraries(full_system_benchmark profiler)
    endif()
endif()
