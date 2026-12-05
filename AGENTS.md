# Repository Guidelines

## Project Structure & Module Organization

This C++20/Qt 6 application has GUI and terminal front ends. Core services and SQLite persistence live in `src/core/`; Todo.txt handling is in `src/todotxt/`; terminal code is in `src/tui/`. QML views are under `qml/`, assets under `data/`, tests in `tests/`, and distribution files in `packaging/` and `debian/`.

## Build, Test, and Development Commands

Build outside the repository. Create a disposable directory under `/tmp`, then remove it after verification:

```bash
build_dir=$(mktemp -d /tmp/go-for-it-build.XXXXXX)
cmake -S . -B "$build_dir" -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build "$build_dir" -j2
ctest --test-dir "$build_dir" --output-on-failure
cmake -E remove_directory "$build_dir"
```

Run `$build_dir/go-for-it-qt` or `$build_dir/go-for-it-tui` before cleanup. Never leave generated artifacts in the repository. Register new C++ and QML files in `CMakeLists.txt`.

## Coding Style & Naming Conventions

Use four-space indentation, same-line braces, `PascalCase` classes, and `camelCase` members. Pair `ClassName.h` with `ClassName.cpp` and use `QStringLiteral` for fixed strings. Name QML components `PascalCase.qml` and IDs in lower camel case. No formatter is configured; preserve nearby style.

## Testing Guidelines

Tests use Qt Test through CTest. Add focused private slots to the appropriate suite (`tests/tst_core.cpp`, `tst_storage`, `tst_timer`, `tst_reports`, `tst_system`, `tst_remote`, `tst_tracker_parsers`, `tst_tracker_sync`, `tst_tracker_writes`, `tst_credentials`, `tst_qml`, `tst_tui`; each file starts with a line saying what it covers), named `testBehaviorOrFeature`. A new suite is one `gofi_add_test(<name>)` line in `CMakeLists.txt`; a class that calls private `IssueTrackerService` members must be added to its friend list. Exercise persistence, rollback, model state, parsing, and signal side effects with deterministic data. Run one slot as `$build_dir/tst_core testBehaviorOrFeature` (or the respective suite binary), then always run the full suite.

## Review & Known-Bug Workflow

Review the repository after every commit or relevant working-tree change; do not limit review to the latest diff. For each reproducible defect, add a regression test first and verify it. Only afterward update `REVIEW.md`. Keep every unresolved issue under `Open`, repeat still-present findings in subsequent reviews, and move verified fixes to `Resolved` (and record them in `FIXES.md`). Record the reviewed commit and test results. During active monitoring, check HEAD, `git status`, file diffs, and `REVIEW.md` contents at least once per minute.

A regression test counts only once it has been seen failing for the right reason. Before committing a fix, revert just the production change (for example in a scratch `git worktree`), confirm the new test fails at the assertion that targets the defect, then restore the fix and confirm it passes. A failure in an older assertion of the same test, a setup failure, or a missing tool does not count. Check that the asserted strings are ones the code really prints (use `tr()`/`QCoreApplication::translate` with the exact source string), and that the scenario cannot pass through another code path, such as an escaped copy of the same text elsewhere in the output, or default tasks in a freshly created list. Note in `REVIEW.md` which tests were verified this way.

Tests must run in the CI image (`debian:trixie-slim`, see `.github/workflows/release.yml`). A test that needs an external program (e.g. `pdftotext`) must locate it with `QStandardPaths::findExecutable` and fail with a message naming the package, and the package must be added to the workflow's `apt-get install` list in the same commit.

A local run is not CI. After every push, wait for the GitHub Actions run (`gh run list`, `gh run watch <id> --exit-status`) and treat a red `main` as an `Open` defect with top priority. Do not push further changes on top of a red `main` except the fix. In commit messages and `REVIEW.md`, say where test totals come from (local or CI run id).

## Configuration & Safety

Manual runs use persistent user settings and SQLite data. Pass `--db /tmp/goforit-test.db` while experimenting to avoid modifying normal data. Keep multi-step SQLite changes transactional, check every database result, and do not trigger notifications or remote updates until local persistence succeeds. Guard audio, D-Bus, process, and desktop integrations in test mode.

## Commit & Pull Request Guidelines

Follow the history's Conventional Commit pattern, such as `feat(tui): add shortcut` or `fix(qml): handle missing property`. Keep each commit scoped to one logical change. Pull requests should explain the user-visible effect, list verification commands, link relevant issues, and include screenshots or recordings for GUI/QML changes. Call out schema, packaging, or dependency changes explicitly.
