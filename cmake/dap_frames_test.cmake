# dap_frames_test.cmake — drive `clay --dap` with a scripted session stopped in a block
# that a method called from another method is running: every frame of the call stack
# has its own Locals and Self scopes, and watch expressions in a frame resolve that frame's
# locals, then the slots of its self, then globals.
#
#   cmake -DCLAY=<clay binary> -DROOT=<source dir> -DWORK=<scratch dir> -P dap_frames_test.cmake

foreach(var CLAY ROOT WORK)
    if(NOT ${var})
        message(FATAL_ERROR "dap_frames_test.cmake: ${var} is not set")
    endif()
endforeach()

set(dir "${ROOT}/test/dap")
file(MAKE_DIRECTORY "${WORK}")
set(input "")
set(seq 0)
set(checks "")     # "seq|kind|regex" for each response to look at
macro(request json)
    math(EXPR seq "${seq} + 1")
    string(REPLACE "@SEQ@" "${seq}" body "${json}")
    string(LENGTH "${body}" len)
    string(APPEND input "Content-Length: ${len}\r\n\r\n${body}")
endmacro()
# a watch expression in a frame, and what it must give
macro(expect_eval frame expr result)
    request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"evaluate\",\"arguments\":{\"expression\":\"${expr}\",\"context\":\"watch\",\"frameId\":${frame}}}")
    list(APPEND checks "${seq}|evaluate|\"result\":\"${result}\"|frame ${frame}: ${expr} is ${result}")
endmacro()
# the variables of a scope, and the regex they must match
macro(expect_vars ref what regex)
    request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"variables\",\"arguments\":{\"variablesReference\":${ref}}}")
    list(APPEND checks "${seq}|variables|${regex}|${what}")
endmacro()

request([=[{"seq":@SEQ@,"type":"request","command":"initialize","arguments":{"adapterID":"clay"}}]=])
request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"launch\",\"arguments\":{\"program\":\"${dir}/frames.clay\"}}")
# line 8: `z = v + y`, in the block run by each
request("{\"seq\":@SEQ@,\"type\":\"request\",\"command\":\"setBreakpoints\",\"arguments\":{\"source\":{\"path\":\"${dir}/frames.clay\"},\"breakpoints\":[{\"line\":8}]}}")
request([=[{"seq":@SEQ@,"type":"request","command":"configurationDone"}]=])
request([=[{"seq":@SEQ@,"type":"request","command":"stackTrace","arguments":{"threadId":1}}]=])
set(trace_seq ${seq})

# Locals and Self of each frame: 0 = the block, 1 = go, 2 = run, 3 = the top level
# (level 0 is variablesReference 2 and 3; level n counts from 1000 + 2n, +1 for Self)
expect_vars(2    "frame 0 locals" "\"name\":\"v\",\"value\":\"1\".*\"name\":\"y\",\"value\":\"15\"")
expect_vars(3    "frame 0 self"   "\"name\":\"tag\",\"value\":\"inner\"")
expect_vars(1002 "frame 1 locals" "\"name\":\"b\",\"value\":\"14\".*\"name\":\"y\",\"value\":\"15\"")
expect_vars(1003 "frame 1 self"   "\"name\":\"tag\",\"value\":\"inner\"")
expect_vars(1004 "frame 2 locals" "\"name\":\"a\",\"value\":\"7\".*\"name\":\"x\",\"value\":\"14\"")
expect_vars(1005 "frame 2 self"   "\"name\":\"label\",\"value\":\"outer\"")

# the same name means what it does in the frame asked about
expect_eval(0 v 1)
expect_eval(0 y 15)
expect_eval(0 tag inner)
expect_eval(1 b 14)
expect_eval(1 tag inner)
expect_eval(1 y 15)
expect_eval(2 a 7)
expect_eval(2 x 14)
expect_eval(2 label outer)
expect_eval(3 top 5)
expect_eval(2 top 5)
# not in that frame
expect_eval(1 v "<not found>")
expect_eval(2 y "<not found>")
expect_eval(2 tag "<not found>")
expect_eval(1 label "<not found>")

foreach(run 1 2)    # the breakpoint is in a block run twice
    request([=[{"seq":@SEQ@,"type":"request","command":"continue","arguments":{"threadId":1}}]=])
endforeach()
file(WRITE "${WORK}/dap_frames_requests.txt" "${input}")

execute_process(COMMAND "${CLAY}" --dap frames.clay
                WORKING_DIRECTORY "${dir}"
                INPUT_FILE "${WORK}/dap_frames_requests.txt"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
                TIMEOUT 30)

if(NOT out MATCHES "\"reason\":\"breakpoint\"")
    message(FATAL_ERROR "the stop was not at the breakpoint:\n${out}\n${err}")
endif()
# the call stack: block, go, run, top level, with ids 0..3
if(NOT out MATCHES "\"stackFrames\":\\[{\"id\":0,\"name\":\"<block>\".*{\"id\":1,\"name\":\"go\".*{\"id\":2,\"name\":\"run\".*{\"id\":3,\"name\":\"<top level>\"")
    message(FATAL_ERROR "unexpected call stack:\n${out}")
endif()

foreach(check IN LISTS checks)
    string(REPLACE "|" ";" parts "${check}")
    list(GET parts 0 want_seq)
    list(GET parts 1 command)
    list(GET parts 2 regex)
    list(GET parts 3 what)
    if(NOT out MATCHES "(\"request_seq\":${want_seq},\"success\":true,\"command\":\"${command}\",\"body\":[^\n]*)")
        message(FATAL_ERROR "no ${command} response to request ${want_seq} (${what}):\n${out}")
    endif()
    set(response "${CMAKE_MATCH_1}")
    # (cut at the next message: a response is one line of JSON before the next Content-Length)
    string(REGEX REPLACE "Content-Length:.*" "" response "${response}")
    if(NOT response MATCHES "${regex}")
        message(FATAL_ERROR "wrong answer for ${what}:\n${response}")
    endif()
endforeach()
