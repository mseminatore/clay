# profile_test.cmake -- clay --profile writes folded stacks that say where the
# time went (at least: a busy machine makes everything take longer)
#
#   cmake -DCLAY=<clay binary> -DROOT=<source dir> -DWORK=<scratch dir> -P profile_test.cmake

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run want)
    execute_process(COMMAND "${CLAY}" ${ARGN} WORKING_DIRECTORY "${WORK}"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(NOT rc EQUAL want)
        message(FATAL_ERROR "clay ${ARGN}: exit status ${rc}, not ${want}:\n${out}")
    endif()
    set(out "${out}" PARENT_SCOPE)
endfunction()

# the program's own exit status, and a file named for it in the current directory
run(3 --profile "${ROOT}/test/trace/profile.clay")
if(NOT out MATCHES "samples\\) in profile.folded")
    message(FATAL_ERROR "no summary:\n${out}")
endif()
file(READ "${WORK}/profile.folded" folded)

# total samples of the stacks matching a pattern
function(expect pattern least)
    string(REGEX MATCHALL "[^\n]+" lines "${folded_lines}")
    set(sum 0)
    foreach(line ${lines})
        if(line MATCHES "^(${pattern}) ([0-9]+)$")
            string(REGEX REPLACE "^.* " "" n "${line}")
            math(EXPR sum "${sum} + ${n}")
        endif()
    endforeach()
    if(sum LESS least)
        message(FATAL_ERROR "${pattern}: ${sum} samples, not ${least} or more:\n${folded}")
    endif()
endfunction()
string(REPLACE ";" "|" folded_lines "${folded}")    # (; separates CMake lists)

expect("profile.clay[|]Work slow[|]sleep" 100)
expect("profile.clay[|]each[|]value {profile.clay:11}[|]Work slow[|]sleep" 100)
expect("profile.clay[|]Work fails[|].*sleep" 30)
expect("profile.clay([|]Work down)+[|]sleep" 50)
expect("profile.clay[|][^|]*[|]resume {profile.clay:15}[|]Work gen[|]sleep" 45)
expect("profile.clay[|][^|]*[|]Work use[|]sleep" 45)
string(REGEX MATCH "[^\n]*Work down[|]sleep" deep "${folded_lines}")
string(REGEX MATCHALL "Work down" calls "${deep}")
list(LENGTH calls n)
if(NOT n EQUAL 101)
    message(FATAL_ERROR "down called itself 100 times, but the profile has ${n} calls")
endif()

run(3 "--profile=named.out" "${ROOT}/test/trace/profile.clay")
if(NOT EXISTS "${WORK}/named.out")
    message(FATAL_ERROR "--profile=named.out wrote no named.out")
endif()

# mistakes
run(1 --profile)
run(1 --profile --compile "${ROOT}/test/trace/profile.clay")
file(WRITE "${WORK}/own.clay" "1 println\n")
run(1 --profile=own.clay own.clay)
file(READ "${WORK}/own.clay" own)
if(NOT own STREQUAL "1 println\n")
    message(FATAL_ERROR "--profile=own.clay overwrote the program")
endif()
