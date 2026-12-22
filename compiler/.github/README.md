# Archived AIR workflows

The files under `workflows/` came from the standalone AIR repository and are
**not active** in the Aiwnios monorepo. GitHub executes workflows only from the
repository root `.github/workflows/`, so nothing here ever runs.

They are kept as upstream reference for the standalone AIR project:

- `workflows/aircc.yml` builds and tests AIRcc as if `compiler/` were the
  repository root.
- `workflows/jvm.yml` is the old AIR JVM CI. Its `aiwnios-desktop` job still
  assumes the pre-monorepo layout (a separate Aiwnios checkout with a
  `vendor/air` submodule), so it cannot work in this tree even if moved to the
  root as-is.

Do not wire these files expecting them to run. The active CI lives in
[`../../.github/workflows`](../../.github/workflows). If the compiler tree is
promoted to its own repository, update the path filters and the `vendor/air`
assumptions first.
