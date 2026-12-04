# dap_self_test.cmake — drive `clay --dap` with a scripted session stopped in a
# method: the Variables panel has a Self scope listing the slots of self and of
# the prototype it inherits them from, and watch/hover expressions resolve a bare
# slot name (and self.name) to those slots.
#
#   cmake -DCLAY=<clay binary> -DROOT=<source dir> -DWORK=<scratch dir> -P dap_self_test.cmake

foreach(var CLAY ROOT WORK)
    if(NOT ${var})
        message(FATAL_ERROR "dap_self_test.cmake: ${var} is not set")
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
request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"launch\",\"arguments\":{\"program\":\"${dir}/self.clay\"}}")
request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"setBreakpoints\",\"arguments\":{\"source\":{\"path\":\"${dir}/self.clay\"},\"breakpoints\":[{\"line\":7}]}}")
request([=[{"seq":@SEQ@,"type":"request","command":"configurationDone"}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"scopes","arguments":{"frameId":0}}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"variables","arguments":{"variablesReference":3}}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"evaluate","arguments":{"expression":"feature_count","context":"watch"}}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"evaluate","arguments":{"expression":"self.feature_cols","context":"hover"}}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"evaluate","arguments":{"expression":"no_such_name","context":"watch"}}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"continue","arguments":{"threadId":1}}]=])
file(WRITE "${WORK}/dap_self_requests.txt" "${input}")

execute_process(COMMAND "${CLAY}" --dap self.clay
                WORKING_DIRECTORY "${dir}"
                INPUT_FILE "${WORK}/dap_self_requests.txt"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
                TIMEOUT 30)

if(NOT out MATCHES "\"reason\":\"breakpoint\"")
    message(FATAL_ERROR "the stop was not at the breakpoint:\n${out}\n${err}")
endif()
# the Self scope is listed first, as variablesReference 3
if(NOT out MATCHES "\"scopes\":\\[{\"name\":\"Self\",\"variablesReference\":3")
    message(FATAL_ERROR "no Self scope first:\n${out}")
endif()
# its variables: the prototype's slots, which self (a clone) inherits
if(NOT out MATCHES "\"name\":\"feature_count\",\"value\":\"3\"")
    message(FATAL_ERROR "Self does not list feature_count:\n${out}")
endif()
if(NOT out MATCHES "\"name\":\"feature_cols\",\"value\":\"<Array length=3>\"")
    message(FATAL_ERROR "Self does not list feature_cols:\n${out}")
endif()
# watch and hover
if(NOT out MATCHES "\"result\":\"3\"")
    message(FATAL_ERROR "feature_count did not evaluate to 3:\n${out}")
endif()
if(NOT out MATCHES "\"result\":\"<Array length=3>\"")
    message(FATAL_ERROR "self.feature_cols did not evaluate:\n${out}")
endif()
if(NOT out MATCHES "\"result\":\"<not found>\"")
    message(FATAL_ERROR "an unknown name was not reported as not found:\n${out}")
endif()
# the program ran to the end after continuing
if(NOT out MATCHES "6")
    message(FATAL_ERROR "the program did not finish after continue:\n${out}\n${err}")
endif()
