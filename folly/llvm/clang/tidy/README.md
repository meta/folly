# Folly's clang-tidy checks

These checks catch misuses of folly APIs that the compiler accepts. At Meta,
Buck builds them into `fbtidy` in `xplat/tools/cAST`. Folly's open-source CMake
build skips this directory.

## Add a check

Buck picks up `.cpp` and `.h` files here and under `test/` automatically.

1. Implement the check here in `<Name>Check.h` and `<Name>Check.cpp`. Use only
   upstream clang-tidy APIs so the check can build outside cAST. Register it in
   `FollyTidyModule.cpp` as `folly-<area>-<rule>`.
2. In `folly-<area>-<rule>.md`, explain what triggers the warning, why it
   matters, how to fix it, and when a fix-it is available. Link to that guide
   from `<Name>Check.md`, where you document matching rules, limitations, and
   options.
3. Name the lit test `test/folly-<area>-<rule>.cpp`. Stub the types it needs so
   it compiles without folly or standard library headers. Use upstream lit
   substitutions such as `%check_clang_tidy`. At Meta, cAST runs them as
   `tests/folly/` in `fbtidy_tests`; see bunny:
   `wiki Clang_tools/oncall/cAST_and_clang-tidy_tests`.
4. For checks that protect `folly/result` code, update the
   [static analysis guide](../../../result/docs/static_analysis.md).
5. Deploy the check and its registration before enabling it in your project's
   `.clang-tidy`.

**Never put a fix-it on a note.** If a warning has no fix-it and exactly one
note offers one, Meta's lint tooling can apply it without review. If the edit
needs human judgment, explain what to check and omit the fix-it.

## TODO — build an open-source plugin

Build a `clang-tidy -load` plugin against an installed Clang with CMake.

Make the lit tests work with upstream `check_clang_tidy.py`. LLVM 21's runner
disables standard C++ headers with `-nostdinc++`. It also appends its own
`-std=` flag, so its first run defaults to C++11 even if the `RUN` line passes
`-std=c++20` to Clang. cAST's runner accepts compiler flags but has no `-std`
option of its own.
