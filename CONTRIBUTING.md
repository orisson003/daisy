# Contributing to DAISY

Thanks for helping. This page covers what DAISY will and won't do, where to start reading, how to check a change,
and the house style. Building from source and the layout of the tree are in the [README](README.md#building-daisy-from-source).

## The one rule

DAISY rewrites a program's machine code ahead of time into a native Mac program. The output never emulates,
interprets or translates code while it runs. A program that makes machine code at run time (a JIT, a script engine)
is handled as described in [docs/CODEGEN.md](docs/CODEGEN.md). A change that adds an interpreter or a run-time
translator to the output won't be merged, however well it works.

When DAISY can't convert something, it stops and says why, by name. It never produces an app that fails silently.

## Where to start reading

Each route has a design note in `docs/`:

| note | covers |
|---|---|
| [ARM64.md](docs/ARM64.md) | how x86 code becomes arm64 code (`pe2mac/lift_a64.py`) and how it is checked |
| [MAC64.md](docs/MAC64.md) | 64-bit Intel Mac programs onto Apple silicon |
| [LINUX.md](docs/LINUX.md) | Linux programs and packages (`tools/elf2mac.py`, `linux/`) |
| [MANAGED.md](docs/MANAGED.md), [WPF.md](docs/WPF.md) | .NET programs, compiled ahead of time (`net/`, `tools/daisynet.py`) |
| [UNITY.md](docs/UNITY.md) | Unity games (IL2CPP and Mono) |
| [JAVA.md](docs/JAVA.md) | Java programs (`tools/java2mac.py`) |
| [CODEGEN.md](docs/CODEGEN.md) | programs that make code at run time |
| [SECURITY.md](docs/SECURITY.md) | how DAISY checks inputs for malware |

## Checking a change

- **The tool's own selftest.** Most tools carry one: `python3 tools/<tool>.py --selftest` (for example `elf2mac.py`,
  `intake.py`, `daisynet.py`, `java2mac.py`, `codegen.py`). Run it for every tool you touch. It must end with 0 failed.
- **The test programs.** `tests/<area>/` holds small programs with the output they must print, and the script that
  builds and runs them. Add one for the behaviour you change, including a negative control: a case that must fail,
  and does.
- **The regression run.** `tests/regress13/run.sh <corpus> <DAISY.app>` converts and runs a whole corpus through the
  app, the way users do. It takes a long time, so it runs on a build Mac and not on every change.
  `tests/regress13/selftest.sh` checks the runner itself in about a minute.
- **Syntax.** Shell scripts must run under macOS's own `/bin/bash` (version 3.2): check them with `/bin/bash -n`.
  Python must parse and pass `ruff check --select F`.

A check that cannot run counts as UNKNOWN, never as a pass.

## Style

- Comments say *why* in one or two plain sentences. Leave out the history of how the code got this way, dates, and
  the names of machines or people.
- Tables generated from headers or SDKs (API prototypes, Steam structures, system call numbers) come from their
  generator in `tools/`. Change the generator and regenerate; never hand-edit the output.
- Python sticks to the standard library and `capstone`, and runs with `-I -B`, the way the app runs it.
- No absolute paths from your own machine. Use `~`, `$HOME` or a path relative to the repository.
- Keep changes small. When you replace something, remove the old path in the same change.

## Commits

One change per commit. The message says what changes for someone using DAISY. A change that should not alter behaviour
(a cleanup or a refactor) says "behaviour unchanged", and its checks must show that.

## License

DAISY is licensed under PolyForm Noncommercial 1.0.0. By contributing, you agree that your contribution is licensed
under the same terms.
