# Changelog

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
