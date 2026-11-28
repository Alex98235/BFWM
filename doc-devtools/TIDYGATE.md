# tidygate

BFWM uses [tidygate](https://github.com/Alex98235/tidygate): a clang-tidy and
clang-format pre-commit gate that only reports findings on the lines a commit
actually changed. It runs as a CLI and as a stdio MCP server registered in
`opencode.json`.

Upstream is the source of truth for behaviour, commands and configuration
keys. This page covers only what BFWM sets.

## Install

```sh
uv tool install git+https://github.com/Alex98235/tidygate
```

Then install the pre-commit hook once per clone:

```sh
tidygate install-hook
```

Git hooks are not cloned, so a fresh clone starts without one. A linked
worktree shares the main checkout's hooks and needs nothing extra.

The hook is fail-only: it never writes source during a commit. Fix, then
re-stage and commit again:

```sh
tidygate fix            # apply clang-tidy fixes
tidygate format --write # apply clang-format (format alone is a dry run)
git add -p
```

## BFWM configuration

`tidygate.toml` at the repository root:

| Key | Value | Why |
| --- | --- | --- |
| `source_roots` | `src`, `test/tests` | What BFWM builds and tests. `test/cbelt` is a submodule and is not scanned. |
| `never_fix` | `test/tests` | clang-tidy's fixes rewrite tokens inside CBelt's function-like macros and break the build. Test findings are fixed by hand or NOLINTed. |
| `compile_db` | `build/compile_commands.json` | Produced by the cmake build. |

Checks and formatting come from the repository's `.clang-tidy` and
`.clang-format`. tidygate adds no rules of its own.

## Requirements

- [uv](https://docs.astral.sh/uv/) to install the tool.
- clang-tidy, run-clang-tidy, clang-apply-replacements and clang-format on
  `PATH` (they ship with the MSYS2 UCRT64 clang; see [README.md](README.md)).
- A configured `build/` with `compile_commands.json`. tidygate never builds the
  project.

## MCP server

`opencode.json` registers the server; it exposes `analyze_targets`,
`apply_fixes_tool`, `format_sources`, `affected_files` and `status_tool`.
Restart opencode after changing the config, since it is loaded once at startup.

## Session safety

Each `analyze` records its scope, file list and the current `HEAD` under
`build/.tidygate/sessions/`. `fix` refuses a session produced at a different
`HEAD`, a whole-tree session without `--all`, or a staged-scope fix that would
modify a file that is no longer staged. Before writing it prints the exact files
it will modify.

The hook coexists with graphify's `post-commit` / `post-checkout` hooks.
