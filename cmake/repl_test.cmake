# repl_test.cmake — feed lines to the VM REPL and check what it prints. The REPL decides
# when a statement is complete by counting brackets; the quotes and braces of strings
# nested in a string's ${ ... } must not throw that count off (a line it thought was
# unfinished would wait for more input and print nothing).
#
#   cmake -DCLAY=<clay binary> -DWORK=<scratch dir> -P repl_test.cmake

foreach(var CLAY WORK)
    if(NOT ${var})
        message(FATAL_ERROR "repl_test.cmake: ${var} is not set")
    endif()
endforeach()

file(MAKE_DIRECTORY "${WORK}")
file(WRITE "${WORK}/repl_input.txt" [=[
d = #{"k": 5}
"v=${d get("k")}" println
x = "${ "{" }"
x println
"a ${ "}" } b" println
y = "${ '}' == '}' }"
y println
[1, 2] each { |v|
  "n=${ v + 1 } ${ "}" }" println
}
"after" println
]=])

execute_process(COMMAND "${CLAY}"
                INPUT_FILE "${WORK}/repl_input.txt"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err
                TIMEOUT 30)

foreach(want "v=5" "\n{\n" "a } b" "true" "n=2 }" "n=3 }" "after")
    if(NOT out MATCHES "${want}")
        message(FATAL_ERROR "the REPL did not print '${want}':\n${out}\n${err}")
    endif()
endforeach()
