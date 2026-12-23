# Releasing, and submitting to community-extensions

The project's last acceptance criterion is getting into
`duckdb/community-extensions`. That repo builds the extension itself from a
tagged commit and runs **no live tests of ours** — so whatever is broken at
tag time ships. This is the checklist for not finding that out afterwards.

## Definition of done

The eight criteria the project set itself, and where each stands.

| # | Criterion | Status |
|---|---|---|
| 1 | `SELECT count(*) FROM 'gdrive://…parquet'` correct against real Drive, clean install, README only | met — `make smoke_loadable` does exactly this against the shipping artifact |
| 2 | Cold 100 MB Parquet scan within 3× the same file over GCS, number published | met, narrowly — 2.91× default, 1.93× tuned (2026-08-01). Against S3 the same run is 4.05× and would fail, and a DuckLake workload is 4–10×; `docs/benchmark.md` |
| 3 | A native Sheet queryable with no manual export | met, live-tested |
| 4 | Credential, permission and quota errors each distinct and actionable | met, except the rate-limit path (see *What must be true first*) |
| 5 | CI green on all target platforms, DuckDB 2.0 + v1.5.6 | met — 36 checks green on the v2026.08.01 commit; DuckDB 1.4.x LTS dropped since |
| 6 | `datazoo-oauth2` standalone **and `erpl-web` consuming it** with no remaining copy | **superseded by the move to `datazoo-http`** (this repo no longer has the `datazoo-oauth2` submodule and does not build its old client, so D-12 is obsolete; the shared code is proven when both extensions run on `datazoo-http`). Until then it stood at: **done pending D-12** (checked 2026-11-13) — `erpl-web` is now `DataZooDE/erpl-odata`; it consumes `datazoo-oauth2` as a submodule at the same pin as this repo (`2a34635`), and no oauth source is left outside it. Its CI runs only the library's Catch2 suite. Run by hand 2026-11-13 at erpl-odata `e7cc326`: client_credentials over the library's transport is live-proven (11 Graph tests incl. 5 writes; the BC token is accepted). Still open: refresh_token and authorization_code (`OAuth2FlowV2`), Datasphere, and BC's data path (wrong environment name in the local `.env`). Closed when those pass against the current pin. Trap found on the way: DuckDB's unittest treats any error containing `HTTP` as a SKIP, and erpl-odata's live runs have no skip guard, so two real Graph 5xx failures read as skips |
| 7 | No credential in the repo, in any log, or in any error message | met, gated by `make check_credentials` |
| 8 | Accepted into `duckdb/community-extensions` | **met** — PR #2407 merged 2026-08-03 at v2026.08.01. Version bumps go in their own PR after that (#2425 for v2026.08.03), matching the sibling extensions' "Bump X to vYYYY.MM.DD" pattern |

## Before tagging

Run all of it. Each line is a gate that has caught something real.

```bash
export VCPKG_ROOT=/home/jr/.local/share/vcpkg
export VCPKG_TOOLCHAIN_PATH=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake

make check_pin          # submodule on the shipped tag
make check_cstdint      # musl builds too, not just glibc
rm -rf build/release    # MANDATORY if the submodule moved -- see below
GEN=ninja make
make check_stamp        # artifact built for the DuckDB we target
make smoke_loadable     # artifact LOADS into a stock duckdb
                        # skips without a matching stock duckdb on PATH; run
                        # SMOKE_LOADABLE_STRICT=1 make smoke_loadable before a
                        # release so a skip fails instead of passing quietly
make smoke_static       # only platform libraries dynamically linked
make verify_readme      # README <-> code agree in BOTH directions
make check_plugin_version  # the Claude Code plugin's version is the release's
make latency            # per-request Drive latency; the figures the docs quote
make unit_test
make check_credentials

set -a && . .env.gdrive && set +a
./scripts/run_live_tests.sh
make e2e
make bench              # REQ-NF-01; needs GDRIVE_BENCH_GCS_URI
```

**`rm -rf build/release` is not optional after the submodule moves.** CMake
caches the DuckDB version it computed at configure time. A stale build
directory produced an artifact stamped `d8cdaa33fd` instead of `v1.5.5`,
which no DuckDB will load — while the entire suite stayed green, because
everything except `smoke_loadable` tests the statically linked shell.

Then confirm CI is green on the exact commit you are about to tag —
**both** workflows:

```bash
gh run list --repo DataZooDE/duckdb-gdrive --limit 4
```

`Checks` covers hygiene, musl, the artifact, and the live suite.
`Main Extension Distribution Pipeline` is the one that matters for
publishing: it builds, smoke-tests and deploys both v2.0.1 and v1.5.6 across Linux amd64/arm64, Windows and Apple Silicon
macOS.

## Tagging

The extension's own version comes from `git describe` on THIS repo — but
**not** via DuckDB's own helper, which cannot ever return a tag. Its
`duckdb_extension_generate_version()` runs

    git describe --tags --always --match '${VERSIONING_TAG_MATCH}'

and those single quotes are literal, so git is handed `'v*.*.*'` with the
quotes and matches nothing; `--always` then falls back to the short commit
hash. Measured on this repo at v0.1.0: the quoted form returns `40c9822`, the
unquoted form returns `v0.1.0`.

This section previously claimed that tagging produces `v0.1.0` on the
artifact. It never did, and nothing noticed because `check_extension_stamp.sh`
only validated the DuckDB version field. `extension_config.cmake` now computes
the version itself and passes `EXTENSION_VERSION` explicitly, and the stamp
check asserts it whenever HEAD is exactly on a tag.

### Versioning: CalVer, `vYYYY.MM.DD`

The Claude Code plugin carries the same version: `version` in
`plugins/duckdb-gdrive/.claude-plugin/plugin.json` and in each
`plugins/duckdb-gdrive/skills/*/SKILL.md`. `/plugin marketplace update` decides
on it whether a user has the newest skills, so a release that changes the SQL
surface without bumping it leaves people on the old documentation.
`make check_plugin_version` fails when any of them differs from
`src/gdrive_version.cpp`.

The scheme is **CalVer**, matching every other DataZoo extension (`erpl_*`,
`anofox_*`, `quack_oauth`): the tag is the release date, and there is no
separate version number to keep in step with anything.

Two consequences worth knowing:

* The descriptor carries `version: YYYY.MM.DD` under `extension:`. The
  submission of 0.1.0 left it out for fear that `2026.08.01` (a leading zero)
  fails semver validation; upstream has since accepted `version: 2026.09.26`
  on this very descriptor.
* `src/gdrive_version.cpp` holds the string that `SELECT gdrive_version()`
  returns, and it is hardcoded. Nothing compared it with the tag until
  2026-08-01, so the two could drift and the only symptom would be the
  function quietly reporting the wrong release to a user filing a bug.
  `make check_stamp` now fails when HEAD is on a tag and the string is not it.

```bash
git tag -a v2026.08.03 -m "gdrive 2026.08.03"
git push origin v2026.08.03
```

Before tagging, update **both**:

* `src/gdrive_version.cpp`
* the expected value in `test/sql/gdrive_load.test`

### Verify what actually shipped

The tag push deploys versioned binaries. Check the stamp of **every** platform
against S3 directly -- get.erpl.io is a CloudFront cache and can serve a stale
copy for a long time after a re-upload:

```bash
T=vYYYY.MM.DD; N=gdrive; B=https://s3.eu-west-1.amazonaws.com/get.erpl.io
for v in v2.0.1 v1.5.6; do for a in linux_amd64 linux_arm64 osx_arm64 windows_amd64; do
  echo "$v $a: $(curl -sf $B/$N/$T/$v/$a/$N.duckdb_extension.gz | gunzip 2>/dev/null | tail -c 512 | strings -n 4 | grep -m1 -E '^v20')"
done; done
```

Every binary must print the tag (both lines are deployed; neither has a musl
build). On 2026-10-17 a `main` push of the release commit, built before
the tag existed, deployed after the tag run and overwrote gdrive v1.5.6 in the
`vYYYY.MM.DD` path with a binary stamped `v2026.10.16-5-gfccfa44`. Versioned
paths now come only from tag runs; if a stamp is still wrong, re-run the tag
run's `Deploy (<arch>)` jobs (one at a time) and ask for a CloudFront
invalidation of `/<name>/vYYYY.MM.DD/*`.

## Submitting

**The first submission is a one-off; every release after it is a BUMP PR.**
`extensions/gdrive/description.yml` already exists upstream, so a new release
means `ref`, `variegata` and `version` changed on a branch cut from `upstream/main`, titled
`Bump gdrive to vYYYY.MM.DD` — the same shape the other DataZoo extensions
use. Do not push to the original submission branch after it merges: that
commit lands on a merged PR and changes nothing.

1. Copy `docs/community-extension-description.yml` to
   `community-extensions/extensions/gdrive/description.yml`, dropping the
   staging header (it is instructions to us, not content).

   **Diff it against the upstream file first.** Upstream is edited too (a
   maintainer, or a hand-fix in a bump PR), and a blind copy reverts it. At
   v2026.11.08 the upstream file had a workload-identity-federation paragraph
   our staged copy lacked; copying would have dropped a true claim. Fold any
   upstream-only change back into `docs/community-extension-description.yml`
   in the release PR, so the tagged commit holds what upstream gets:

   ```bash
   diff <(git -C ../community-extensions show upstream/main:extensions/gdrive/description.yml) \
        <(sed '/^# /d;/^#$/d' docs/community-extension-description.yml | sed '/./,$!d')
   ```
2. Set `repo.ref` to the **tagged commit SHA** — not the tag name, and not
   `main`. It is `PLACEHOLDER_SET_AT_RELEASE` on purpose so that submitting
   without thinking about it fails loudly.

   **Validate the SHAPE of what you substituted, not just that the
   placeholder is gone.** On the 0.1.0 submission the SHA was looked up with
   `git rev-list -n1 v0.1.0` while the shell was inside the *community-extensions*
   clone, which has no such tag. The command failed, the variable was empty,
   the placeholder was duly replaced with nothing, and `ref:` parsed as valid
   YAML with a null value. Require 40 hex characters.
   Set `repo.variegata` to the same SHA and check `extension.version` matches
   the tag. `ref` builds against DuckDB 2.0 (the community default, `v2.0.0`
   in its `build.yml` as of 2026-11-21) and `variegata` against v1.5.6; a missing key falls back to
   `ref`. One commit builds on both (duckdb-compat). There is no `andium`
   key: DuckDB 1.4.x is not supported.
3. Open the PR, and **ask for the v2.0.1 and v1.5.6 builds in its description** (wording
   below). For v2026.11.08 (#3566) that alone was enough: the maintainer who
   merged also ran the v1.5.6 build, with no comment needed.
4. **After the merge, make sure the v2.0.1 and v1.5.6 builds ran. Nothing builds
   them on its own.** A merge (push to main) runs community-extensions'
   `build.yml` for its default DuckDB (v2.0.0) only; v2.0.1 needs a dispatch
   with `duckdb_version: v2.0.1` (their #3672, 2026-11-19), and `scripts/build.py` reads `variegata` only when a maintainer dispatches
   `build.yml` with `duckdb_version: v1.5.6`. duckdb-sharepoint's v2026.10.18
   merged without that request and v1.5.6 had no binary (its #48). Comment on
   the merged PR if the description's request was not acted on:

   > Thanks for merging! Could someone run the **DuckDB v2.0.1** and **v1.5.6**
   > builds for `gdrive` (`build.yml` with `duckdb_version: v2.0.1` and
   > `v1.5.6`, `deploy: true`)?
   > The descriptor sets `variegata` to the same SHA as `ref`.

   Done when **both** lines carry the release's stamp on every platform. Check
   the stamp, not that the file exists: a stale binary answers 200 too. That
   is how v2026.10.18 shipped to DuckDB 2.0 only while v1.5.6 users kept
   getting v2026.09.26 for three weeks, and the old "does it exist" check
   passed throughout.

   ```bash
   T=vYYYY.MM.DD
   for v in v1.5.6 v2.0.0 v2.0.1; do for a in linux_amd64 linux_arm64 osx_arm64 windows_amd64; do
     s=$(curl -sf https://community-extensions.duckdb.org/$v/$a/gdrive.duckdb_extension.gz \
         | gunzip 2>/dev/null | tail -c 512 | strings -n 4 | grep -m1 -E '^v20')
     echo "$v $a ${s:-MISSING} $([ "$s" = "$T" ] && echo ok || echo STALE)"
   done; done
   ```

**0.1.0 was submitted 2026-07-30 as duckdb/community-extensions#2407**, ref
`181b851`.

## What must be true first

Do not submit while any of these is open. The first two are honesty
obligations: the descriptor's `extended_description` makes claims, and a
reviewer will test them.

**Descriptor status (2026-07-30): clear.** Every claim in `hello_world` was
executed against real Drive, and `extended_description` no longer makes a
positive performance claim — it states that Drive is slower than object
storage and quantifies the ranged-read cost from `make latency`. That is true
whichever way REQ-NF-01 lands, so the descriptor does not block on it. What
still blocks is the decision below.

- **REQ-NF-01: SETTLED 2026-07-30, and it is a marginal miss at the
  defaults.** Both legs in one session, 9 repeats: `gdrive://` 4.09 s against
  GCS 1.34 s = **3.05x**, where the gate is 3x. On medians 2.83x. With
  `gdrive_block_size_bytes` at 128 MiB it is 2.02x, a clear pass.

  This does **not** block submission. `extended_description` makes no positive
  performance claim — it states that Drive is slower than object storage and
  quantifies the ranged-read cost — so it is accurate whichever side of the
  gate the default lands on. The README reports the number and the caveat.

  If you re-measure, use `GDRIVE_BENCH_REPEATS=9` or higher. The GCS leg
  varied 1.03–1.72 s between sessions, which is enough to flip a 3-repeat
  verdict; three of four runs said FAIL and one said PASS on the same code.

- **Every write must stay retry-safe.** Drive's `files.create` is not
  idempotent: if it commits and the response is lost, a blind retry makes a
  second object with the same name — and duplicate names in one folder are a
  hard error here (R-4), so it poisons the path permanently.

  Fixed 2026-11-13: every create (file, folder, resumable session) carries an
  id reserved with `files.generateIds`, and is refused if none can be had; a
  repeat answers `409 fileIdInUse`, adopted only when an earlier attempt of the same
  call went unanswered and the id is looked up (any other `fileIdInUse` is a
  loud error naming the id).
  Overwrites, moves and trashes set absolute state by id and are retried.
  Check before tagging that no new write path sends a create without a
  reserved id (`IsRetrySafe` in `src/gdrive_upload_plan.cpp` is the rule;
  `e2e/tests/test_idempotent_create.py` pins Drive's side of it).
- **Rate-limit errors are not covered live.** Deliberate and documented in
  the README; make sure it stays documented rather than quietly dropped.

## Excluded platforms, and why

`osx_amd64;windows_amd64_mingw;wasm_mvp;wasm_eh;wasm_threads`.

Intel macOS: community-extensions no longer builds it (since 2026-11, for any
extension), so DuckDB's own channel has no Intel macOS binary of ours anyway;
we no longer build, smoke-test or deploy it either. The same call as
duckdb-sharepoint's.

wasm is not a gap to close later: the extension is HTTPS calls to the Drive
API plus a loopback redirect server for interactive OAuth, and neither works
in a browser sandbox. A wasm side-module defers symbol resolution to load
time, so it would build green in CI and then fail to LOAD. A clean
"unavailable" beats an unloadable artifact.
