# dap_locals_test.cmake — drive `clay --dap` with a scripted session stopped in a
# method: the Locals scope lists the parameters and local variables in scope by name
# (a variable a block captured too, and the variables of an inlined loop only inside
# it), and watch/hover expressions evaluate them, before slots of self and globals.
#
#   cmake -DCLAY=<clay binary> -DROOT=<source dir> -DWORK=<scratch dir> -P dap_locals_test.cmake

foreach(var CLAY ROOT WORK)
    if(NOT ${var})
        message(FATAL_ERROR "dap_locals_test.cmake: ${var} is not set")
    endif()
endforeach()

set(dir "${ROOT}/test/dap")
file(MAKE_DIRECTORY "${WORK}")
set(input "")
set(seq 0)
macro(request json)
    math(EXPR seq "${seq} + 1")
    string(REPLACE "@SEQ@" "${seq}" body "${json}")
    string(LENGTH "${body}" len)
    string(APPEND input "Content-Length: ${len}\r\n\r\n${body}")
endmacro()
request([=[{"seq":@SEQ@,"type":"request","command":"initialize","arguments":{"adapterID":"clay"}}]=])
request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"launch\",\"arguments\":{\"program\":\"${dir}/locals.clay\"}}")
# line 11: `sq = i * i`, in the first run of the inlined loop
request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"setBreakpoints\",\"arguments\":{\"source\":{\"path\":\"${dir}/locals.clay\"},\"breakpoints\":[{\"line\":11}]}}")
request([=[{"seq":@SEQ@,"type":"request","command":"configurationDone"}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"variables","arguments":{"variablesReference":2}}]=])
foreach(expr factor n total i feature_count x no_such_name)
    request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"${expr}\",\"context\":\"watch\"}}")
endforeach()
# the breakpoint is in a loop that runs three times: continue past each stop
foreach(run 1 2 3)
    request([=[{"seq":@SEQ@,"type":"request","command":"continue","arguments":{"threadId":1}}]=])
endforeach()
file(WRITE "${WORK}/dap_locals_requests.txt" "${input}")

execute_process(COMMAND "${CLAY}" --dap locals.clay
                WORKING_DIRECTORY "${dir}"
                INPUT_FILE "${WORK}/dap_locals_requests.txt"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
                TIMEOUT 30)

if(NOT out MATCHES "\"reason\":\"breakpoint\"")
    message(FATAL_ERROR "the stop was not at the breakpoint:\n${out}\n${err}")
endif()
# the Locals scope: the parameter, the locals (n was captured by a block, so it is in a
# cell), the loop's own variable and the one made inside it; no hidden ones
foreach(want "factor,2" "n,6" "total,16" "i,0" "sq,nil")
    string(REPLACE "," "\",\"value\":\"" pair "${want}")
    if(NOT out MATCHES "\"name\":\"${pair}\"")
        message(FATAL_ERROR "Locals does not have ${want}:\n${out}")
    endif()
endforeach()
if(out MATCHES "\"name\":\"\\?")
    message(FATAL_ERROR "Locals shows a hidden variable:\n${out}")
endif()
# watches: locals by name, slots of self still work, a block's parameter is not in scope
foreach(want "\"result\":\"2\"" "\"result\":\"6\"" "\"result\":\"16\"" "\"result\":\"0\"" "\"result\":\"3\"")
    if(NOT out MATCHES "${want}")
        message(FATAL_ERROR "missing watch result ${want}:\n${out}")
    endif()
endforeach()
string(REGEX MATCHALL "\"result\":\"<not found>\"" misses "${out}")
list(LENGTH misses nmiss)
if(NOT nmiss EQUAL 2)
    message(FATAL_ERROR "expected x and no_such_name to be not found, got ${nmiss}:\n${out}")
endif()
# the program ran to the end after continuing
if(NOT out MATCHES "21")
    message(FATAL_ERROR "the program did not finish (it prints 21) after continue:\n${out}\n${err}")
endif()
