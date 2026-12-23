# selfhost_bricks.cmake — `clayc bricks` (selfhost/clay-bricks, a port of
# src/compiler/bricks.c) must do what `clay bricks` does: the same output,
# exit status, brick.json, brick.lock and bricks/ directory, command by
# command, in two copies of a project. clayc runs on the VM here
# (`clay selfhost/clayc.clay bricks ...`); cmake/selfhost_run.cmake checks a
# few commands with the native clayc.
#
# Nothing touches the network: the dependencies are git repositories made
# here, which a git config (GIT_CONFIG_GLOBAL) puts in place of
# https://example.test/. Skipped without git 2.32 or later.
#
#   cmake -DCLAY=<clay binary> -DROOT=<source dir> -DWORK=<scratch dir>
#         -P selfhost_bricks.cmake

foreach(var CLAY ROOT WORK)
    if(NOT ${var})
        message(FATAL_ERROR "selfhost_bricks.cmake: ${var} is not set")
    endif()
endforeach()

find_program(GIT git)
if(NOT GIT)
    message(STATUS "skipped: git not found")
    return()
endif()
execute_process(COMMAND "${GIT}" --version OUTPUT_VARIABLE git_version)
string(REGEX MATCH "[0-9]+\\.[0-9]+" git_version "${git_version}")
if(git_version VERSION_LESS 2.32)
    message(STATUS "skipped: git ${git_version} is older than 2.32 (GIT_CONFIG_GLOBAL)")
    return()
endif()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/clay/proj" "${WORK}/clayc/proj" "${WORK}/src" "${WORK}/repos/acme")
file(WRITE "${WORK}/empty" "")

# --- git: only this configuration, with the repositories below standing in
# for https://example.test/
if(WORK MATCHES "^/")
    set(repos_url "file://${WORK}/repos/")
else()
    set(repos_url "file:///${WORK}/repos/")     # a Windows drive path
endif()
file(WRITE "${WORK}/gitconfig"
"[url \"${repos_url}\"]
	insteadOf = https://example.test/
[protocol \"file\"]
	allow = always
[user]
	name = clay
	email = clay@example.test
[init]
	defaultBranch = main
[commit]
	gpgsign = false
[core]
	autocrlf = false
[advice]
	detachedHead = false
")
set(ENV{GIT_CONFIG_GLOBAL} "${WORK}/gitconfig")
set(ENV{GIT_CONFIG_NOSYSTEM} 1)

function(git dir)
    execute_process(COMMAND "${GIT}" ${ARGN} WORKING_DIRECTORY "${dir}"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "git ${ARGN} failed in ${dir} (${rc}):\n${out}")
    endif()
endfunction()

# commit everything in src/<name> with message <msg>
function(commit name msg)
    if(NOT EXISTS "${WORK}/src/${name}/.git")
        git("${WORK}/src/${name}" init -q)
    endif()
    git("${WORK}/src/${name}" add -A)
    git("${WORK}/src/${name}" commit -q -m "${msg}")
endfunction()

function(publish name)
    git("${WORK}" clone -q --bare "src/${name}" "repos/acme/${name}")
endfunction()

# lib-b: no dependencies; tagged v1.0, then one more commit
file(WRITE "${WORK}/src/lib-b/brick.json"
     "{\n  \"name\": \"lib-b\",\n  \"version\": \"1.0.0\",\n  \"main\": \"src/main.clay\",\n  \"deps\": {}\n}\n")
file(WRITE "${WORK}/src/lib-b/src/main.clay" "LibB = Object clone { v() { 1 } }\n")
commit(lib-b one)
git("${WORK}/src/lib-b" tag v1.0)
file(WRITE "${WORK}/src/lib-b/src/main.clay" "LibB = Object clone { v() { 2 } }\n")
commit(lib-b two)
# lib-a: depends on lib-b (and has a key Clay doesn't know)
file(WRITE "${WORK}/src/lib-a/brick.json"
     "{\n  \"name\": \"lib-a\",\n  \"version\": \"0.1.0\",\n  \"license\": \"MIT\",\n  \"deps\": {\n    \"lib-b\": \"example.test/acme/lib-b\"\n  }\n}\n")
file(WRITE "${WORK}/src/lib-a/src/main.clay" "LibA = Object clone\n")
commit(lib-a one)
# mono: two bricks in one repository, one depending on the other
file(WRITE "${WORK}/src/mono/json/brick.json" "{ \"name\": \"json\", \"version\": \"0.1.0\" }\n")
file(WRITE "${WORK}/src/mono/text/brick.json"
     "{ \"name\": \"text\", \"deps\": { \"mono/json\": \"example.test/acme/mono/json\" } }\n")
commit(mono one)
# nat: a native brick
file(WRITE "${WORK}/src/nat/brick.json"
     "{ \"name\": \"nat\", \"version\": \"0.1.0\",
  \"native\": { \"plugin\": \"nat\", \"sources\": [\"native/a.c\", \"native/b.c\"], \"cflags\": [\"-O2\"],
              \"libs-linux\": [\"-lm\"], \"libs-macos\": [\"-lm\"], \"libs-windows\": [] } }\n")
file(WRITE "${WORK}/src/nat/native/a.c" "/* a */\n")
file(WRITE "${WORK}/src/nat/native/b.c" "/* b */\n")
commit(nat one)
# cyc-a and cyc-b depend on each other
file(WRITE "${WORK}/src/cyc-a/brick.json"
     "{ \"name\": \"cyc-a\", \"deps\": { \"cyc-b\": \"example.test/acme/cyc-b\" } }\n")
file(WRITE "${WORK}/src/cyc-b/brick.json"
     "{ \"name\": \"cyc-b\", \"deps\": { \"cyc-a\": \"example.test/acme/cyc-a\" } }\n")
commit(cyc-a one)
commit(cyc-b one)
# bad: a dependency that must be rejected
file(WRITE "${WORK}/src/bad/brick.json"
     "{ \"name\": \"bad\", \"deps\": { \"x\": \"example.test/acme/x y\" } }\n")
commit(bad one)
# "clay": the Clay versions a brick needs
file(WRITE "${WORK}/src/future/brick.json" "{ \"name\": \"future\", \"clay\": \">=99\" }\n")
commit(future one)
# current: a range this Clay satisfies, also when it is a prerelease (which
# only a comparator naming that prerelease admits)
execute_process(COMMAND "${CLAY}" --version OUTPUT_VARIABLE clay_version OUTPUT_STRIP_TRAILING_WHITESPACE)
string(REGEX REPLACE "^clay " "" clay_version "${clay_version}")
file(WRITE "${WORK}/src/current/brick.json"
     "{ \"name\": \"current\", \"clay\": \">=${clay_version} <99\", \"deps\": { \"lib-b\": \"example.test/acme/lib-b\" } }\n")
commit(current one)
# old: deprecated (control characters in the reason are dropped)
file(WRITE "${WORK}/src/old/brick.json"
     "{ \"name\": \"old\", \"version\": \"0.1.0\", \"deprecated\": \"use \\\"lib-b\\\" instead\\u001b[31m\" }\n")
commit(old one)
file(WRITE "${WORK}/src/oddrange/brick.json" "{ \"name\": \"oddrange\", \"clay\": \"^abc\" }\n")
commit(oddrange one)
# pin-a: depends on lib-a (which depends on lib-b) and pins lib-b itself
file(WRITE "${WORK}/src/pin-a/brick.json"
     "{ \"name\": \"pin-a\", \"deps\": { \"lib-a\": \"example.test/acme/lib-a\", \"lib-b\": \"example.test/acme/lib-b@v1.0\" } }\n")
commit(pin-a one)
# clay-tool: a repository named unlike its brick ("tool"); clay-taken calls
# itself lib-a, a name a dependency already has
file(WRITE "${WORK}/src/clay-tool/brick.json" "{ \"name\": \"tool\", \"version\": \"0.1.0\" }\n")
commit(clay-tool one)
file(WRITE "${WORK}/src/clay-taken/brick.json" "{ \"name\": \"lib-a\" }\n")
commit(clay-taken one)
foreach(name lib-a lib-b mono nat cyc-a cyc-b bad future current old oddrange pin-a clay-tool clay-taken)
    publish(${name})
endforeach()

# --- the two projects
set(failed "")
set(steps 0)
set(last "")

# Run `bricks <args>` with clay and with clayc, each in its project; input is
# an empty file, so nothing waits for an answer
macro(both)
    execute_process(COMMAND "${CLAY}" bricks ${ARGN}
                    WORKING_DIRECTORY "${WORK}/clay/proj" INPUT_FILE "${WORK}/empty" TIMEOUT 300
                    RESULT_VARIABLE rc_a OUTPUT_VARIABLE out_a ERROR_VARIABLE out_a)
    execute_process(COMMAND "${CLAY}" "${ROOT}/selfhost/clayc.clay" bricks ${ARGN}
                    WORKING_DIRECTORY "${WORK}/clayc/proj" INPUT_FILE "${WORK}/empty" TIMEOUT 300
                    RESULT_VARIABLE rc_b OUTPUT_VARIABLE out_b ERROR_VARIABLE out_b)
    string(REPLACE "\r" "" out_a "${out_a}")
    string(REPLACE "\r" "" out_b "${out_b}")
    string(REPLACE "clayc bricks" "clay bricks" out_b "${out_b}")
    math(EXPR steps "${steps} + 1")
    set(last "${out_a}")
    if(NOT rc_a STREQUAL rc_b OR NOT out_a STREQUAL out_b)
        list(APPEND failed "bricks ${ARGN}")
        message("--- bricks ${ARGN}: clay (exit ${rc_a}) ---\n${out_a}--- clayc (exit ${rc_b}) ---\n${out_b}")
    endif()
endmacro()

# what the last `clay bricks` printed (so the comparison isn't of two failures)
macro(expect text)
    string(FIND "${last}" "${text}" at)
    if(at LESS 0)
        list(APPEND failed "expected \"${text}\"")
        message("--- expected \"${text}\" in:\n${last}")
    endif()
endmacro()

# every file under dir with its contents (CR dropped), to compare two trees
function(tree_state dir out)
    file(GLOB_RECURSE found RELATIVE "${dir}" "${dir}/*" )
    list(SORT found)
    set(state "")
    foreach(f ${found})
        file(READ "${dir}/${f}" text)
        string(REPLACE "\r" "" text "${text}")
        string(APPEND state "--- ${f}\n${text}")
    endforeach()
    set(${out} "${state}" PARENT_SCOPE)
endfunction()

macro(expect_not text)
    string(FIND "${last}" "${text}" at)
    if(NOT at LESS 0)
        list(APPEND failed "unexpected \"${text}\"")
        message("--- unexpected \"${text}\" in:\n${last}")
    endif()
endmacro()

macro(same_tree what name)
    tree_state("${WORK}/clay/proj/${name}" tree_a)
    tree_state("${WORK}/clayc/proj/${name}" tree_b)
    if(NOT tree_a STREQUAL tree_b OR tree_a STREQUAL "")
        list(APPEND failed "files ${what}")
        message("--- files ${what}: clay ---\n${tree_a}--- clayc ---\n${tree_b}")
    endif()
endmacro()

function(read_state dir out)
    set(state "")
    foreach(f brick.json brick.lock)
        if(EXISTS "${dir}/${f}")
            file(READ "${dir}/${f}" text)
            string(REPLACE "\r" "" text "${text}")
        else()
            set(text "(none)\n")
        endif()
        string(APPEND state "--- ${f}\n${text}")
    endforeach()
    file(GLOB entries RELATIVE "${dir}" "${dir}/bricks/*" "${dir}/bricks/*/*")
    list(SORT entries)
    string(REPLACE ";" "\n" entries "${entries}")
    set(${out} "${state}--- bricks/\n${entries}\n" PARENT_SCOPE)
endfunction()

macro(same_state what)
    read_state("${WORK}/clay/proj" state_a)
    read_state("${WORK}/clayc/proj" state_b)
    if(NOT state_a STREQUAL state_b)
        list(APPEND failed "files ${what}")
        message("--- files ${what}: clay ---\n${state_a}--- clayc ---\n${state_b}")
    endif()
endmacro()

macro(write_both file text)
    file(WRITE "${WORK}/clay/proj/${file}" "${text}")
    file(WRITE "${WORK}/clayc/proj/${file}" "${text}")
endmacro()

macro(remove_both)
    foreach(entry ${ARGN})
        file(REMOVE_RECURSE "${WORK}/clay/proj/${entry}" "${WORK}/clayc/proj/${entry}")
    endforeach()
endmacro()

# usage and errors, before there is a brick.json
both()
both(bogus)
both(list)
both(install)
both(update)
both(add example.test/acme/lib-a)
both(remove)
both(remove x)
both(info)
both(add)
both(add a b c)

# help: asked for, it is output and a success
both(--help)
expect("Commands:")
both(help)
both(-h)

# new: a brick in a new folder, Clay and native, and what is refused
both(new)
both(new Bad_Name)
both(new -x)
both(new a b)
both(new demo-kit)
expect("Created brick 'demo-kit' in demo-kit/")
expect("demo-kit/.github/workflows/test.yml")
both(new demo-kit)
expect("already exists")
both(new nat-kit --native)
expect("Created native brick 'nat-kit' in nat-kit/")
both(new plain-kit --no-ci)
expect("Created brick 'plain-kit' in plain-kit/")
expect_not(".github")
same_tree("of a new brick" demo-kit)
same_tree("of a new native brick" nat-kit)
same_tree("of a new brick without CI" plain-kit)
remove_both(demo-kit nat-kit plain-kit)

both(init)
expect("Created brick.json for 'proj'")
both(init)
both(list)
both(install)
both(update)
same_state("after init")

# add: a brick with a dependency, a pinned one under another name, bricks
# inside a repository, a native brick, and what must be refused
both(add example.test/acme/lib-a)
expect("Installing lib-b from https://example.test/acme/lib-b...")
expect("Added 'lib-a' to brick.json")
both(add example.test/acme/lib-a)
both(add "example.test/acme/x y")
both(add example.test/acme)
both(add example.test/acme/lib-b@v1.0 "bad name")
both(add example.test/acme/lib-b@v1.0 libb)
both(add example.test/acme/mono/json)
expect("Installed mono/json")
both(add example.test/acme/mono/text mono2)
both(add -y example.test/acme/nat)
expect("(2 source files)")
both(add example.test/acme/nat nat2)
both(add example.test/acme/missing)
both(add example.test/acme/mono/nope)
both(add example.test/acme/cyc-a)
expect("Added 'cyc-a' to brick.json")
both(add example.test/acme/bad)
expect("removed the partial install bricks/bad")
both(add example.test/acme/lib-b lib-a)
both(add example.test/acme/nat lib-b)
expect("is already installed from")
# without a name, a brick takes the one its brick.json gives, if it's free;
# the same repository again is that dependency
both(add example.test/acme/clay-tool)
expect("Named it 'tool'")
both(add example.test/acme/clay-tool)
expect("'tool' is already a dependency")
both(add example.test/acme/clay-taken)
expect("note: its brick.json calls it 'lib-a'")
same_state("after add")

# install: nothing to do, from brick.lock, and without it
both(list)
both(install)
expect("Dependencies already locked and up to date.")
remove_both(bricks/lib-a bricks/libb)
both(install)
expect("(from brick.lock)")
same_state("after install from brick.lock")
remove_both(brick.lock)
both(install)
same_state("after install")

# update: nothing new, then a new commit in lib-a
both(update)
expect("Everything was already up to date.")
file(WRITE "${WORK}/src/lib-a/src/main.clay" "LibA = Object clone { more = 1 }\n")
commit(lib-a two)
git("${WORK}/src/lib-a" push -q "${WORK}/repos/acme/lib-a" HEAD:main)
both(update)
expect("Updated 1 of 11 dependencies.")      # (and lib-b and cyc-b, theirs)
remove_both(bricks/libb)
both(update)
expect("libb: not installed, installing...")
same_state("after update")

both(remove lib-a)
both(remove mono/json)
both(remove nope)
both(remove mono2/text)
same_state("after remove")

# add and remove change only "deps": other fields, the native section with its
# per-platform lists, the key order and the formatting stay as written
macro(expect_in_file text)
    file(READ "${WORK}/clay/proj/brick.json" json_now)
    string(FIND "${json_now}" "${text}" at)
    if(at LESS 0)
        list(APPEND failed "brick.json lost: ${text}")
        message("--- brick.json lost \"${text}\":\n${json_now}")
    endif()
endmacro()

write_both(brick.json "{
  \"name\": \"p\",
  \"license\": \"MIT\",
  \"keywords\": [\"a\", \"b\"],
  \"deps\": {
    \"lib-b\": \"example.test/acme/lib-b\"
  },
  \"native\": { \"plugin\": \"p\", \"sources\": [\"a.c\"], \"libs-linux\": [\"-lm\"], \"libs-macos\": [\"-lm\"], \"libs-windows\": [] },
  \"x\": 1
}
")
remove_both(bricks brick.lock)
both(add example.test/acme/lib-a)
expect("Added 'lib-a' to brick.json")
expect_in_file("\"license\": \"MIT\",")
expect_in_file("\"libs-linux\": [\"-lm\"], \"libs-macos\": [\"-lm\"], \"libs-windows\": []")
expect_in_file("    \"lib-a\": \"example.test/acme/lib-a\"")
both(remove lib-b)
expect_in_file("\"keywords\": [\"a\", \"b\"],")
expect_in_file("\"x\": 1")
same_state("after add and remove in a manifest with other fields")
# no "deps" at all, a one-line manifest, and one with Windows line ends
write_both(brick.json "{ \"name\": \"p\", \"license\": \"MIT\" }\n")
remove_both(bricks brick.lock)
both(add example.test/acme/lib-b)
expect_in_file("\"license\": \"MIT\",")
expect_in_file("\"deps\": {")
both(remove lib-b)
expect_in_file("\"deps\": {}")
same_state("after add and remove in a manifest without deps")
write_both(brick.json "{\r\n  \"name\": \"p\",\r\n  \"license\": \"MIT\"\r\n}\r\n")
remove_both(bricks brick.lock)
both(add example.test/acme/lib-b)
same_state("after add in a manifest with Windows line ends")
# (read_state drops \r, so look at the files themselves: same bytes, and
# every line end still \r\n)
file(READ "${WORK}/clay/proj/brick.json" crlf_a HEX)
file(READ "${WORK}/clayc/proj/brick.json" crlf_b HEX)
string(REGEX REPLACE "(..)" "\\1;" crlf_bytes "${crlf_a}")
set(crlf_ok TRUE)
if(NOT crlf_a STREQUAL crlf_b)
    set(crlf_ok FALSE)
endif()
set(prev "")
foreach(byte ${crlf_bytes})
    if(byte STREQUAL "0a" AND NOT prev STREQUAL "0d")
        set(crlf_ok FALSE)          # a bare \n
    endif()
    set(prev "${byte}")
endforeach()
if(NOT crlf_a MATCHES "6c69622d62")      # "lib-b": the new dependency is in
    set(crlf_ok FALSE)
endif()
if(NOT crlf_ok)
    list(APPEND failed "Windows line ends in brick.json")
    message("--- Windows line ends (hex): clay ---\n${crlf_a}\n--- clayc ---\n${crlf_b}")
endif()

# a brick.json as loosely written as the reader allows, then rewritten
write_both(brick.json "{ \"name\": \"p\", \"version\": \"2\", \"deps\": { \"lib-b\": \"example.test/acme/lib-b\" \"cyc-a\": \"example.test/acme/cyc-a\", },
  \"native\": { \"plugin\": \"p\", \"sources\": [\"a.c\"], \"cflags\": [\"-O2\", \"-I@/inc\"], \"libs\": [] },
  \"extra\": [1, {\"a\": \"]\"}], \"n\": 12 }\n")
both(list)
both(install)
both(update)
both(add example.test/acme/lib-a)
both(remove cyc-a)
same_state("after a loosely written brick.json")

# "clay" ranges: a dependency's, and the project's own
write_both(brick.json "{ \"name\": \"p\" }\n")
remove_both(bricks brick.lock)
both(add example.test/acme/future)
expect("error: future needs Clay >=99, but this is Clay ")
expect("removed the partial install bricks/future")
both(add example.test/acme/oddrange)
expect("error: oddrange's brick.json has an invalid \"clay\" version range '^abc'")
both(add example.test/acme/current)
expect("Added 'current' to brick.json")
both(add example.test/acme/old)
expect("warning: old is deprecated: use \"lib-b\" insteadu001b[31m")
expect("Added 'old' to brick.json")
both(remove old)
same_state("after adding bricks with clay ranges")
write_both(brick.json "{ \"name\": \"p\", \"clay\": \">=99\", \"deps\": { \"lib-b\": \"example.test/acme/lib-b\" } }\n")
both(install)
expect("error: this project needs Clay >=99, but this is Clay ")
write_both(brick.json "{ \"name\": \"p\", \"clay\": \">=1.2.3.4\" }\n")
both(install)
expect("error: brick.json has an invalid \"clay\" version range")

# brick.lock holds the whole tree; a brick's own pin wins over one further
# down; installing from brick.lock puts a dependency's dependency back at its
# locked commit, and update moves it on
macro(expect_both_file file text)
    foreach(side clay clayc)
        file(READ "${WORK}/${side}/proj/${file}" now)
        string(FIND "${now}" "${text}" at)
        if(at LESS 0)
            list(APPEND failed "${side}: ${file} lacks ${text}")
            message("--- ${side}: ${file} lacks \"${text}\":\n${now}")
        endif()
    endforeach()
endmacro()
write_both(brick.json "{ \"name\": \"p\" }\n")
remove_both(bricks brick.lock)
both(add example.test/acme/pin-a)
expect("Added 'pin-a' to brick.json")
expect_both_file(brick.lock "\"dependency_of\": \"pin-a\"")
expect_both_file(bricks/lib-b/src/main.clay "v() { 1 }")      # pin-a's lib-b@v1.0, not lib-a's
same_state("after adding a brick that pins a dependency of its dependency")
write_both(brick.json "{ \"name\": \"p\" }\n")
remove_both(bricks brick.lock)
both(add example.test/acme/lib-a)
expect_both_file(brick.lock "\"lib-b\": {")
expect_both_file(bricks/lib-b/src/main.clay "v() { 2 }")
file(WRITE "${WORK}/src/lib-b/src/main.clay" "LibB = Object clone { v() { 3 } }\n")
commit(lib-b three)
git("${WORK}/src/lib-b" push -q "${WORK}/repos/acme/lib-b" HEAD:main)
both(install)
expect("Dependencies already locked and up to date.")
remove_both(bricks/lib-b)
both(install)
expect("(from brick.lock)")
expect_both_file(bricks/lib-b/src/main.clay "v() { 2 }")      # the locked commit, not the newest
same_state("after installing a dependency's dependency from brick.lock")
both(update)
expect("Updated 1 of 2 dependencies.")
expect_both_file(bricks/lib-b/src/main.clay "v() { 3 }")
same_state("after updating a dependency's dependency")

# a pin edited in brick.json: install moves the checkout to it
macro(git_both dir)
    git("${WORK}/clay/proj/${dir}" ${ARGN})
    git("${WORK}/clayc/proj/${dir}" ${ARGN})
endmacro()
write_both(brick.json "{ \"name\": \"p\", \"deps\": { \"lib-b\": \"example.test/acme/lib-b@v1.0\" } }\n")
remove_both(bricks brick.lock)
both(install)
expect_both_file(bricks/lib-b/src/main.clay "v() { 1 }")
git("${WORK}/src/lib-b" tag v2.0)
git("${WORK}/src/lib-b" push -q "${WORK}/repos/acme/lib-b" v2.0)
write_both(brick.json "{ \"name\": \"p\", \"deps\": { \"lib-b\": \"example.test/acme/lib-b@v2.0\" } }\n")
both(install)
expect(" -> ")
expect_not("already installed")
expect_both_file(bricks/lib-b/src/main.clay "v() { 3 }")
expect_both_file(brick.lock "lib-b@v2.0")
same_state("after editing a pin in brick.json")

# add changes the pin of a dependency it already has
both(add example.test/acme/lib-b@v1.0)
expect("Changed 'lib-b' from example.test/acme/lib-b@v2.0 to example.test/acme/lib-b@v1.0")
expect_both_file(bricks/lib-b/src/main.clay "v() { 1 }")
expect_both_file(brick.json "lib-b@v1.0")
expect_both_file(brick.lock "lib-b@v1.0")
both(add example.test/acme/lib-b@v1.0)
expect("'lib-b' is already a dependency")
both(add example.test/acme/lib-b@v9)
expect("error: could not check out 'v9' for lib-b")
expect("'lib-b' was not changed")
expect_both_file(brick.json "lib-b@v1.0")
expect_both_file(bricks/lib-b/src/main.clay "v() { 1 }")
both(add example.test/acme/lib-a lib-b)
expect("'lib-b' is already a dependency, from example.test/acme/lib-b@v1.0")
same_state("after changing a pin with add")

# a checkout moved by hand goes back to its locked commit; a locked commit
# that can't be checked out is an error, not a warning
git_both(bricks/lib-b checkout -q v2.0)
both(install)
expect("(from brick.lock)")
expect_both_file(bricks/lib-b/src/main.clay "v() { 1 }")
same_state("after installing over a checkout moved by hand")
foreach(side clay clayc)
    file(READ "${WORK}/${side}/proj/brick.lock" lock_text)
    string(REGEX REPLACE "\"resolved\": \"[0-9a-f]+\"" "\"resolved\": \"0000000000000000000000000000000000000000\"" lock_text "${lock_text}")
    file(WRITE "${WORK}/${side}/proj/brick.lock" "${lock_text}")
endforeach()
both(install)
expect("error: could not check out '0000000000000000000000000000000000000000' for lib-b")
expect("1 dependencies failed to install.")
expect_both_file(bricks/lib-b/src/main.clay "v() { 1 }")

# a brick that pins a version of a dependency the project asks for otherwise
write_both(brick.json "{ \"name\": \"p\", \"deps\": { \"lib-b\": \"example.test/acme/lib-b\", \"pin-a\": \"example.test/acme/pin-a\" } }\n")
remove_both(bricks brick.lock)
both(install)
expect("warning: pin-a asks for example.test/acme/lib-b@v1.0 as 'lib-b'; using example.test/acme/lib-b (from this project)")
expect_not("lib-a asks for")      # (lib-a takes any version)
same_state("after installing over another brick's pin")

# only https; only the native flags that can't bring in code from elsewhere
write_both(brick.json "{ \"name\": \"p\", \"deps\": { \"lib-b\": \"http://example.test/acme/lib-b\" } }\n")
both(install)
expect("is fetched over http (http://example.test/acme/lib-b); bricks come over https only")
write_both(brick.json "{ \"name\": \"p\" }\n")
both(add http://example.test/acme/lib-b)
expect("error: http://example.test/acme/lib-b is fetched over http; bricks come over https only")
foreach(flag "-fplugin=x.so" "-include" "-Bx" "-specs=x" "-Wl,-plugin,x.so" "-Wp,-MD" "-Xlinker")
    write_both(brick.json "{ \"name\": \"p\", \"native\": { \"plugin\": \"p\", \"sources\": [\"a.c\"], \"cflags\": [\"${flag}\"] } }\n")
    both(list)
    expect("rejecting native flag \"${flag}\"")
endforeach()
write_both(brick.json "{ \"name\": \"p\", \"native\": { \"plugin\": \"p\", \"sources\": [\"a.c\"],
  \"cflags\": [\"-DX=1\", \"-UY\", \"-I@/inc\", \"-O3\", \"-g\", \"-std=c99\", \"-ffast-math\", \"-mavx2\", \"-Wall\", \"-pthread\"],
  \"libs\": [\"-L@/lib\", \"-lm\", \"-Wl,-framework,Accelerate\"] } }\n")
both(list)
expect_not("rejecting")

# invalid manifests
write_both(brick.json "{ \"name\": \"p\", \"deps\": { \"x\": \"bad url\" } }\n")
both(list)
both(install)
write_both(brick.json "{ \"name\": \"p\", \"native\": { \"plugin\": \"p\", \"sources\": [\"a.c\"], \"cflags\": [\"-O2 -x\"] } }\n")
both(list)
write_both(brick.json "{ \"name\": \"p\", \"native\": { \"plugin\": \"p\" } }\n")
both(update)
write_both(brick.json "[]\n")
both(list)
both(remove x)

if(failed)
    list(LENGTH failed nfail)
    string(REPLACE ";" "\n  " list "${failed}")
    message(FATAL_ERROR "${nfail} of ${steps} bricks commands differ between clay and clayc:\n  ${list}")
endif()
message(STATUS "${steps} bricks commands do the same under clay and clayc")
