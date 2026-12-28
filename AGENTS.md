# Development instructions

- Keep the latest `main` build of `recast` installed locally as you develop so downstream projects (such as `ascii-chat`) pick up the current binary:
  - Unix: `~/.local/bin/recast` (default `make && make install`, without `sudo`).
  - Windows: `~/bin/recast.exe` (default `make && make install`, which uses `PREFIX=$(HOME)` so binaries install into `~/bin`).
- Run `make && make test` before pushing changes, and reinstall with `make install` whenever `main` changes.
- Keep the version in `CMakeLists.txt`, `pyproject.toml`, and `uv.lock` in sync when bumping versions, and ensure `recast --version` prints `recast <PROJECT_VERSION>`.
