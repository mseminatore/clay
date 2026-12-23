# Core objects

The built-in prototypes, starting with a summary table and followed by the
larger ones in detail. Arrays, strings, numbers and Dicts are introduced in the
[language tour](language-tour.md).

| Prototype | Methods |
|-----------|---------|
| Object | `clone()`, `new(args...)`, `toString()`, `println()`, `type()`, `methods()`, `slots()`, `inspect()`, `parent()`, `hasSlot(name)`, `getSlot(name)`, `setSlot(name, val)`, `hasMethod(name)`, `respondsTo(name)` (the same), `isA(proto)` (`proto` is the object or on its parent chain: `3 isA(Number)`), `copy()` (shallow: a sibling with the same parent and its own slots, methods and, for an Array or Dict, elements; a string, number, nil or boolean is itself; a block or an object holding a fiber, socket or plugin data raises `TypeError`), `setMethod(name, block)`, `doesNotUnderstand(name, args)` |
| Number | `+`, `-`, `*`, `/`, `%`, `<`, `>`, `<=`, `>=`, `==`, `!=`, `abs()`, `round()`, `floor()`, `ceil()` (integers), `sqrt()`, `isInteger()` / `isFloat()` (which kind it is: `2.0 isInteger` is false), `isEven()` / `isOdd()` (integers only), `between(lo, hi)` (inclusive), `toFixed(n)` (text with `n` digits after the point, 0 to 20, rounded half away from zero from the shortest text: `1.005 toFixed(2)` is `"1.01"`), `clamp(lo, hi)`, `lerp(to, t)`, `sign()`, `negated()`, `toFloat()`, `toInt()`, `toString()`, `toString(base)` (an integer in base 2 to 36: `255 toString(16)` is `"ff"`), `println()`, `times(block)` |
| String | `+`, `==`, `<`, `>`, `<=`, `>=` (byte by byte, the order `sort` uses), `length()`, `at(i)`, `byteAt(i)` (byte value, nil out of range), `bytes()` (Array of byte values), `chr(code)`, `fromBytes(array)` (`String fromBytes([72, 105])`), `contains(sub)`, `slice(start, end)`, `split(delim)`, `lines()` (split at newlines, `\r\n` too; no empty last line), `chars()` (Array of one-character strings), `count(sub)` (occurrences, not overlapping), `replace(old, new)`, `toInt()`, `toFloat()`, `trim()`, `trimLeft()`, `trimRight()`, `upper()`, `lower()`, `capitalize()` (first letter in upper case, the rest unchanged), `isEmpty()`, `isBlank()` (empty or only whitespace), `isDigit()`, `isAlpha()`, `isSpace()` (non-empty and every byte an ASCII digit / letter / whitespace), `startsWith(s)`, `endsWith(s)`, `removePrefix(s)`, `removeSuffix(s)` (the string without it, or unchanged), `reverse()`, `indexOf(sub)`, `lastIndexOf(sub)`, `repeat(n)`, `padLeft(n, ch)`, `padRight(n, ch)`, `match(pattern)`, `test(pattern)`, `print()`, `println()`, `toString()` |
| Array | `at(i)`, `setAt(i, val)`, `append(val)`, `push(val)`, `pop()`, `shift()`, `insert(i, val)`, `size()`, `length()`, `isEmpty()`, `each(block)`, `map(block)`, `parallelMap(block)`, `filter(block)`, `reduce(init, block)`, `find(block)` (each, map, filter and find pass the index as the block's second parameter: `{ |x, i| ... }`), `sort()`, `sort(block)` (stable; the block says whether `a` comes before `b`, `{ |a, b| a > b }`, or gives a number, negative for "before"), `reverse()`, `first()`, `last()`, `join(sep)`, `contains(val)`, `indexOf(val)`, `removeAt(i)`, `slice(start, end)`, `+` / `concat(other)` (new array), `flatten()`, `sum()`, `min()`, `max()`, `avg()`, `unique()`, `any(block)` / `all(block)` (without a block: are some / all elements truthy), `count()` / `count(block)` / `count(value)`, `reject(block)`, `flatMap(block)`, `partition(block)` (`[matching, rest]`), `sortBy(block)` (by the block's value, in `sort`'s order; stable), `minBy(block)` / `maxBy(block)`, `take(n)` / `drop(n)`, `zip(other)` (pairs, as long as the shorter), `remove(value)` (the first equal element), `clear()`, `copy()`, `==`, `!=`, `toString()` (blocks get the index too, as in `each`) |
| Block | `value(args...)`, `whileTrue { block }`, `whileFalse { block }` |
| Boolean | `ifTrue { block }`, `ifFalse { block }`, `not()`, `toString()` |
| Error | `message()`, `type()`, `line()`, `file()` (a bundled brick's file relative to `lib/`, e.g. `stdlib/test/src/main.clay`), `stackTrace()` (every recorded place in the code and the method or block it is in, newest first), `traceback()` (the report an uncaught error prints: repeats counted, long ones cut in the middle), `toString()` |
| Dict | keys are strings (any other key raises `ArgumentError`; a nil key finds nothing); `set(key, val)`, `get(key)`, `get(key, default)` (the default when the key is missing), `has(key)`, `remove(key)`, `size()`, `keys()`, `values()`, `each(block)`, `==`, `!=`, `toString()` (entries keep insertion order) |
| Math | `abs(n)`, `sqrt(n)`, `pow(b,e)`, `min(a,b)`, `max(a,b)`, `clamp(n, lo, hi)`, `lerp(a, b, t)`, `sign(n)`, `floor(n)`, `ceil(n)`, `round(n)`, `sin(n)`, `cos(n)`, `tan(n)`, `atan2(y, x)`, `exp(n)`, `log(n)` (natural; `log(n, base)` in another base), `random()`, `pi`, `e` |
| Console | `print(args...)`, `println(args...)`, `error(args...)` (to stderr), `isTerminal()` (output is a terminal, so colour codes are safe), `isInteractive()` (input is a terminal, so a prompt reaches someone), `readLine()`, `readLine(prompt)` (on a terminal: shows the prompt, with line editing and history), `readLine(prompt, color)` (the prompt in `"red"`, `"green"`, `"yellow"`, `"blue"`, `"magenta"`, `"cyan"`, `"white"` or `"black"`; put the colour here, not escape codes in the prompt, which would confuse line editing), `loadHistory(path)`, `saveHistory(path)`, `prompt(msg)`, `capture { ... }` (what the block prints, as a String; see [Capturing output](#capturing-output)), `beginCapture()`, `endCapture()` |
| File | `read(path)`, `readLines(path)`, `write(path, content)`, `append(path, content)`, `exists(path)`, `delete(path)`, `deleteTree(path)` (a file, or a directory and everything in it; links are removed, not followed; `false` if nothing was there), `rename(old, new)`, `size(path)`, `isDir(path)`, `isFile(path)`, `mkdir(path)`, `listDir(path)` (sorted), `copy(from, to)`, `modified(path)`, `cwd()`, `chdir(path)`, `tempDir()` — binary-safe; `delete` also removes empty directories. Recursive helpers are in `stdlib/fs` |
| System | `exit(code)`, `run(command)` (shell command → exit status; use `Process` to capture output), `env(name)`, `args()`, `executable()`, `pluginGlobals()`, `platform()`, `hostname()`, `version()` (the Clay version, e.g. `"0.1.0"`), `clock()` (elapsed milliseconds since the program started), `sleep(ms)` (pause for `ms` milliseconds, a Number, fractions rounded; flushes output first), `allocCount()`, `deallocCount()`, `liveObjects()` (allocated − freed), `collect()` (free unreachable reference cycles now; the number of objects freed), `memory()` (process resident memory in bytes) |
| FFI | `load(path)`, `call(funcName, args...)`, `close()` |
| Date | `now()`, `nowMillis()` (integer milliseconds since 1970), `fromTimestamp(ts)`, `year()`, `month()`, `day()`, `hour()`, `minute()`, `second()`, `weekday()`, `timestamp()`, `format(pattern)`, `toString()`, `utc()`, `isUTC()`, `iso8601()` |
| Http | `get(url)`, `post(url, body)`, `serve(port, handler)`, `response(status, body)`, `jsonResponse(status, body)`, `parseForm(str)`, `status()`, `body()`, `method()`, `path()`, `query()`, `params()` |
| Regex | `match(str, pattern)`, `test(str, pattern)`, `replace(str, pattern, sub)`, `find(str, pattern)` |
| Crypto | `sha256(str)`, `sha1(str)`, `md5(str)`, `hmacSha256(key, data)` (hex digests), `randomBytes(n)` (raw bytes, from the OS), `randomHex(n)` (the same as hex), `constantTimeEquals(a, b)` |
| Process | `run(cmd, options)` → `stdout`, `stderr`, `exitCode`, `ok`; `stream(cmd, options) { \|line\| ... }` → exit code. `cmd` is an argv array, or a string with `#{"shell": true}`; options `shell`, `cwd`, `input`, and for `stream` `stderr` (its lines to the block too) |
| Fiber | `new(block)`, `resume()`, `isDone()`, `yield(value)` |
| Db | `open(path)`, `exec(sql)`, `query(sql)`, `close()`, `escape(str)`, `lastInsertId()` — a failure raises `DbError` |
| Range | `each(block)`, `map(block)`, `filter(block)`, `contains(val)`, `toArray()`, `size()`, `step(n)`, `reverse()`, `start()`, `end()`, `toString()` |
| Vec3 | `new(x,y,z)`, `x`, `y`, `z`, `+`, `-`, `*`, `/`, `dot(v)`, `cross(v)`, `length`, `lengthSquared`, `normalize`, `mul(v)`, `reflect(n)`, `nearZero`, `negated`, `==`, `!=`, `toString()` |
| Thread | `spawn(block)`, `await()`, `done()`, `available` |
| Mutex | `new`, `lock(block)` (the block's value, run holding the mutex; reentrant) |
| Atomic | `new(value)`, `get`, `set(v)`, `add(n)`, `compareAndSet(expected, new)`, `update(block)`, `toString` |
| Socket | `connect(host, port)`, `listen(port)`, `udp()`, `resolve(host)`, `select(sockets)`; on a socket: `read(max)`, `readExactly(n)`, `write(data)`, `tryRead()`, `tryWrite(data)`, `accept()`, `sendTo(host, port, data)`, `receiveFrom()`, `joinGroup(addr)`, `setTimeout(ms)`, `close()`, `localPort`, `remoteAddress` — see [Sockets](#sockets) |
| VM | `run(unit)`, `run(unit, args)`, `hasGlobal(name)`, `counts()`, `setLibDir(dir)` (errors show files under `dir` relative to it) — run bytecode from the [Clay compiler in Clay](native-and-plugins.md#a-clay-compiler-in-clay) (native programs only) |
| Graphics | `window(w,h,title)`, `close`, `clear`, `color(r,g,b)`, `setPixel(x,y,r,g,b)`, `drawLine(x1,y1,x2,y2)`, `drawRect(x,y,w,h)`, `fillRect(x,y,w,h)`, `drawCircle(x,y,r)`, `fillCircle(x,y,r)`, `drawText(x,y,text)`, `fontSize(n)`, `loadPPM(path)`, `drawImage(img,x,y)`, `drawImageEx(img,x,y,scale)`, `createSprite(img,x,y,w,h)`, `drawSprite(s,x,y)`, `createBuffer(w,h)`, `bufferPixel(buf,x,y,r,g,b)`, `drawBuffer(buf,x,y)`, `pollEvent`, `waitEvent`, `isKeyDown(key)`, `mouseX`, `mouseY`, `mouseDown`, `ticks`, `delay(ms)`, `fps`, `refresh`, `resize(w,h)`, `fullscreen`, `windowed`, `width`, `height` |

## System

The `System` object provides OS-level operations:

```clay
System platform             // "windows", "macos", or "linux"
System hostname             // this computer's name, e.g. "build-box" (nil if it can't be read)
System env("PATH")            // environment variable (nil if unset)
System args                 // command-line arguments as array
System clock                // milliseconds since the program started (elapsed time, not CPU time)
System exit(0)                // exit process with code

// Memory diagnostics
System allocCount           // total objects allocated
System deallocCount         // total objects freed
System liveObjects          // allocated and not yet freed
System collect              // free unreachable reference cycles now; the number freed
```

Clay frees an object when the last reference to it goes (reference counting).
Objects that refer to each other, such as a node and the children that point
back at it with `parent`, or a block in an object's slot that uses the object,
are freed by a cycle collector once nothing outside refers to them. It runs by
itself as candidates build up, at the start of a method or block call;
`System collect` runs it now, which is mostly useful before reading
`System liveObjects`. Setting `CLAY_GC_STRESS=1` in the environment makes it
run at every call, to flush out bugs in native code that holds objects without
counting them (slow).

## Capturing output

`Console capture` runs a block and returns what it printed instead of printing it: every
`print` and `println`, and `Console print`, go into the String (`Console error` still goes to
stderr). Captures nest, and an error inside one ends it and goes on as usual.

```clay
report = Console capture {
    "total: 6" println
    Console print("done")
}
report             // "total: 6\ndone"
```

`Console beginCapture` and `Console endCapture` do the same for code that isn't one block:
`endCapture` returns what was printed since the matching `beginCapture` (the knit brick uses
them around each code chunk of a report).

## Running programs

`Process run` runs a program, waits for it, and returns its output and exit code:

```clay norun
r = Process run(["git", "log", "--oneline", "-5"])
r ok          // true if it exited with 0
r exitCode    // 0
r stdout      // the program's output, as one string
r stderr      // its error output
```

Pass the command as an **array**: the first element is the program (found on
`PATH`) and each other element is one argument, passed exactly as written. No
shell is involved, so spaces, quotes, `$` and `*` in arguments need no escaping
and can't be misread as shell syntax — the safe way to pass user input or file
names.

To use shell features such as pipes, redirection or wildcards, pass a string
and ask for the shell (`/bin/sh -c`, or `cmd.exe /c` on Windows):

```clay
r = Process run("echo hello | tr a-z A-Z", #{"shell": true})
r stdout trim    // "HELLO" (on Unix)
```

Options, all optional: `shell` (run a string command through the shell), `cwd`
(the directory to run in) and `input` (a string written to the program's
stdin; otherwise the program shares Clay's stdin).

```clay norun
Process run(["sort"], #{"input": "pear\napple\n"}) stdout   // "apple\npear\n"
Process run(["make"], #{"cwd": "build"})
```

`Process stream` is for long-running programs: it calls the block with each
line of output as it arrives (without the line ending), leaves error output on
the terminal, and returns the exit code. `break` in the block stops the
program early (and `stream` returns `nil`); an error raised in the block stops
it and propagates.

```clay norun
Process stream(["ping", "-c", "3", "example.com"]) { |line| ("> " + line) println }
```

With `#{"stderr": true}`, the block gets the program's error output too, each
line in order with the rest (`run` already captures it):

```clay norun
log = []
code = Process stream(["make"], #{"stderr": true}) { |line| log push(line) }
```

A program that can't be started (not found, not executable, or a bad `cwd`)
raises `RuntimeError`. A program killed by a signal reports an exit code of
128 + the signal number, as shells do.

## File operations

```clay
// Write / append / read
File write("notes.txt", "hello")
File append("notes.txt", "\nworld")
File read("notes.txt") println                // hello (newline) world
(File readLines("notes.txt") size) println    // 2

// Query
File exists("notes.txt")             // true
File size("notes.txt")               // 11 (bytes)
File isFile("notes.txt")             // true

// Directories, rename, delete
(File isDir("output")) ifFalse { File mkdir("output") }
File rename("notes.txt", "output/notes.txt")
File listDir("output") println       // [notes.txt] (always sorted)
File copy("output/notes.txt", "output/backup.txt")
File delete("output/notes.txt")
File delete("output/backup.txt")
File delete("output")                // a directory, once it is empty

// Times, working directory, scratch space
File write("stamp.txt", "x")
File modified("stamp.txt")           // seconds since 1970 (Date fromTimestamp(...))
File delete("stamp.txt")
File cwd                             // the current directory
tmp = File tempDir                   // a new empty directory under the system temp dir
File delete(tmp)
```

Files are read and written as raw bytes, so binary data (images, archives)
round-trips exactly, and text is written with the line endings it contains.
For recursive work — walking a tree, globbing, copying or removing whole
directories — use [`stdlib/fs`](bricks.md#bundled-bricks):

```clay norun
import("stdlib/fs")
Fs glob("src/**/*.clay") each { |path| path println }
Fs removeTree("build")
```

## Date and time

```clay
d = Date now
d toString println               // "2026-02-23 14:30:45"
d year                             // 2026
d month                            // 2 (1-12)
d day                              // 23 (1-31)
d hour                             // 14 (0-23)
d minute                           // 30 (0-59)
d second                           // 45 (0-59)
d weekday                          // 1 (0=Sun..6=Sat)
d timestamp                        // Unix epoch seconds
Date nowMillis                     // the time now in integer milliseconds since 1970

// Create from timestamp
d2 = Date fromTimestamp(1700000000)

// strftime-style formatting
d format("%A, %B %d, %Y") println  // "Sunday, February 23, 2026"
d format("%H:%M") println          // "14:30"

// UTC: dates read in the local time zone unless you ask otherwise
u = Date fromTimestamp(1700000000) utc
u toString println                 // "2023-11-14 22:13:20", whatever the time zone
u hour                             // 22 (u year, u format(...) and the rest read as UTC too)
u isUTC                            // true
d iso8601 println                  // "2026-02-23T14:30:45Z": always UTC, with a Z, for any Date
```

`utc` returns a new Date for the same moment; the Date you call it on is unchanged, and
`timestamp` is the same either way. In a UTC date `format("%z")` gives `+0000` and `%Z` gives
`UTC` on every platform.

`Date nowMillis` is the wall clock to the millisecond, as an integer: a Unix time in milliseconds
is far beyond what Clay's 32-bit floats can hold exactly, so keep such times as integers
(`ms / 1000` is whole seconds). For measuring how long something takes, `System clock`
(milliseconds since the program started) is the better tool: it never jumps when the system
clock is adjusted.

## HTTP client

```clay norun
// GET request
resp = Http get("http://example.com")
resp status println              // 200
resp body println                // HTML content

// HTTPS (Windows always, Unix/macOS with OpenSSL)
resp = Http get("https://example.com")

// POST request
resp = Http post("http://api.example.com/data", "hello")
resp status println
resp body println
```

> **Note:** Release downloads support HTTPS on every platform. On Windows, Http uses WinHTTP. On Unix/macOS, a build from source needs OpenSSL for HTTPS (`brew install openssl` on macOS, usually already installed on Linux), and `cmake` detects it automatically. Without OpenSSL, only HTTP is supported. Certificates are checked against the system's trusted roots (`SSL_CERT_FILE` / `SSL_CERT_DIR` override them).

## HTTP server

```clay norun
// Simple server — handle all requests with a single block
Http serve(8080, { |req|
    method = req method   // "GET", "POST", etc.
    path = req path       // "/api/data"
    query = req query     // "name=clay" (after ?)
    body = req body       // POST body

    Http response(200, "Hello World")
})

// JSON response
Http serve(8080, { |req|
    Http jsonResponse(200, "{\"status\": \"ok\"}")
})
```

For routing, use the `web/http-server` brick (it matches routes with `web/router`):

```clay norun
import("web/http-server")

server = HttpServer new(8080)
server get("/", { |req| server html(200, "<h1>Hello!</h1>") })
server get("/api/time", { |req| server json(200, Date now toString) })
server post("/api/echo", { |req| server text(200, req body) })

// URL params with :param patterns
server get("/users/:id", { |req|
    id = req params get("id")
    server json(200, "{\"user\": " + id + "}")
})

// Redirect helper
server post("/login", { |req| server redirect("/dashboard") })
server start
```

## Regular expressions

```clay
// Match first occurrence
Regex match("hello world", "\\w+")           // "hello"

// Test if pattern matches
Regex test("abc123", "\\d+")                 // true

// Replace all matches
Regex replace("a1b2c3", "\\d", "X")          // "aXbXcX"

// Find all matches
Regex find("a1 b2 c3", "\\d+")              // ["1", "2", "3"]

// String convenience methods
"hello world" match("\\w+")                  // "hello"
"abc123" test("[0-9]+")                      // true
```

Supports ERE (Extended Regular Expressions): `.`, `^`, `$`, `*`, `+`, `?`, `[...]`, `[^...]`, `\d`, `\w`, `\s`, `(...)`, `|`, `\\`.

## Hashing and secure random

```clay
Crypto sha256("hello")       // "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824"
Crypto hmacSha256("secret", "message")   // hex HMAC-SHA256, e.g. to sign a cookie
Crypto randomBytes(8)        // 8 raw bytes as a binary string, e.g. for a packet
(Crypto randomBytes(8)) bytes   // the same as an Array of integers 0-255
Crypto randomHex(16)         // 32 hex characters: a session token, salt or nonce

// Compare a received signature without leaking timing information
sig = Crypto hmacSha256("secret", "message")
Crypto constantTimeEquals(sig, Crypto hmacSha256("secret", "message"))   // true
```

Digests are lowercase hex strings. `randomBytes` and `randomHex` (1-65536 bytes) read the operating system's secure random
number generator (`/dev/urandom`, or `BCryptGenRandom` on Windows) and raise `RuntimeError` if it
is unavailable rather than falling back to a weaker source. Before Clay 0.3.5, `randomBytes`
returned hex (now `randomHex`) and raw bytes came from `randomByteString`, which remains for now as
a deprecated name for `randomBytes`. `sha1` and `md5` are for checksums and
older protocols; use `sha256` for anything security-related. Base64 lives in the standard library
(`import("stdlib/base64")`).

## Fibers (coroutines)

```clay
// Create a fiber from a block
f = Fiber new {
    Fiber yield(1)
    Fiber yield(2)
    3
}

f resume     // 1
f resume     // 2
f resume     // 3 (final value)
f isDone     // true

// Generator pattern — yield from inside loops
counter = Fiber new {
    i = 0
    { i < 5 } whileTrue {
        Fiber yield(i)
        i += 1
    }
}
counter resume   // 0
counter resume   // 1
counter resume   // 2

// Yield from array iteration
items = Fiber new {
    [10, 20, 30] each { |x| Fiber yield(x) }
}
items resume     // 10
items resume     // 20

// Two independent fibers
a = Fiber new { Fiber yield(10); 20 }
b = Fiber new { Fiber yield(30); 40 }
a resume     // 10
b resume     // 30
a resume     // 20
b resume     // 40

// An error nothing in the fiber catches ends it and comes out of resume
bad = Fiber new { raise("boom") }
msg = try { bad resume
            "no error" } catch { |e| e message }
msg println      // boom
bad isDone       // true
```

A fiber that is running can't be resumed again until it yields: resuming it
from its own code, or from a fiber it resumed, raises `RuntimeError`. A fiber
belongs to the thread that made it: threads can each make and run their own
fibers, but resuming one from another thread raises `RuntimeError` (pass the
values it yields instead).

## Vec3

A built-in 3D vector type optimized for math-heavy code (ray tracing, physics, etc.).

```clay
// Create vectors
v = Vec3 new(1.0, 2.0, 3.0)
v x   // 1.0
v y   // 2.0
v z   // 3.0

// Arithmetic (scalar and vector)
a = Vec3 new(1, 2, 3)
b = Vec3 new(4, 5, 6)
a + b              // Vec3(5, 7, 9)
a - b              // Vec3(-3, -3, -3)
a * 2.0            // Vec3(2, 4, 6)
a / 2.0            // Vec3(0.5, 1, 1.5)
a mul(b)           // Vec3(4, 10, 18)  — component-wise

// Geometry
a dot(b)           // 32.0
a cross(b)         // Vec3(-3, 6, -3)
a length           // 3.7416...
a lengthSquared    // 14
a normalize        // unit vector
a negated          // Vec3(-1, -2, -3)
a nearZero         // false

// Reflection (for ray tracing)
incoming = Vec3 new(1, -1, 0) normalize
normal = Vec3 new(0, 1, 0)
incoming reflect(normal)   // reflected direction
```

## Sockets

`Socket` is TCP and UDP networking, enough to write clients, servers and protocols in Clay
(HTTP has its own, easier [client](#http-client) and [server](#http-server)). Data is a
String; strings are byte strings, so they can hold any byte, NULs included.

```clay norun
// a TCP client
s = Socket connect("example.com", 80)
s write("GET / HTTP/1.0\r\nHost: example.com\r\n\r\n")
reply = ""
{ chunk = s read(4096)
  chunk != nil } whileTrue { reply = reply + chunk }       // read gives nil when the peer closes
s close
reply println

// a TCP server (one connection at a time)
srv = Socket listen(8080)                // loopback only; Socket listen(8080, "0.0.0.0") for everyone
{ true } whileTrue {
    conn = srv accept
    request = conn read(4096)
    conn write("echo: " + request)
    conn close
}
```

- `Socket connect(host, port, timeoutMs)` — the timeout is optional. `Socket listen(port, host, backlog)`
  binds `host`; port 0 picks a free one, which `localPort` tells you.
- **Who can connect to a server.** `host` defaults to `"127.0.0.1"` (loopback): only programs on the
  same computer can connect, so a server you start while developing can't be reached from the
  network by accident. To accept connections from other machines, say so: `Socket listen(8080,
  "0.0.0.0")` (every IPv4 interface) or `Socket listen(8080, "::")` (every IPv6 interface, and IPv4
  too). Those addresses are not safer, they are the explicit choice to be reachable; make sure that
  is what you want, and that a firewall and your own checks stand in front of it.
  `Socket udp(port)` makes a UDP socket, bound if you give a port. `Socket resolve("host")` is an
  Array of its addresses.
- **Multicast (UDP).** To receive a group's datagrams, bind a UDP socket to the wildcard address with
  `reuse` on, then join: `rx = Socket udp(5000, "0.0.0.0", true)` and `rx joinGroup("239.255.0.1")`
  (`Socket udp(5000, "::", true)` and an `ff..` group for IPv6). `reuse` lets several programs on
  one computer listen on the same port; it is off by default so nobody else can share your port by
  accident. Binding to the default `127.0.0.1` receives no multicast. `leaveGroup(addr)` undoes it.
  To send, `sendTo` the group address from any UDP socket; `multicastTTL(n)` sets how many routers
  the datagram may cross (default 1: the local network) and `multicastLoop(false)` stops this
  computer's own listeners from getting what you send. Group addresses must be numeric, and
  they use the system's default network interface.
- `read(max)` waits for data, then returns up to `max` bytes (at least one; default 4096), or `nil` once
  the peer has closed. `readExactly(n)` returns exactly `n` or raises. `write(data)` sends all of it and
  returns the byte count; it waits only if the peer isn't reading and the operating system's send
  buffer is full. `shutdownWrite` closes only your sending side; `close` ends the socket (also done
  when an unclosed socket is freed).
- **Without waiting:** `tryRead(max)` returns what is there now: `""` if nothing is, `nil` if the peer
  has closed, otherwise at least one byte. `tryWrite(data)` sends as much of `data` as fits right now
  and returns how many bytes that was, possibly 0 when the buffer is full, so the rest is
  `data slice(n, data length)`. Neither ever waits, whatever `setTimeout` says.
- `accept` waits for a connection; `accept(ms)` returns `nil` if none comes within `ms` (`accept(0)`
  just looks). `Socket select([a, b], ms)` returns the sockets that can be read now (or, for a
  listening socket, have a connection waiting), so one loop can serve several: with `ms` omitted it
  waits, with 0 it just looks. `Socket select(readers, writers, ms)` also says which sockets can be
  written to: it returns `[readable, writable]`, and either list may be `nil`
  (`Socket select(nil, [s], 1000)`). A socket is writable when its send buffer has room, so
  `tryWrite` will take at least one byte; a large `write` can still wait partway through, which is
  what `tryWrite` is for. (`select(readers, nil)` with two arguments is the short form with no
  timeout, not an empty writers list.)
- `setTimeout(ms)` limits how long `read`, `readExactly`, `write` and `receiveFrom` wait (0: forever); it
  returns the socket, so it chains. An expired timeout raises `TimeoutError`, any other failure
  `SocketError` (type `e type`), and a bad argument `ArgumentError` or `TypeError`.
- UDP: `sendTo(host, port, data)` and `receiveFrom(max)`, which gives `[data, host, port]`.
- `localPort`, `localAddress`, `remotePort` and `remoteAddress` describe the two ends; `noDelay(true)`
  turns off Nagle's algorithm.

Calls block the whole program until they finish or time out, fibers and `parallelMap` included;
use timeouts and `select` to keep a loop responsive. There is no TLS (use `Http` for HTTPS).

## Threads

OS-level threads for CPU-bound parallelism. Requires building with `-DCLAY_THREAD_SAFE=ON`.

```clay
// Check if threading is available at runtime
Thread available println   // true (thread-safe build) or false

// Spawn a thread — runs a block on a new OS thread
Thread available ifTrue {
    t = Thread spawn { 2 + 3 }
    t await println        // 5 — blocks until the thread completes
    t done println         // true
}

// parallelMap — parallel map over an array. Auto-detects the CPU count and
// splits the work across threads; falls back to a sequential map when
// threading is unavailable, so this works in every build
results = [1, 2, 3, 4, 5] parallelMap { |x| x * x }
results println            // [1, 4, 9, 16, 25]
```

Each element can be a substantial task — the parallel ray tracer
(`examples/raytrace_parallel.clay`) renders one scanline per element:

```clay norun
image = scanlines parallelMap { |args|
    renderScanline(args)    // runs on a worker thread
}
```

An error a thread's block raises doesn't end the program: `await` raises it
(every time it is called), where a `try` can catch it. `parallelMap` raises the
error of the earliest element whose block raised, the one a sequential `map`
would raise, once all its threads are done. In a `parallelMap` block, `break`
and `return` work as in `map` (`break` makes the call give `nil`); a spawned
thread's block can't leave with them, so `await` raises a `RuntimeError`.

```clay
Thread available ifTrue {
    f = Thread spawn { 10 / 0 }
    (try { f await } catch { |e| e type }) println    // DivisionByZero
}
r = try { [1, 2, 3] parallelMap { |x| (x == 2) ifTrue { raise("bad " + x toString) }; x } } catch { |e| e message }
r println                  // bad 2
```

Threads can share variables, arrays, dicts and objects: a variable the block
assigns that is also assigned outside it (at the top level of the file, or in
an enclosing block) is one variable all the threads share. Each single read or
change is safe (a `push`, `pop`, `set`, `remove`, `setSlot` or store happens
whole, and nothing is freed while another thread uses it), but a sequence of
them is not one step: `total = total + x` reads `total` and then writes it, and
another thread can write in between, so updates get lost. Return results
instead of combining them in a shared variable:

```clay norun
total = 0
[1, 2, 3] parallelMap { |x| total = total + x }   // wrong: every thread writes `total`
total = ([1, 2, 3] parallelMap { |x| x * x }) sum  // right: combine the results
```

Watch for a name that is also assigned at the top level of the file. In a block
written at the top level (not inside a method), `x = ...` writes the file's
top-level `x` if the file assigns `x` at the top level anywhere, before the
block or after it. A variable that looks local to the block is then one
variable all the threads share:

```clay norun
results = [1, 2, 3] parallelMap { |x|
    n = x * 2     // meant as the block's own, but it is the top-level `n` below
    n + 1         // can see another thread's n
}
// ... further down the same file:
n = 0
```

Give the block's variables names the file doesn't use at the top level (or put
the work in a method, whose variables are always its own).

When threads do have to update shared state, use a `Mutex` or an `Atomic`.
`m lock { ... }` runs the block while holding the mutex, so only one thread at
a time is inside any block locked on `m`; it returns the block's value and
unlocks on the way out, also when the block raises, `break`s (which ends the
`lock` call, as for any message's block) or `return`s. A Mutex is reentrant:
the thread holding it can lock it again. An `Atomic` holds one value and
changes it in a single step: `get`, `set(v)`, `add(n)` (`n` defaults to 1;
returns the new value), `compareAndSet(expected, new)` (stores `new` only if
the value is still `expected`: numbers compare by value, other objects by
identity; returns whether it did) and `update { |v| ... }` (stores the block's
result; the block may run again if another thread changed the value first, so
it should only compute). Both work in every build: without thread support
`lock` just runs its block.

```clay
hits = Atomic new(0)
m = Mutex new
seen = []
([1, 2, 3, 4] parallelMap { |x|
    hits add(1)
    m lock { (seen contains(x % 2)) ifFalse { seen push(x % 2) } }   // check, then add
    x
}) size println                   // 4
hits get println                  // 4
seen size println                 // 2
(hits update { |v| v * 10 }) println   // 40
```

Which one to use:

- **An `Atomic`** for one value that changes in one step: a counter (`add`), a
  flag (`set`, `compareAndSet`), a running maximum or a new array swapped in
  (`update`). It is the cheaper of the two.
- **A `Mutex`** when more than one thing has to change together, or a check and
  the action it decides must not be split: look something up and insert it if
  missing, test an array and push to it, keep two counters in step, update a
  Dict entry from its old value. Also when the work has side effects (printing,
  writing a file) that must not happen twice, since `update`'s block can run
  more than once.

```clay
best = Atomic new(0)
counts = Dict clone
m = Mutex new
[3, 9, 4, 9, 1] parallelMap { |x|
    best update { |b| (x > b) ifTrue { x } ifFalse { b } }    // one value: Atomic
    m lock { counts set(x toString, counts get(x toString, 0) + 1) }   // read, then write: Mutex
}
best get println                  // 9
(counts get("9")) println         // 2
```

Keep a lock's block short and don't wait for another thread inside it (an
`await` of a thread that needs the same mutex never returns).

Building with thread support:

```sh
cmake -B build -DCLAY_THREAD_SAFE=ON
cmake --build build --config Release
```

## Graphics

SDL2-based graphics for windows, drawing, sprites, and input. Automatically enabled when SDL2 is found by CMake (install via `vcpkg install sdl2`).

```clay norun
// Open a window
Graphics window(800, 600, "My App")

// Drawing primitives
Graphics clear
Graphics color(255, 0, 0)           // set draw color (RGB)
Graphics drawLine(0, 0, 100, 100)
Graphics drawRect(50, 50, 200, 150)
Graphics fillRect(50, 50, 200, 150)
Graphics drawCircle(400, 300, 50)
Graphics fillCircle(400, 300, 50)
Graphics setPixel(10, 20, 255, 128, 0)   // x, y, r, g, b
Graphics refresh                          // present to screen

// Text
Graphics fontSize(24)
Graphics drawText(10, 10, "Hello!")

// Images (PPM format)
img = Graphics loadPPM("image.ppm")
Graphics drawImage(img, 0, 0)
Graphics drawImageEx(img, 0, 0, 2.0)   // with scale

// Sprites (sub-image regions from a source image)
sprite = Graphics createSprite(img, 0, 0, 32, 32)   // x, y, w, h
Graphics drawSprite(sprite, 100, 100)
Graphics drawSpriteEx(sprite, 100, 100, 2.0, 0, false, false)  // scale, angle, flipX, flipY

// Offscreen buffers
buf = Graphics createBuffer(320, 240)
Graphics bufferPixel(buf, 10, 10, 255, 0, 0)
Graphics drawBuffer(buf, 0, 0)

// Event handling
evt = Graphics pollEvent       // non-blocking, returns Dict or nil
evt = Graphics waitEvent       // blocking
(evt != nil) ifTrue {
    evt get("type")            // "quit", "keydown", "keyup", "mousedown", "mousemove", etc.
    evt get("key")             // key name (for key events)
    evt get("x")               // mouse x (for mouse events)
}

// Input queries
Graphics isKeyDown("Space")   // true/false
Graphics mouseX               // current mouse x
Graphics mouseY               // current mouse y
Graphics mouseDown             // true if any mouse button pressed

// Timing
Graphics ticks                 // milliseconds since SDL init
Graphics delay(16)             // sleep ~16ms (for frame limiting)
Graphics fps                   // frames per second

// Window management
Graphics width                 // window width
Graphics height                // window height
Graphics resize(1024, 768)
Graphics fullscreen
Graphics windowed
Graphics close
```

## Database (SQLite)

```clay
// Open (or create) a database file: Db open("app.db").
// ":memory:" is a database that lasts until the program ends
db = Db open(":memory:")

// Create a table
db exec("CREATE TABLE IF NOT EXISTS users (id INTEGER PRIMARY KEY, name TEXT, email TEXT)")

// Insert data
db exec("INSERT INTO users (name, email) VALUES ('Alice', 'alice@example.com')")
db exec("INSERT INTO users (name, email) VALUES ('Bob', 'bob@example.com')")

// Query — returns an Array of Dicts
rows = db query("SELECT id, name, email FROM users")
rows each { |row|
    (row get("name") + ": " + row get("email")) println
}
// Alice: alice@example.com
// Bob: bob@example.com

// Last insert ID
db exec("INSERT INTO users (name, email) VALUES ('Carol', 'carol@example.com')")
db lastInsertId   // 3

// Escape strings for safe SQL (doubles single quotes)
db escape("O'Brien")   // "O''Brien"

// Float columns are returned as Clay floats
db exec("CREATE TABLE prices (id INTEGER PRIMARY KEY, amount REAL)")
db exec("INSERT INTO prices (amount) VALUES (9.99)")
db query("SELECT amount FROM prices") at(0) get("amount")   // 9.99

// Close when done
db close
```

A failure raises `DbError` (`e type`), with SQLite's reason in the message: a bad statement, a
missing table, a broken constraint, a database that can't be opened, or one used after `close`.
`exec` returns the database, so calls chain; an empty result from `query` is `[]`.

```clay
db = Db open(":memory:")
r = try { db query("SELECT * FROM missing") } catch { |e| e type + ": " + e message }
r println   // DbError: Db query: no such table: missing
```

---

[← Guide index](README.md)
