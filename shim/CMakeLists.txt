cmake_minimum_required(VERSION 3.13)
project(soloist_pulse_shim VERSION 0.2.17 LANGUAGES C)

# C99 with the compiler's extensions, which ALSA's headers need, whatever the
# project this one is a part of has set.
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter)
# -O2 where nobody has asked for anything else.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_C_FLAGS MATCHES "(^| )-O")
    add_compile_options(-O2)
endif()
# A compiler that is newer than the source, or a distribution's own flags, can
# warn where the builder's compiler does not. That must not keep anyone from
# the library, so a warning is an error only where the project builds it
# itself: scripts/build-shim.sh, scripts/check-shim.sh.
option(SHIM_WERROR "Treat compiler warnings as errors" OFF)
if(SHIM_WERROR)
    add_compile_options(-Werror)
endif()
# A client reads pa_timing_info by its layout, and the structure begins with
# a time stamp. Soloist for 32-bit ARM is built with a 64-bit time, so the
# library is too, on every architecture (src/stream.c stops the build when
# the time stamp is not sixteen bytes). A 64-bit time needs 64-bit file
# offsets.
add_compile_definitions(_TIME_BITS=64 _FILE_OFFSET_BITS=64)

# What the compiler and the linker can put in against a fault in memory: it
# is found where it happens and ends the program there, and the tables the
# library is called through cannot be written once it is loaded. Every name
# the library needs is looked up as it is loaded, so one that the system does
# not have shows at once and not in the middle of a track. The names it asks
# for weakly, for the sake of older ALSA libraries, stay optional. A compiler
# that fortifies by default keeps its own level, and the sanitizers do their
# own checks.
include(CheckCCompilerFlag)
include(CheckCSourceCompiles)
set(SHIM_HARDENING_COMPILE)
foreach(flag -fstack-protector-strong -fstack-clash-protection -mbranch-protection=pac-ret)
    string(MAKE_C_IDENTIFIER "SHIM_HAS${flag}" flag_known)
    check_c_compiler_flag("-Werror ${flag}" ${flag_known})
    if(${flag_known})
        list(APPEND SHIM_HARDENING_COMPILE ${flag})
    endif()
endforeach()
set(SHIM_HARDENING_LINK "-Wl,-z,relro,-z,now,-z,noexecstack")
if(NOT CMAKE_C_FLAGS MATCHES "-fsanitize=")
    string(APPEND SHIM_HARDENING_LINK ",-z,defs")
    set(CMAKE_REQUIRED_FLAGS "-O2")
    check_c_source_compiles("
        #ifndef _FORTIFY_SOURCE
        #error not by default
        #endif
        int main(void) { return 0; }" SHIM_FORTIFIED_BY_DEFAULT)
    unset(CMAKE_REQUIRED_FLAGS)
    if(NOT SHIM_FORTIFIED_BY_DEFAULT AND NOT CMAKE_C_FLAGS MATCHES "_FORTIFY_SOURCE")
        # It needs optimisation, which a debug build is without.
        list(APPEND SHIM_HARDENING_COMPILE $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>)
    endif()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(ALSA REQUIRED alsa)

add_library(pulse SHARED
    src/mainloop.c
    src/support.c
    src/context.c
    src/stream.c
    src/ring.c
)

target_include_directories(pulse PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${ALSA_INCLUDE_DIRS}
)

target_link_libraries(pulse PRIVATE ${ALSA_LIBRARIES} m pthread)
target_compile_options(pulse PRIVATE ${SHIM_HARDENING_COMPILE})

# The library has threads of its own, from the moment it is loaded. A client
# that loads it and lets go of it again must not take their code away.
set_target_properties(pulse PROPERTIES
    OUTPUT_NAME pulse
    SOVERSION 0
    VERSION ${PROJECT_VERSION}
    LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/pulse.sym
    LINK_FLAGS "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/pulse.sym -Wl,-z,nodelete ${SHIM_HARDENING_LINK}"
)

install(TARGETS pulse LIBRARY DESTINATION lib)

option(BUILD_TESTING "Build the shim regression tests" OFF)
include(CTest)
if(BUILD_TESTING)
    add_executable(shim_timing_test
        test/timing.c
        src/mainloop.c
        src/support.c
        src/context.c
        src/ring.c
    )
    target_include_directories(shim_timing_test PRIVATE include src ${ALSA_INCLUDE_DIRS})
    target_link_libraries(shim_timing_test PRIVATE ${ALSA_LIBRARIES} m pthread)
    set_target_properties(shim_timing_test PROPERTIES LINK_FLAGS
        "-Wl,--wrap=snd_pcm_delay,--wrap=snd_pcm_avail,--wrap=snd_pcm_state,--wrap=snd_pcm_prepare,--wrap=snd_pcm_writei,--wrap=snd_pcm_nonblock,--wrap=snd_pcm_drop,--wrap=snd_pcm_close,--wrap=snd_pcm_poll_descriptors_revents,--wrap=snd_pcm_poll_descriptors_count,--wrap=snd_pcm_open,--wrap=snd_config_update,--wrap=snd_config_update_ref,--wrap=snd_config_unref,--wrap=snd_config_search_definition,--wrap=access,--wrap=poll,--wrap=__poll_chk")
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_timing_test PRIVATE -fno-pie)
        set_property(TARGET shim_timing_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    # The same program without the stand-ins of the two calls by which
    # alsa-lib hands its configuration out held: the library's weak request
    # for them stays empty, as it does with an alsa-lib older than 1.1.2.
    add_executable(shim_timing_test_old_alsa
        test/timing.c
        src/mainloop.c
        src/support.c
        src/context.c
        src/ring.c
    )
    target_compile_definitions(shim_timing_test_old_alsa PRIVATE SHIM_TEST_OLD_ALSA)
    target_include_directories(shim_timing_test_old_alsa PRIVATE include src ${ALSA_INCLUDE_DIRS})
    target_link_libraries(shim_timing_test_old_alsa PRIVATE ${ALSA_LIBRARIES} m pthread)
    get_target_property(shim_timing_link_flags shim_timing_test LINK_FLAGS)
    set_target_properties(shim_timing_test_old_alsa PROPERTIES LINK_FLAGS "${shim_timing_link_flags}")
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_timing_test_old_alsa PRIVATE -fno-pie)
    endif()
    add_test(NAME timing-completion COMMAND shim_timing_test completion)
    add_test(NAME timing-lifecycle COMMAND shim_timing_test lifecycle)
    add_test(NAME timing-precision COMMAND shim_timing_test precision)
    add_test(NAME timing-drain COMMAND shim_timing_test drain)
    add_test(NAME timing-dryspell COMMAND shim_timing_test dryspell)
    add_test(NAME timing-idle COMMAND shim_timing_test idle)
    add_test(NAME timing-dead-device COMMAND shim_timing_test dead-device)
    add_test(NAME timing-pending COMMAND shim_timing_test pending)
    add_test(NAME timing-paused-idle COMMAND shim_timing_test paused-idle)
    add_test(NAME timing-waiting COMMAND shim_timing_test waiting)
    add_test(NAME timing-loop-timer COMMAND shim_timing_test loop-timer)
    add_test(NAME timing-first-write COMMAND shim_timing_test first-write)
    add_test(NAME timing-held-positions COMMAND shim_timing_test held-positions)
    add_test(NAME timing-ran-empty COMMAND shim_timing_test ran-empty)
    add_test(NAME timing-turned-off COMMAND shim_timing_test turned-off)
    add_test(NAME timing-config-held COMMAND shim_timing_test config-held)
    add_test(NAME timing-interrupted COMMAND shim_timing_test interrupted)
    add_test(NAME timing-given-up COMMAND shim_timing_test given-up)
    add_test(NAME timing-own-loop COMMAND shim_timing_test own-loop)
    add_test(NAME timing-no-call COMMAND shim_timing_test no-call)
    add_test(NAME timing-let-go-in-call COMMAND shim_timing_test let-go-in-call)
    add_test(NAME timing-let-go-by-two COMMAND shim_timing_test let-go-by-two)
    add_test(NAME timing-formats COMMAND shim_timing_test formats)
    add_test(NAME timing-channels COMMAND shim_timing_test channels)
    add_test(NAME timing-volume COMMAND shim_timing_test volume)
    add_test(NAME timing-full-ring COMMAND shim_timing_test full-ring)
    add_test(NAME timing-writes COMMAND shim_timing_test writes)
    add_test(NAME timing-clock-set COMMAND shim_timing_test clock-set)
    add_test(NAME timing-poll-fails COMMAND shim_timing_test poll-fails)
    add_test(NAME timing-settings COMMAND shim_timing_test settings)
    add_test(NAME timing-config-held-old-alsa COMMAND shim_timing_test_old_alsa config-held)
    add_test(NAME timing-waiting-old-alsa COMMAND shim_timing_test_old_alsa waiting)
    add_test(NAME timing-dead-device-old-alsa COMMAND shim_timing_test_old_alsa dead-device)
    set_tests_properties(timing-completion timing-lifecycle timing-precision timing-drain timing-dryspell timing-idle timing-dead-device timing-pending timing-paused-idle timing-waiting timing-loop-timer timing-first-write timing-held-positions timing-ran-empty timing-turned-off timing-config-held timing-interrupted timing-given-up timing-no-call timing-let-go-in-call timing-let-go-by-two timing-config-held-old-alsa timing-waiting-old-alsa timing-dead-device-old-alsa PROPERTIES TIMEOUT 30)

    # The open of the device, against ALSA itself, on a test device that is
    # held at one rate and one period (test/pcm_fixed.c).
    add_library(shim_test_pcm_fixed MODULE test/pcm_fixed.c)
    target_include_directories(shim_test_pcm_fixed PRIVATE ${ALSA_INCLUDE_DIRS})
    target_link_libraries(shim_test_pcm_fixed PRIVATE ${ALSA_LIBRARIES})
    target_compile_definitions(shim_test_pcm_fixed PRIVATE PIC)
    set_target_properties(shim_test_pcm_fixed PROPERTIES C_VISIBILITY_PRESET default PREFIX "")
    add_executable(shim_open_test
        test/open.c
        src/mainloop.c
        src/support.c
        src/context.c
        src/ring.c
    )
    target_include_directories(shim_open_test PRIVATE include src ${ALSA_INCLUDE_DIRS})
    target_link_libraries(shim_open_test PRIVATE ${ALSA_LIBRARIES} m pthread)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_open_test PRIVATE -fno-pie)
        set_property(TARGET shim_open_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    add_dependencies(shim_open_test shim_test_pcm_fixed)
    add_test(NAME open-held-device COMMAND shim_open_test $<TARGET_FILE:shim_test_pcm_fixed>)
    # A process of its own: ALSA runs a configuration hook at the first
    # lookup a process makes, and that is what this one is about.
    add_test(NAME open-failing-hook COMMAND shim_open_test $<TARGET_FILE:shim_test_pcm_fixed> failing-hook)
    add_test(NAME open-slow COMMAND shim_open_test $<TARGET_FILE:shim_test_pcm_fixed> slow-open)
    add_test(NAME open-recoveries COMMAND shim_open_test $<TARGET_FILE:shim_test_pcm_fixed> recoveries)
    set_tests_properties(open-held-device open-failing-hook PROPERTIES TIMEOUT 30)
    set_tests_properties(open-slow open-recoveries PROPERTIES TIMEOUT 60)
    # A test refuses the library a thread.
    set_property(TARGET shim_open_test APPEND_STRING PROPERTY LINK_FLAGS " -Wl,--wrap=pthread_create")

    # The threaded loop as a client sees it, on the built library.
    add_executable(shim_loop_test test/loop.c)
    target_include_directories(shim_loop_test PRIVATE include)
    target_link_libraries(shim_loop_test PRIVATE pulse pthread)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_loop_test PRIVATE -fno-pie)
        set_property(TARGET shim_loop_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    foreach(loop_case stop-held stop-waited stop-own unlock-other signal-all stop-long signal-early log-threads timer-once started thread-names error-texts)
        add_test(NAME loop-${loop_case} COMMAND shim_loop_test ${loop_case})
        set_tests_properties(loop-${loop_case} PROPERTIES TIMEOUT 30)
    endforeach()

    # A client that plays while the library's allocations fail, on ALSA's
    # null device.
    add_executable(shim_memory_test
        test/memory.c
        src/mainloop.c
        src/support.c
        src/context.c
        src/ring.c
        src/stream.c
    )
    target_include_directories(shim_memory_test PRIVATE include src ${ALSA_INCLUDE_DIRS})
    target_link_libraries(shim_memory_test PRIVATE ${ALSA_LIBRARIES} m pthread)
    set_target_properties(shim_memory_test PROPERTIES LINK_FLAGS
        "-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=snd_pcm_hw_params_malloc,--wrap=snd_pcm_sw_params_malloc")
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_memory_test PRIVATE -fno-pie)
        set_property(TARGET shim_memory_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    add_test(NAME memory COMMAND shim_memory_test)
    set_tests_properties(memory PROPERTIES TIMEOUT 300)

    # The library let go of by a client, while a thread of its own runs.
    add_executable(shim_unload_test test/unload.c)
    target_link_libraries(shim_unload_test PRIVATE ${CMAKE_DL_LIBS})
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_unload_test PRIVATE -fno-pie)
        set_property(TARGET shim_unload_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    add_dependencies(shim_unload_test pulse)
    add_test(NAME unload COMMAND shim_unload_test $<TARGET_FILE:pulse>)
    set_tests_properties(unload PROPERTIES TIMEOUT 30)

    # Every name of the contract, on the built library.
    add_executable(shim_names_test test/names.c)
    target_link_libraries(shim_names_test PRIVATE ${CMAKE_DL_LIBS})
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_names_test PRIVATE -fno-pie)
        set_property(TARGET shim_names_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    add_dependencies(shim_names_test pulse)
    add_test(NAME names COMMAND shim_names_test $<TARGET_FILE:pulse> ${CMAKE_CURRENT_SOURCE_DIR}/ABI.txt)
    set_tests_properties(names PROPERTIES TIMEOUT 30)

    # What others can read of the API key, on the built library.
    add_executable(shim_key_test test/key.c)
    target_include_directories(shim_key_test PRIVATE include)
    target_link_libraries(shim_key_test PRIVATE pulse)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*address")
        target_compile_options(shim_key_test PRIVATE -fno-pie)
        set_property(TARGET shim_key_test APPEND_STRING PROPERTY LINK_FLAGS " -no-pie")
    endif()
    add_test(NAME key COMMAND shim_key_test)
    set_tests_properties(key PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)

    # The tests read what each timer of the library was set for
    # (test/timer_note.h).
    foreach(test_target shim_timing_test shim_timing_test_old_alsa shim_open_test)
        set_property(TARGET ${test_target} APPEND_STRING PROPERTY LINK_FLAGS " -Wl,--wrap=shim_after_ms")
    endforeach()

    # The tests that compile the library's sources compile them as the
    # library is compiled.
    foreach(test_target shim_timing_test shim_timing_test_old_alsa shim_open_test shim_loop_test shim_memory_test)
        target_compile_options(${test_target} PRIVATE ${SHIM_HARDENING_COMPILE})
    endforeach()
endif()
