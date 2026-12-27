# How AI was used

Short version: **an AI assistant (Anthropic's Claude, working as a coding agent
in Claude Code) wrote this repository**: the C++ engine, the tests, the
scripts, the CI configuration and the documentation, from a written project
brief. I wrote the brief: what to build, which experiments to run, and the
rules (C++20 with few dependencies, every number must come from a program
anyone can rerun, results must be checked against DuckDB, small commits, no
generated data in git). Within that brief the agent made the design decisions
and ran the builds, tests and measurements on my laptop.

What this means for a reader:

- **Correctness is not taken on trust.** Results are checked against DuckDB
  and its published TPC-H answers, against a separate reference
  implementation in the tests, and against a second (row-at-a-time) engine,
  on random queries, under AddressSanitizer, UndefinedBehaviorSanitizer and
  ThreadSanitizer, in CI. See "How do we know the results are correct?" in
  [DESIGN.md](DESIGN.md).
- **Numbers are not typed in.** Every figure in the README and in
  [RESULTS.md](../results/ryzen5-3450u/RESULTS.md) is produced by
  `scripts/run_experiments.py` and `scripts/report.py` from raw measurements
  that are in the repository, and `scripts/reproduce.sh` regenerates them.
- **Authorship.** Treat the code as AI-written. If I rewrite parts of it by
  hand, this note will say which ones.

The git history is the agent's work, committed in small steps as it went.
