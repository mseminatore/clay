# Bricks — the package manager

Bricks is Clay's built-in package manager. Packages ("bricks") are Git repositories with a `brick.json` manifest. Any Git URL works — no central registry needed.

## Quick start

```sh
clay bricks new my-brick                      # a new brick in a new folder (--native: with C)
clay bricks --help                            # the commands
clay bricks init                              # create brick.json in this folder
clay bricks add github.com/user/some-lib      # add + install a dependency
clay bricks add github.com/user/clay-foo foo2 # ...named (and imported as) "foo2"
clay bricks add github.com/user/some-lib@v1.2 # change the version it's pinned to
clay bricks add ann                           # a brick from the registry, by its name
clay bricks install                           # install all deps from brick.json
clay bricks update                            # update all deps to latest
clay bricks list                              # show project info
clay bricks remove some-lib                   # remove a dependency
clay bricks search neural networks            # find bricks in the registry
clay bricks info ann                          # what the registry says about one
```

## brick.json

```json
{
  "name": "my-project",
  "version": "0.1.0",
  "clay": ">=0.3.3",
  "description": "A Clay project",
  "main": "src/main.clay",
  "deps": {
    "some-lib": "github.com/user/some-lib@v1.0"
  }
}
```

Dependencies are pinned to a Git tag, branch, or commit via `@ref`. URLs are automatically
prefixed with `https://` if no protocol is specified. Bricks come over https only: an
`http://` URL is refused, since code fetched that way can be changed on its way, and git may
only use https (or ssh, if your git config sends a host there) for a brick's submodules too.

To move a dependency to another version, `add` it again with the new `@ref` (as `uv add`,
`cargo add` and `go get` do): `clay bricks add github.com/user/some-lib@v1.2` checks out
`v1.2`, then changes `brick.json` and `brick.lock`. Editing the `@ref` in `brick.json` by
hand works too: `clay bricks install` moves the checkout to it. A pin that can't be checked
out (a tag that doesn't exist, say) is an error, and the dependency stays where it was.

A dependency's own dependencies are installed too, each name once (in `bricks/<name>`). When two
bricks ask for the same name, the one nearer the project wins: a brick's own dependencies are
installed before theirs, so a brick that pins `pdf@v0.1.1` gets that version even if another of
its dependencies asks for `pdf` unpinned. A brick that pinned another version than the one
used is told on stderr, since it gets code it didn't ask for:

```
  warning: plot asks for github.com/user/clay-pdf@v0.2.0 as 'pdf'; using github.com/user/clay-pdf@v0.1.1 (from this project)
```

`"clay"` (optional) says which Clay versions the brick works with, as an npm-style semver range:
`">=0.3.3"`, `"^0.3"`, `">=0.3.3 <0.5"`, `"0.3.x || >=1.0"`, the syntax of
[`Semver satisfies`](#bundled-bricks). `clay bricks add` and `install` refuse a dependency whose
range the running Clay doesn't satisfy, and `install` checks the project's own:

```
  error: ann needs Clay >=0.4.0, but this is Clay 0.3.3
```

`clay bricks new` writes `">=<this version>"`. Raise it when the brick starts using something
newer, such as the `foo(args)` call syntax of 0.3.3. Clay versions before 0.3.3 ignore the field.

A dependency's name — its key in `deps` — is what you import and the directory it installs into
(`bricks/some-lib`). Without a name, `clay bricks add` uses the one the brick's own `brick.json`
gives, so `clay bricks add github.com/user/clay-foo` adds a brick that calls itself `foo` as `foo`,
imported with `import("foo")`, as its README will say. If a dependency or a directory in `bricks/`
already has that name, it keeps the repository's name (`clay-foo`) and says so. A name you give
always wins: `clay bricks add github.com/user/clay-foo foo2`. Adding a repository that is already a
dependency, under any name, is adding that dependency again (or, with another `@ref`, changing its
pin). A monorepo's sub-bricks are named by their path, as before.

`clay bricks add` and `remove` change only the `"deps"` object. Every other field you wrote
(`license`, `keywords`, the `"native"` section with its per-platform lists), the order and the
formatting stay as they are, so a hand-edited `brick.json` is safe to keep editing. Only
`clay bricks init` writes a whole new file.

A brick can also ship C code in a `"native"` section, compiled the first time it's imported: see
[Native bricks](native-and-plugins.md#native-bricks).

## Using bricks

Import a brick by name (no `.clay` extension, no path separator):

```clay norun
import("some-lib")    // resolves to bricks/some-lib/ using brick.json main
import("utils.clay")  // regular file import (unchanged)
```

Brick resolution: reads `bricks/<name>/brick.json` to find the `main` entry point. Falls back to `bricks/<name>/src/main.clay` if no manifest exists.

`bricks/` is searched in the current directory and up to two parents, then beside the importing
file and up to two of its parents. Last come the bricks bundled with Clay (`stdlib` and `web`): in `$CLAY_LIB` if set, else
in the `lib/` directory beside the `clay` executable (or `../lib/clay`, as in a `/usr/local` install),
else in the `lib/` directory of the Clay checkout the executable was built in. A project's own `bricks/` wins,
so `clay bricks add github.com/mseminatore/clay-stdlib@v1.0.0 stdlib` pins one project to a different
standard library without affecting the rest.

## Monorepo bricks

A single Git repository can contain multiple bricks (a "monorepo"). Import sub-bricks using slash-separated paths:

```clay norun
import("stdlib/collections")   // sub-brick inside the stdlib monorepo
import("stdlib/json")          // another sub-brick
```

In `brick.json`, declare a monorepo dependency by appending the sub-brick's path to the repository
URL:

```json
{
  "deps": {
    "stdlib/collections": "github.com/mseminatore/clay-stdlib/collections"
  }
}
```

A dependency's name (the key) is its import path and its directory under `bricks/`. The repository
is cloned once, into the directory named by the part before the first `/` (`bricks/stdlib` here,
whatever the repository itself is called), and every sub-brick from it shares that checkout:
`stdlib/collections` resolves to `bricks/stdlib/collections/brick.json`. Installing fails, rather
than mixing code, if that directory already holds a different repository.

## Finding bricks

[clay-registry](https://github.com/mseminatore/clay-registry) is a list of bricks, kept for
finding them: one small entry per brick with its name, repository, description and tags. It is
not where bricks live. `clay bricks search <words>` prints the listed bricks whose name,
description or tags contain every word (all of them with no words), and `clay bricks info <name>`
prints everything the list says about one, including the `clay bricks add` line to install it.
Descriptions are wrapped to fit 80 columns, and on a terminal names, versions and labels are in
colour (not when the output is piped, nor with `NO_COLOR` set):

```
$ clay bricks search neural
ann  0.6.0  (native: builds C code)
    Neural networks: dense, convolutional and embedding layers, training,
    layer weights and activations, PCA, ONNX and C export, int8 quantization:
    a native brick over libann
    https://github.com/mseminatore/clay-ann

1 brick.  Details: clay bricks info <name>  Install: clay bricks add <name>
```

`clay bricks add <name>` (an argument with no `/`) adds a listed brick by its name: it looks the
name up in the list, prints the repository it found, and adds that as if you had given its URL
(`clay bricks add ann@v0.6.0` pins it; `clay bricks add ann nn` names it `nn`).

Searching only reads the list. Nothing is downloaded, built or run until you `clay bricks add` a
brick yourself, and a listing means the entry was checked, not that the code was reviewed: read a
brick before depending on it, and pin it (`@v1.0.0`; `brick.lock` records the commit). The list
is treated as untrusted data: only `https` repositories on known hosts (GitHub, GitLab, Codeberg,
Bitbucket) are shown, and text is clipped. The list is the registry's generated `index.json` (on its `index` branch). The last list fetched is kept in `~/.clay/registry.json`
and used when the network is unavailable. `CLAY_REGISTRY` names another list: a URL, or a local
file for a mirror or a private registry (the same `{"version": 1, "bricks": [...]}` format).

**A new listing takes a few minutes to show up.** The registry rebuilds the list when a listing
is merged, and GitHub then serves the file from a cache that keeps it for up to five minutes. So
a brick that was just listed (or whose entry just changed) may be missing from `clay bricks search`
for that long: wait a few minutes and search again. The list is also rebuilt every day from each
brick's own `brick.json`, so a new version of a listed brick appears without any change to its
entry.

### Native bricks

A brick with a `"native"` section compiles C code with your C compiler the first time it is
imported, and loads it. `clay bricks add` says so when it adds one, and asks before going ahead
when run from a terminal; `--yes` skips the question (for scripts and CI, which also go ahead
without it when there is no terminal to ask). `clay bricks install`, which installs what the
project's own `brick.json` lists, does not ask.

## Creating a brick

```sh
clay bricks new my-brick              # Clay only
clay bricks new my-brick --native     # with a C plugin
cd my-brick && clay tests/test_my_brick.clay
```

This makes a folder with a `brick.json`, a `src/main.clay` to fill in, a test, a README, a
`.gitignore` and a GitHub Actions workflow; `--native` adds `native/my_brick.c`, a small working plugin (a counter
object with a C struct, a method that raises, and the `<name>_plugin_init` entry point),
and the matching `native` section in `brick.json`. The tests pass as generated, so you
start from something that works. They use `stdlib/test`, which comes with Clay
(`Test describe`, `Test it`, `assertEqual`, `assertRaises(block, "ArgumentError")`, ...;
see its [README](../lib/stdlib/test/README.md)); `Test run` prints a summary and exits with
status 1 when a test fails, which is what the workflow below checks. A name is lowercase letters, digits and `-` and starts
with a letter, as the registry requires; the C identifier is the name with `-` as `_`.

The workflow, `.github/workflows/test.yml`, runs the brick's `tests/test_*.clay` on Linux, macOS
and Windows for every push and pull request, building Clay from source and running `clay bricks install` first, so the brick's own
dependencies are present (set `CLAY_REF` in it to
a release tag once you depend on one). It is only a file: a brick on another Git host can ignore
it, or leave it out with `clay bricks new my-brick --no-ci`. For a native brick it is how you find out
that your C builds with the other platforms' compilers.

A brick can import itself by name from inside its own folder, so its tests and examples
say `import("my-brick")` just as its users will, with nothing installed or symlinked. For
a native brick that builds the plugin on first use. (This works for a brick whose
`brick.json` name is the same as its import path, not for a sub-brick of a monorepo.)

## Publishing a brick

Any Git repository with a `brick.json` is a valid brick. To publish:
1. Add a `brick.json` to your repo (`clay bricks new` makes the whole layout, or
   `clay bricks init` just the manifest)
2. Push to GitHub (or any Git host)
3. Tag releases with semver (`git tag v1.0.0`)
4. Others install with `clay bricks add github.com/you/your-brick@v1.0.0`
5. To let people find it, list it in [clay-registry](https://github.com/mseminatore/clay-registry):
   one JSON file by pull request, as its README describes

### Deprecating a brick

To retire a brick, give its `brick.json` a `"deprecated"` field saying why and what to use
instead:

```json
{
  "name": "stdlib/template",
  "deprecated": "use web/template instead"
}
```

The brick still works, but each program that imports it is told on stderr, once per run, with the
place of the first import:

```
app.clay:2: warning: brick 'stdlib/template' is deprecated: use web/template instead
```

`clay bricks add` and `install` print the same reason when they install it
(`  warning: stdlib/template is deprecated: use web/template instead`). A program compiled with
`--compile` is warned while it is compiled, never when the executable runs. Set
`CLAY_NO_DEPRECATION=1` to turn the import warning off, for example in CI or in tests that compare
output. A brick importing itself (its own tests) is not warned. Control characters in the reason
are dropped.

A registry entry can carry the same field: `clay bricks search` then marks the brick
`(deprecated)` and `clay bricks info` shows the reason.

## Local layout

```
my-project/
  brick.json              # project manifest
  brick.lock              # exact commits installed (commit this)
  src/main.clay            # your code
  bricks/                  # dependencies (gitignore this)
    some-lib/
      brick.json
      src/main.clay
```

The `bricks/` directory should be gitignored — it's recreated by `clay bricks install`.

`brick.lock` records the exact commit of every dependency, the project's own and theirs (an
entry with `"dependency_of"` names the brick that needs it). Commit it: with a matching lock
file, `clay bricks install` checks out those commits, so everyone (and CI) builds against the
same code even when a dependency's branch moves on, or someone moves a tag. A checkout that
isn't at its locked commit is put back there, and a locked commit that can't be checked out
stops the install rather than running something else. `clay bricks update` fetches newer commits
for all of them and rewrites the lock file. (A lock file written by Clay 0.3.7 or earlier lists
only the project's own dependencies; the next install or update adds the rest.)

On a terminal, `update` and `install` show the bricks that moved in colour, with the old and new
commit, and dim the ones that were already there (`NO_COLOR` turns this off).

## Bundled bricks

Two monorepos ship with Clay as git submodules under `lib/` (clone Clay with
`--recurse-submodules`), so they need no `clay bricks install`:

| Brick | Contents | Repo |
|-------|----------|------|
| **stdlib** | The standard library: the sub-bricks below | [github.com/mseminatore/clay-stdlib](https://github.com/mseminatore/clay-stdlib) |
| **web** | `web/http-server`, `web/router`, `web/orm`, `web/template` | [github.com/mseminatore/clay-web](https://github.com/mseminatore/clay-web) |

Import one sub-brick, or a whole monorepo:

```clay norun
import("stdlib/json")
import("stdlib")       // every stdlib sub-brick (but zen and the deprecated template)
import("web/router")
import("web")          // http-server, router, orm and template
```

**stdlib** contains:

| Sub-brick | Description |
|-----------|-------------|
| **args** | `ArgParser` CLI parsing: `flag`, `option`, `parse`, `usage` |
| **base64** | `Base64` encoding/decoding: `encode`, `decode` with standard alphabet and padding |
| **cache** | `Cache` in-memory LRU/TTL key-value store: `get`, `set`, `has`, `remove`, `clear` |
| **cli** | ANSI terminal colors and styles for CLI output |
| **collections** | Set, Stack, Queue data structures |
| **config** | `Config` INI-style parser: `parse`/`parseFile` into Dict of Dicts, `get` with defaults, `merge` |
| **csv** | `Csv` parse/stringify: `parse` (array of arrays), `parseWithHeader` (array of dicts), `stringify` for CSV generation |
| **diff** | `Diff` line diffs: `lines` (Myers, minimal), `unified` (`diff -u` format), `stats` |
| **enum** | `Enum` named constants with integer value mapping |
| **env** | `Env` environment management: `load` `.env` files, `get` with defaults, `require`, `has` |
| **event** | `Emitter` pub/sub pattern: `on`, `off`, `emit`, `once`, `removeAll`, `listenerCount` |
| **format** | `Fmt` string utilities: `padLeft`, `padRight`, `center`, `repeat`, `capitalize`, `titleCase`, `truncate`, `wrap`, `replaceAll` |
| **fs** | `Fs` file system helpers: `walk`, `glob` (`*`, `?`, `[a-z]`, `**`), `mkdirs`, `copyTree`, `move`, `removeTree`, `withTempDir` |
| **functional** | `Fn` utilities: `map`, `filter`, `reduce`, `compose`, `pipe`, `any`, `all`, `find`, `zip`, `flatten`, `sum`, `product` |
| **iter** | `Iter` lazy pipelines: `from`/`range` sources, `map`/`filter`/`take`/`skip` transforms, `toArray`/`reduce`/`first`/`count`/`each` consumers |
| **json** | `Json` RFC 8259 `parse` (raises with line and column on bad input) and `stringify`/`prettyPrint` |
| **log** | `Log` structured logging: `debug`/`info`/`warn`/`error` levels with timestamps, prefixes, and level filtering |
| **markdown** | `Markdown` converter: headings, code blocks, tables, lists, blockquotes to HTML |
| **match** | `Match` pattern matching: chainable `when`/`whenType`/`otherwise` with value and predicate matching |
| **path** | `Path` manipulation: `join`, `dirname`, `basename`, `extension`, `stem` |
| **protocol** | `Protocol` named sets of required methods: `named`, `conforms`, `missing`, `check` (raises a readable error), `adopt` (adds default methods) |
| **queue** | `JobQueue` SQLite-backed persistent job queue with status tracking |
| **semver** | `Semver` versions: `parse`, `compare`, `sort`, `max`, `inc`, `satisfies`/`maxSatisfying` with npm ranges (`^1.2`, `~1.2.3`, `>=1 <2`, `\|\|`) |
| **template** | *Deprecated: use `web/template`.* `Template` `render` with `{{key}}` placeholders, `renderEach` for lists (not loaded by `import("stdlib")`) |
| **test** | Testing framework: `describe`/`it` blocks, colored output, assertions (`assertEqual`, `assertTrue`, `assertFalse`, `assertRaises`) |
| **toml** | `Toml` TOML 1.0: `parse`, `parseFile` (into Dicts/Arrays), `stringify` |
| **url** | `Url` parse/build URLs, `encodeComponent`/`decodeComponent`, `parseQuery` for query strings |
| **uuid** | `Uuid` v4 generation per RFC 4122 |
| **validate** | Schema validation for Dicts with field rules (required, optional, min, max) |
| **zen** | `Zen` the Zen of Clay: importing it prints the sayings; `lines`, `random`, `text` (not loaded by `import("stdlib")`) |

**web** contains:

| Sub-brick | Description |
|-----------|-------------|
| **http-server** | `HttpServer` over `web/router`: `get`/`post`/`put`/`delete`/`route` with `:param` patterns, `text`/`html`/`json`/`redirect` response helpers |
| **orm** | `Model` ActiveRecord-style ORM: `define`/`create`/`find`/`all`/`where`/`count`/`update`/`delete` over SQLite; records with `get`/`set`/`save`/`destroy` |
| **router** | `Router` URL pattern matching: `add`/`match` with `:param` capture, multi-segment patterns |
| **template** | `TemplateEngine` HTML templates (Jinja/Django-style): `{{ }}` output escaped by default, filters, `if`/`for`/`set`, `include`, `extends`/`block`, templates from a directory or memory |

http-server, router and orm were part of stdlib until they moved to clay-web: `import("stdlib/router")` is now
`import("web/router")`.

---

[← Guide index](README.md)
