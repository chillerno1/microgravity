# Contributing to MicroGravity

## Building and verifying changes

Requirements: a C++23 compiler (`g++` on Linux, `clang++` on macOS), `make`, and Ruby (for the mock ACP test fixture).

```sh
make WERROR=1        # build build/microgravity with all warnings as errors
make test            # run the full black-box & PTY test suite
make footprint       # verify binary size and peak RSS budgets
make format-check    # check clang-format formatting
```

## Coding conventions

- Keep the repository flat: each `.h`/`.cpp` pair at the root is one module.
- Return `std::expected<T, std::string>` for fallible operations with readable messages.
- Keep `GravityApi` output-only toward front ends through `GravityEventEmitter` and `PermissionHandler`.
- Do not add external runtime library dependencies beyond standard C++/POSIX and the vendored submodules (`vendor/termbox2`, `vendor/md4c`).
