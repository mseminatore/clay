# Known limitations

Clay is young. These are the rough edges we know about, what they look like
when you hit them, and how to work around them. Each is tracked for a future
release.

## Language

**A top-level variable can hide an inherited slot inside methods.** A slot
declared in an object's own `clone` body always wins over a top-level variable
of the same name. A slot the object only inherits from a prototype isn't known
when the method is compiled, so there the top-level variable wins:

```clay norun
Base = Object clone { path = "/etc/app.conf" }
Sub = Base clone {
    show() { path }            // the inherited slot isn't declared here
}
path = "./local.conf"
Sub show println               // ./local.conf
```

Write `self path` to read such a slot explicitly, or redeclare it in the
clone body.

**Top-level variables are shared by every file.** `import` has no file scope: the top-level
variables of a program and of everything it imports, bricks included, are one set of globals.
Two files that each assign `count` at their top level are using the same variable, so an
import can replace a value the importing file set earlier:

```clay norun
// lib.clay
count = 0

// main.clay
count = "mine"
import("lib.clay")
count println                  // 0
```

Blocks and methods are safe from this: a method's assignment never changes a top-level
variable, and a top-level block's changes only those of its own file (see
[Imports](language-tour.md#imports)). So keep a brick's own top-level names few and
distinctive, typically just the objects it provides. `import("lib.clay") as Lib` gives the
importer a namespace to read, but the imported file's top-level variables are still created
as globals.

**Recursion depth is limited by the C stack.** Every Clay method or block call that
recurses uses C stack. Programs run on a stack of 256 MB, which allows around 60,000 nested
method calls (somewhat fewer through blocks); beyond that, or in a fiber, which has a 256 KB
stack of its own (about 60 nested calls), the program raises a `RuntimeError`, "stack overflow:
recursion is too deep", that `try`/`catch` can handle. There is no tail-call elimination: loop
with `whileTrue` or `each` instead of recursing for long sequences.

Set the environment variable `CLAY_STACK_MB` to change the size: `CLAY_STACK_MB=1024` for deeper
recursion, `CLAY_STACK_MB=16` for a leaner process, or `CLAY_STACK_MB=0` to use the operating
system's own stack size (8 MB on Linux and macOS, 1 MB on Windows). Only the pages a program
uses are committed, so a big stack costs address space, not memory, until recursion reaches it.
It applies to `clay`, to compiled programs and to `clayc`.

**Socket calls block everything.** `Socket` reads, writes and accepts stop the whole
program (the VM, fibers and all) until they finish or time out. Give sockets a timeout
(`setTimeout`) and use `Socket select` to serve several at once. There is no TLS on raw sockets.

**A method or block takes at most 16 parameters** when it runs in the VM (the
default): more is a compile error, `too many parameters (17, max 16)`.
Native code (`clay --compile`) has no such limit. Pass a Dict or an object
instead of a long parameter list.

**Most built-in methods ignore extra arguments.** Methods written in Clay raise
`ArgumentError` when called with too many arguments, but those implemented in C
(other than `print` and `println`) silently drop them: `Math sqrt(4, 9)` is `2`.

**String literals and interpolation:**

- A Dict literal's key can't contain a NUL byte (`\0`, `\x00`): that is a
  compile error, as `set` refuses such a key at run time. Elsewhere a NUL in
  a string literal is an ordinary byte: `"ab\x00cd" length` is 5.
- The expression in `${...}` has to start on the line of the `${`; it may
  continue on the following lines.

**The cycle collector can't see every reference.** Reference cycles are
freed by a cycle collector (see [System](core-objects.md#system)), but it
follows only references held by objects' slots, arrays, dicts, blocks,
`setMethod` methods and prototypes. Anything else that holds an object keeps it
alive, cycle or not: a native plugin's own data and a suspended fiber's stack. With threads
(`-DCLAY_THREAD_SAFE=ON`) it runs only while no worker thread is running:
cycles dropped while threads run are collected after they have all finished
(`parallelMap` returning, the last spawned thread ending). A thread that never
ends delays that, and past a limit (about 32,000 objects per thread that are
still referenced when it lets go of them) some of its cycles are not collected.
`System liveObjects` growing steadily is the sign to look for.

**A bare `{` on the line after `clone` is read as the clone's body.** That is
how Allman-style bodies work (`Point = Object clone` then `{` alone on the
next line). A block statement written with its `{` alone on the line directly
after a `clone` line is therefore misread; put something after the `{`, or a
blank statement between them.

## Native compilation

**`clay --compile` runs from a build tree.** `clay-native.cfg`, written next to
the `clay` binary by CMake, records paths inside the build directory, and there
is no `cmake --install` yet. Build Clay from source and run it from there.

## REPL

**A program or REPL session has at most 65,536 distinct constants.** Each
different number or string literal (and each name the code sends or assigns)
takes one, however often it is used. Past that, compiling stops with `too many
constants`; restart the REPL if a session gets there.

**A program's top-level code compiles to at most 1 MiB of bytecode.** The
top-level code includes every imported brick's (each `Object clone { ... }`
counts; method and block bodies are compiled separately), so it is a limit
only for very large programs. One branch or loop in a method or block can
skip over at most 32 KiB of bytecode, a few thousand statements. Past either,
compiling stops with an error naming the line: move code into methods.

## Self-hosting

**`clayc` running inside `clay`'s VM can only build native executables (and run
`bricks`).** Only one VM runs per process, so `clay selfhost/clayc.clay program.clay`
cannot run the program. Build a native `clayc` first
(`clay --compile -o clayc selfhost/clayc.clay`) to compile and run programs.
`clayc` also doesn't yet support MSVC; on Windows, use `clay --compile`.

---

[← Guide index](README.md)
