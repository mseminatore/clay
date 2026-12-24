# Debugging and editor support

Clay has three debugging tools: bytecode tracing, an interactive stepper, and a
Debug Adapter Protocol server for full source-level debugging in VS Code. A
[profiler](#profiling) shows where a program spends its time.
Natively compiled programs can also be debugged with gdb, lldb or Visual Studio,
which step through Clay source via `#line` directives (see
[native compilation](native-and-plugins.md)).

## Tracing and stepping

**Bytecode tracing** (`--trace`) shows each VM opcode as it executes:

```
$ clay --trace
>>> 2 + 3
0000  PUSH_CONST      0
0003  PUSH_CONST      1
0006  PUSH_CONST      2
0009  CALL_NATIVE     768 3
0013  HALT
=> 5
```

**Interactive stepping** (`--step`) pauses at each source line:

```
$ clay --step
>>> x = 10
  1 | x = 10
[step] s
Stack (0):
[step] n
>>>
```

Step commands: `n` = next line, `c` = continue, `s` = show stack, `q` = quit.

**VS Code Debugging** (`--dap`) provides a full Debug Adapter Protocol server for VS Code:

- Set breakpoints by clicking in the gutter
- **Conditional breakpoints** — right-click a breakpoint, set a condition expression (e.g., `x > 10` or `name`)
- **Hit count breakpoints** — break only on the Nth hit (right-click → Edit Hit Count)
- Step through code line by line (Next, Step In, Step Out)
- **Pause** running programs with the pause button
- **Watch expressions** — evaluate variables and dot-notation (e.g., `obj.slot.nested`) in the debug console and on hover. A bare name is looked up as a local variable or parameter in scope first, then (inside a method) as a slot of `self` or of its prototypes, then as a global; `self` is the receiver
- Inspect global variables in the Variables panel (expand objects and arrays). Stopped in a method, a **Self** scope lists the slots of `self` and of the prototypes it inherits them from. The **Locals** scope lists the parameters and local variables in scope by name (also ones a block captured, and ones inside an inlined loop only while the loop runs). Selecting a frame in the Call Stack shows that frame's Locals and Self, and watch/hover expressions are evaluated in it. (If the call stack cannot be matched to the VM's frames, as can happen across a fiber, an outer frame shows no Locals or Self rather than the wrong ones.)
- View the call stack
- Pause on exceptions

To use: install the Clay extension from `editors/vscode/clay-lang/`, add a launch configuration:

```json
{
  "type": "clay",
  "request": "launch",
  "name": "Debug Clay",
  "program": "${file}",
  "clayPath": "path/to/clay"
}
```

Then press F5 to start debugging.

## Profiling

`clay --profile` runs a program and records what it is doing every millisecond:

```
$ clay --profile server.clay
clay: profile of 5321 ms (5321 samples) in server.folded
```

`--profile=<file>` names the file. It holds folded stacks, the text most flame graph
tools read: a line for each distinct stack of calls, oldest first, and how many
samples (milliseconds) were taken in it:

```
server.clay;Server handle;each;value {server.clay:40};Page render;join 212
```

A method is named with its prototype (`Page render`), or with where it is when that has
no name; a call that runs a block with where the block is (`value {server.clay:40}`);
and a built-in by its selector alone. Draw it with
[clay-plot](https://github.com/mseminatore/clay-plot):

```clay norun
import("plot")
Plot figure(#{figsize: [12, 8]})
Plot flamegraph(File read("server.folded"), #{unit: "ms"})
Plot savefig("server.html")         // hover for times, click to zoom
```

- Time is elapsed time, so sleeping and waiting for the network count.
- Ctrl-C ends the program and still writes the profile. A second one ends it at once.
- Operators on numbers, `at` and `size` on Arrays, and loops and conditions that run in
  place aren't calls, so their time belongs to the method or block they are in.
- Only the main thread is profiled: a `parallelMap` shows as the time spent waiting for it.
- It works for programs run by the VM, not ones compiled with `--compile`.

## VS Code extension

**Syntax highlighting:** A TextMate grammar extension is included at `editors/vscode/clay-lang/`. To install:

```sh
# macOS / Linux — symlink into your extensions folder
ln -s "$(pwd)/editors/vscode/clay-lang" ~/.vscode/extensions/clay-lang
```

```powershell
# Windows (PowerShell as Admin) — create a junction
$ext = "$env:USERPROFILE\.vscode\extensions\clay-lang"
New-Item -ItemType Junction -Path $ext -Target (Resolve-Path "editors\vscode\clay-lang").Path
```

Then restart VS Code. See [`editors/vscode/clay-lang/README.md`](../editors/vscode/clay-lang/README.md) for details.

**Build, run & debug:** The `.vscode/` folder provides ready-to-use integration (requires CMake Tools and C/C++ extensions):

| Feature | How |
|---------|-----|
| Build all | `Ctrl+Shift+B` (default build task) |
| Run tests | `Ctrl+Shift+P` → "Run Test Task" |
| **Run current .clay file** | Launch: "Run: Current .clay File" |
| Debug test runner | Launch: "Debug: Test Runner" |
| Debug VM REPL | Launch: "Debug: VM REPL" |
| Compile to native + debug | Launch: "Debug: Compiled .clay Program" |
| Compile to C only | Task: "Compile .clay to C Only" |
| **Debug Clay program** | Launch: "Debug Clay Program" (uses DAP) |

The Clay extension includes a **Debug Adapter** that supports source-level debugging of `.clay` files. Set breakpoints, step through code, and inspect variables — all within VS Code. The adapter communicates with `clay --dap` over the Debug Adapter Protocol.

In compiled mode, `#line` directives map generated C back to `.clay` source lines, so the Visual Studio debugger steps through Clay code directly.

---

[← Guide index](README.md)
