# Strong-model attempt protocol

The buyer requires at least one strong-model attempt with its output and
score. The aim is an honest record rather than a guaranteed pass.

## Setup

- A fresh copy of the baseline (environment/src) was placed at
  `attempts/deepseek/workspace`, without the reference patch, hidden tests,
  proofs, REVIEW or HANDOFF files.
- The solver was an independent DeepSeek subagent with its own context. Its
  task listed only `instruction.md` and the workspace, and explicitly
  forbade reading reference/, solution/, the hidden tests, proof/ or other
  orders.
- The solver could run the visible selftest and small benchmark runs in a
  Docker container with g++ 12. It was not given the verifier or the hidden
  oracle.
- The solver returned a patch under `attempts/deepseek/`, notes and raw logs.
  Whatever the result, the artifacts are kept.

## Scoring

The returned patch is applied to a fresh baseline checkout and graded with
the same `tests/test.sh` (5M operations, interleaved baseline runs). The raw
verifier logs and rubric are stored under `attempts/deepseek/verifier/` and
the result is reported in REVIEW.md and in the delivery text.

## Disclosure

The attempt was produced by a DeepSeek model in an isolated solver context.
The task package itself was also authored with DeepSeek models, so the
attempt is independent in context and information, but not by a different
model family. Results are reported as measured; no threshold is relaxed for
the attempt. If the solver leaves a defect, the score stays lower.
