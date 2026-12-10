# Maintaining the roadmap

Rules for keeping the [fnTech3 development roadmap](../ROADMAP.md) clean,
accurate and synchronized with the source tree.

## Layout

- [`ROADMAP.md`](../ROADMAP.md) is the brief index: the progress overview, the
  category table, the delivery stages and, per category, a short status
  paragraph, one line per open task and the closed task IDs. Keep it brief; do
  not put task checkboxes, detailed design rationale or dated measurements
  there beyond its overview figures.
- Each category document in `docs/fntech3/roadmap/` holds that category's
  completion checkpoints table, its task checkboxes (`- [ ] **ID — ...**`) with
  acceptance conditions, and dated progress/evidence summaries. Record work
  there.
- When a task opens, closes, is added or is renamed, update its category
  document and its index section together, along with the index's counts.
  [`tests/roadmap_index_contract_tests.py`](../../../tests/roadmap_index_contract_tests.py)
  fails when the index and category documents disagree, when a checkbox appears
  in the index, when dashboard counts drift, or when any local roadmap link or
  heading anchor is broken.
- Put deep investigations, probe manifests and before/after measurements in
  dated records under `docs/fntech3/` (with their `.json` companions beside
  them, per [AGENTS.md](../../../AGENTS.md)), and link to them from the owning
  task rather than pasting raw logs into roadmap files.

## Scope and authority

- The roadmap coordinates planned engine-wide engineering work (performance,
  architecture, renderer/audio modernization, developer tooling).
- Runtime compatibility gates, evidence levels and release sign-off for all
  sixteen game profiles remain owned by
  [COMPATIBILITY.md](../COMPATIBILITY.md). Closing a roadmap task does not
  close a profile compatibility gate unless that gate's own evidence
  requirements are met and recorded in the ledger.
- Path-tracing Q2RTX feature parity remains tracked in
  [RTX_Q2RTX_PARITY.md](../RTX_Q2RTX_PARITY.md).
- Historical FnQL roadmaps under [`docs/fnql/`](../../fnql/README.md) are kept
  as reference lineage; they do not set fnTech3 priorities.

## Task IDs, priorities and states

- Keep task IDs stable (`<PREFIX>-<NN>`, e.g. `LOAD-01`). Never reuse a retired
  ID for a different task. Split an item into a new ID if implementation is
  complete while broader qualification remains open.
- Priority levels:
  - **P0** establishes safety, truthful scope or baseline measurements needed
    by later work.
  - **P1** closes high-impact functional, performance or qualification gaps.
  - **P2** adds broader functionality, format support and measured quality or
    performance improvements.
  - **P3** is optional or deferred exploration, not a release promise.
- Work kinds:
  - **implementation** means code is missing;
  - **integration** means relevant code exists but is not wired into the
    production path;
  - **qualification** means a scoped implementation exists and needs stated
    runtime/cross-profile evidence;
  - **decision** means scope or compatibility policy must be settled before
    implementation.
- Task states in checkpoint tables: **closed** (selected acceptance scope met
  with recorded evidence), **partial** (landed progress or scoped evidence,
  acceptance gate still open), **not started**, **decision pending**, or
  **paused**.

## Completion estimates

Category percentages in the index table are engineering judgments of progress
toward each category's stated scope (including implementation, integration and
qualification), accurate to roughly ±10 points. They are **not measured
fractions of effort or release-readiness certifications**.

- Do not average category percentages into a single project-wide percentage.
- The task closure column (`closed / total`) is exact and enforced by
  `tests/roadmap_index_contract_tests.py`; the estimate column is deliberately
  approximate.
- Update a task's checkpoint row, its checkbox, its index line, the dashboard
  counts and any linked dated record in the same change. Do not close a task
  without recording its commit, tested build/profile scope, evidence and any
  remaining limitations.

## Adding a new category

When a new engineering area needs multi-task tracking:

1. Create `docs/fntech3/roadmap/<category>.md` with a `## <PREFIX> completion
   checkpoints` table and a `## <PREFIX> task evidence and acceptance` section
   using `- [ ] **<PREFIX>-NN — <priority>, <kind>: <title>.**` items.
2. Add a single matching H2 section, dashboard row and overview count update in
   [`ROADMAP.md`](../ROADMAP.md).
3. Record its baseline boundaries and dependencies in
   [`baseline.md`](baseline.md).
4. Run `python -m pytest tests/roadmap_index_contract_tests.py tests/generate_docs_tests.py`.
