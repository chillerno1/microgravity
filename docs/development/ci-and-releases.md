# CI and Releases

## Continuous Integration

`.github/workflows/ci.yml` verifies every push and pull request:

- **Format**: `make format-check`
- **Lint**: `make lint` (`clang-tidy`)
- **Scripts**: `shellcheck install.sh launcher.sh tests/*.sh` and `ruby -wc tests/*.rb`
- **Linux (`x86_64` and `aarch64`)**: builds in `debian:12` with `make WERROR=1`, runs `make test`, checks glibc/libstdc++ ABI baselines, and packages release tarballs.
- **macOS (`arm64` and `x86_64`)**: builds with `make WERROR=1`, runs `make test`, and packages release tarballs.
- **Footprint**: runs `make footprint` and enforces the binary size (1 MiB) and peak RSS (16 MiB) budgets defined in `tests/footprint.sh`.

## Releases

`.github/workflows/release.yml` is triggered manually via `workflow_dispatch`
with a semantic version tag (`vX.Y.Z`). It runs CI on the target commit and
uploads platform archives, `install.sh`, `launcher.sh`, and `.sha256` checksums
to the GitHub release.
