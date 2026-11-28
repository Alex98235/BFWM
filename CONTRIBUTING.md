# Contributing

Thanks for helping with BFWM. This is a short orientation; the
[developer toolchain docs](doc-devtools/README.md) have the details.

## Setup

BFWM builds with the MSYS2 **UCRT64** environment and Clang. Install the
toolchain and build:

```sh
cmake --preset ucrt64
cmake --build --preset ucrt64
```

Then run the tests:

```sh
cmake --build build --target test-run
```

See [doc-devtools/README.md](doc-devtools/README.md) for prerequisites, build
options, vendored dependencies, and the full optional-tooling list (tidygate,
graphify, profiling, clangd).

## Before you commit

Install the formatting/lint pre-commit hook once per clone (git does not clone
hooks):

```sh
uv tool install git+https://github.com/Alex98235/tidygate
tidygate install-hook
```

It runs clang-tidy and clang-format over your staged files and blocks the
commit on findings. To fix them:

```sh
tidygate analyze        # see what's wrong (staged files, no writes)
tidygate fix            # apply clang-tidy fixes
tidygate format --write # apply clang-format (format alone is a dry run; --write is required)
git add -p
```

The full story is in [doc-devtools/TIDYGATE.md](doc-devtools/TIDYGATE.md).

## Conventions

- **Commits** follow [Conventional Commits](https://www.conventionalcommits.org/)
  (`feat(scope): …`, `fix: …`, `refactor(bar): …`, `ci: …`, `build: …`).
- **Formatting** is enforced by `.clang-format`; don't hand-format.
- **User-facing docs** live in `website/`; **developer tooling docs** live in
  `doc-devtools/`.
