# Changelog

## Unreleased

- Debugger: a `cwd` setting in `launch.json` chooses the program's working directory (default: the
  workspace folder; `"${fileDirname}"` runs a program from its own folder). In a multi-root
  workspace the default is now the folder the launch configuration belongs to, not always the
  first one, and with no folder open it is the program's own directory.

## 0.3.0

- Debugger: watch and hover now find locals, `self` slots (including inherited ones) and globals;
  the Variables view has **Locals**, **Self** and **Globals** scopes, and selecting an outer stack
  frame shows that frame's variables.
- Syntax highlighting: `\${` is highlighted as an escape (a literal `${`), not the start of an
  interpolation. Strings inside `${ ... }` highlight correctly.
- Marketplace packaging: the extension compiles on publish (`vscode:prepublish`).

## 0.2.0

- Syntax highlighting, snippets and language configuration for Clay.
- Debug adapter client for `clay --dap`.
