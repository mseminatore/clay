# selfhost_bootstrap.cmake — Clay compiles itself.
#
#   cmake -DCLAY=<clay binary> -DROOT=<source dir> -DWORK=<scratch dir>
#         -DCLAYC1=<clayc built by clay --compile> -DCFG=<clay-native.cfg>
#         -P selfhost_bootstrap.cmake
#
# 1. clay --compile builds clayc1 from selfhost/clayc.clay (C compiler); the
#    clay_selfhost_clayc test does it, and CLAYC1 is that binary (its C is
#    next to it)
# 2. clayc1 generates clayc2.c from the same source (the Clay compiler, native)
# clayc2.c must equal clayc1.c: the Clay compiler writes exactly the C the C
# compiler wrote for it. That is also the fixpoint, without building more
# generations: a clayc2 built from that C, with the same cfg, would be the
# same program as clayc1, and so would every generation after it. (Building
# them took two more C compiles of ~13 MB of C, nearly all of this test's
# time.) Finally clayc1 compiles a test program, which must run successfully,
# and runs it in the VM.

foreach(var CLAY ROOT WORK CLAYC1 CFG)
    if(NOT ${var})
        message(FATAL_ERROR "selfhost_bootstrap.cmake: ${var} is not set")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORK}")
if(WIN32)
    set(ext ".exe")
else()
    set(ext "")
endif()
set(src "${ROOT}/selfhost/clayc.clay")

function(run_step what)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${what} failed (${rc}):\n${out}\n${err}")
    endif()
endfunction()

# Every generation names the same clay as the plugin host, so the C matches
file(WRITE "${WORK}/exe.clay" "Console print(System executable)\n")
execute_process(COMMAND "${CLAY}" "${WORK}/exe.clay" OUTPUT_VARIABLE exe)

set(clayc1 "${CLAYC1}")
string(REGEX REPLACE "\\.exe$" "" clayc1_c "${clayc1}")
set(clayc1_c "${clayc1_c}.c")
if(NOT EXISTS "${clayc1}" OR NOT EXISTS "${clayc1_c}")
    message(FATAL_ERROR "selfhost_bootstrap.cmake: ${clayc1} or its C is missing (built by clay_selfhost_clayc)")
endif()
run_step("stage 2: clayc1 generating clayc's C"
         "${clayc1}" --cfg "${CFG}" --plugin-exe "${exe}"
         -c -o "${WORK}/clayc2.c" "${src}")

file(READ "${clayc1_c}" c1)
file(READ "${WORK}/clayc2.c" c2)
if(NOT c1 STREQUAL c2)
    message(FATAL_ERROR "the Clay compiler's C differs from the C compiler's (diff ${clayc1_c} ${WORK}/clayc2.c)")
endif()

run_step("clayc1 compiling test_return.clay"
         "${clayc1}" --cfg "${CFG}" --plugin-exe "${exe}"
         -o "${WORK}/test_return${ext}" "${ROOT}/test/programs/test_return.clay")
execute_process(COMMAND "${WORK}/test_return${ext}" WORKING_DIRECTORY "${ROOT}/test/programs"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "test_return built by clayc1 failed (${rc}):\n${out}\n${err}")
endif()
execute_process(COMMAND "${clayc1}" test_return.clay WORKING_DIRECTORY "${ROOT}/test/programs"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "clayc1 running test_return.clay failed (${rc}):\n${out}\n${err}")
endif()
string(LENGTH "${c2}" size)
message(STATUS "bootstrap: clayc2.c == clayc1.c (${size} bytes), the fixpoint; clayc1 builds and runs working programs")
