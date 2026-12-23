# duckdb-gdrive — development guide

DuckDB extension registering a `gdrive://` filesystem over Google Drive, so
`read_parquet`, `read_csv`, `COPY`, `glob` and `ATTACH` can address a Drive
file directly with no download step.

See `docs/brd.md` (why) and `docs/hld.md` (what). The decisions below
**override both** where they differ — they were taken during implementation
and the design docs were written before.

## Decisions (D-1 … D-8)

These are referenced by ID from source comments. Changing one means changing
the code that cites it.

| # | Decision | Consequence |
|---|---|---|
| **D-1** | **Real Google Drive is the only integration target. No fake Drive server, no HTTP replay, no test doubles.** The only exception is `scripts/test_broken_tls.py`: a local server that breaks connections; the replies it invents to get that far prove nothing about Google and are never evidence for Drive's behaviour. Supersedes HLD §10's "integration against a fake". | The merge gate needs the CI service-account secret. Fork PRs cannot run the live suite; they run build + pure-logic tests only. Accepted knowingly. |
| **D-2** | The HTTP client and the logins are the shared library's, `datazoo-http` (until 2026-12 `datazoo-oauth2`). This extension has no HTTP client, retry loop, pool or token cache of its own. | What is Google's stays here: `gdrive_repeat.cpp` (what an answer means), `gdrive_wire.cpp` (what the process shares, the query), `gdrive_client.cpp` (Drive's requests), `gdrive_auth.cpp` (which grant, which text). A change of the library is made there, with a test, never as a workaround here. See `docs/design/datazoo-http-move.md`. |
| **D-3** | No FUSE/rclone benchmark, no go/no-go gate. | BRD §9's strongest alternative stays formally unanswered, so the README answers it in prose ("When you should NOT use this"). The GCS comparison still ships — REQ-NF-01 requires it. |
| **D-4** | Public `github.com/DataZooDE/duckdb-gdrive`, target name `gdrive`, scheme `gdrive://`. | `INSTALL gdrive; LOAD gdrive;` after community acceptance. |
| **D-5** | **Shared Drives are in v1.** Not a preference: a service account has no personal Drive storage quota and cannot own files in a My Drive, so a service-account-only user can write nowhere else. | The secret carries an optional `drive_id` root binding. Personal Drive works for user-OAuth secrets. **CI does not exercise the Shared Drive path yet:** its fixtures live in a My Drive folder (writes as the delegated user), and `gdrive_shared_drive.test` runs only once a `GDRIVE_CI_SHARED_DRIVE_ID` secret exists -- see "Known gap" under Live-test credentials. |
| **D-6** | **`RemoveFile` trashes by default**; `SET gdrive_permanent_delete=true` opts into `files.delete`. | Trash is recoverable; a table-format cleanup routine deleting the wrong thing on someone's own Drive is not. |
| **D-7** | **Docs export to `text/plain`** by default (`gdrive_docs_export_mime` to change); Sheets always `text/csv`. | Markdown is not byte-stable across exports, which would make `GetVersionTag`-keyed caching lie. |
| **D-8** | Owner of `datazoo-http`: Joachim Rosskopf (REQ-NF-06). | — |
| **D-9** | **No embedded OAuth client.** `PROVIDER authorization_code` will require the user's own `CLIENT_ID`/`CLIENT_SECRET`. | We deliberately do not match `gsheets`' `CREATE SECRET (TYPE gsheet);` one-liner, which is possible only because Evidence embeds a client id and hosts a redirect page. In exchange: no Google verification track, no CASA assessment for restricted Drive scopes, no 100-test-user cap, and nobody's consent screen says "DataZoo". The comfort gap is closed by D-10 instead. |
| **D-10** | **`credential_chain` is the default provider**, resolving Application Default Credentials ourselves rather than via `google-cloud-cpp`. | `CREATE SECRET (TYPE gdrive);` works with no arguments after `gcloud auth application-default login`. See the pitfall below for why the SDK was rejected. The default provider changed from `config`, which could never succeed argument-less, so no working statement changed meaning. |
| **D-11** | `datazoo-http` is public at `github.com/DataZooDE/datazoo-http`, consumed as a commit-pinned submodule. | Forced by community-extensions building this repo from source: a private submodule cannot be cloned by their builder. Reaffirms HLD §5.4's rejection of vendoring. |
| **D-12** | Obsolete with D-2: the old OAuth classes that `erpl-web` shared are no longer built here (`DATAZOO_OAUTH2_OLD_CLIENT=OFF`). | -- |
| **D-13** | **CalVer, `vYYYY.MM.DD`**, matching the other DataZoo extensions. | The community descriptor carries the CalVer string as `version:` (e.g. `2026.10.18`), as duckdb-sharepoint's does, and the tagged commit as `ref`/`variegata` -- the `ref` is what builds. (An earlier reading held that `version:` must be omitted as not valid semver; the v2026.10.18 submission carried it and merged and built fine, so it stays.) `src/gdrive_version.cpp` is a hardcoded string and `make check_stamp` fails if it does not match the tag; nothing compared them before v2026.08.01. |
| **D-14** | **`gdrive_immutable_prefixes` is opt-in and empty by default.** | It skips the per-open metadata refresh for paths the user declares are never modified in place. The extension cannot verify the claim: Drive keeps a file id across an overwrite, returns no `ETag`, and *silently ignores* `If-Match` (verified 2026-08-01 — a bogus precondition returns `206` and the data, not `412`). So it is a user assertion, and the promise is stronger than "not overwritten": not modified, not replaced, and not deleted-and-recreated while the process runs. |
| **D-15** | **Sheets are read and written by range through the Sheets API v4** (`sheets.googleapis.com`), not by exporting and re-uploading CSV. `read_sheet_range` / `COPY … (FORMAT sheet_range, RANGE 'Tab!A1' [, HEADER] [, OVERWRITE \| APPEND])`, parallel to duckdb-sharepoint's `excel_range`. The name `gsheet` is not used anywhere (the `gsheets` community extension owns `read_gsheet` / `FORMAT gsheet`). | A CSV re-upload (`files.update` with `text/csv` onto the Sheet) was rejected: it replaces EVERY tab with one, drops formulas, formats, charts and named ranges, and can change values it never meant to (a converted CSV is re-parsed as if typed, so text such as `00123` or `=1+1` need not stay text). It is also exactly what `RefuseReplacing` exists to stop. The Sheets API changes only the cells it is told to, keeps the file id, and can do a new tab + clear + write in one atomic `batchUpdate`. The cost: a second API host (`HostRequest`), the Sheets API enabled on the billed project (a new `SERVICE_DISABLED` error kind), and the full `drive` scope to write. A `gdrive://` PATH that names nothing gets a new Sheet (2026-11-13; `CREATE false` opts out; ids/addresses and data-file names never create): ONE metadata-only Drive `files.create` -- the only create in the extension that cannot reserve an id, so it is sent once and recovered by an appProperties nonce, fail closed (see "Creating a native Sheet" below). Created last, in finalize; LEFT in place on a later Sheets failure, named in the error. |

Target name: **`gdrive`** — `INSTALL gdrive; LOAD gdrive;`, and `TARGET_NAME`
in `CMakeLists.txt`.

### A note on `S-x.y` in comments

Source comments carry work-item IDs like `S-2.11` or `S-3.8`. They came from a
build plan that has since been removed — it was ~60% schedule and wave
sequencing that stopped being true the moment the thing shipped. The IDs are
left in place because they appear throughout the commit history, so
`git log --grep=S-2.11` still finds the reasoning and the red/green cycle for
any of them. They are historical labels, not pointers to a live document.

## Knowledge updates

This file is a living document. When a session uncovers something a future
session would want to know — a persistent error and its fix, a non-obvious
DuckDB C++ API behaviour, a vcpkg or CMake quirk, a Drive API surprise, a
working pattern for something fiddly — capture it here. A paragraph under the
right section is enough. The bar: *would past-me have saved an hour if this
had been written down?*

## JSON parsing: picojson, and why not duckdb's yyjson

Asked and answered (2026-09-01): reuse the parser already in the duckdb source
tree, as this repo already does for cpp-httplib. Rejected, for two reasons
that are unlikely to change.

**jwt-cpp makes picojson non-removable.** It is configured with the
kazuho-picojson traits (`jwt-cpp/traits/kazuho-picojson/defaults.h`, included
by five sources), so picojson *is* jwt-cpp's JSON type for the RFC 7523
minting path. Switching our own parse calls to yyjson would leave the vcpkg
dependency exactly where it is and put a second JSON library beside it.

**It would break the pure/duckdb split.** yyjson lives under
`duckdb/third_party`, and pure-logic targets deliberately do not get that
include path (see the httplib note in CMakeLists.txt). `gdrive_adc.cpp` is a
pure source precisely so the credential-document parser can be Catch2-tested
with no duckdb.hpp and no I/O. Reaching into the duckdb tree from it would
move it to the duckdb-linked side and cost it that coverage.

There is also the `PICOJSON_USE_INT64` ODR trap documented in CMakeLists.txt.
Mixing a second JSON library into those same translation units adds surface
next to a hazard that has already bitten once.

If this is revisited, the question to answer first is not "which parser" but
"does the ADC parser stay pure" — everything else follows from that.

## Build

Always use ninja; `make` without it takes 2–3× longer.

```bash
export VCPKG_ROOT=/home/jr/.local/share/vcpkg
export VCPKG_TOOLCHAIN_PATH=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
GEN=ninja make                # release, the usual dev loop
GEN=ninja make debug          # debug (ASAN, lldb)
```

`make check_pin` (also a CI job) fails if the `duckdb` submodule has drifted
off the shipped tag. This is not bookkeeping: the submodule once sat ~9,600
commits past its tag on DuckDB main, every local build was green, and every
release build was red -- `BaseSecret::GetName()` returns `const string &` on
all released 1.x versions and `const Identifier &` on main. Local builds
target **latest stable** (v2.0.1, `scripts/duckdb_version.env`); CI
additionally builds **v1.5.6**, so a local green is necessary but not
sufficient. DuckDB 1.4.x LTS is
no longer supported.

Artifacts:

- `build/release/duckdb` — shell with the extension statically linked
- `build/release/test/unittest` — DuckDB's test runner (runs the SQL tests)
- `build/release/test/gdrive_unit_tests` — Catch2 pure-logic binary
- `build/release/extension/gdrive/gdrive.duckdb_extension` — the shipping artifact

First build is slow (DuckDB + vcpkg openssl/jwt-cpp). Incremental builds are
seconds. `make clean` is rarely needed — only after editing `vcpkg.json` or
bumping the DuckDB submodule.

## Tests — two layers, no mocks anywhere

Two layers, **no test doubles anywhere** (D-1). If a behaviour needs a socket
it gets a live test, never a double; if it does not, it gets a Catch2 test.
**No behaviour gets both** — a live SQL test covering something means there is
no Catch2 test for the same thing.

| Layer | What | Network | Command |
|---|---|---|---|
| **Catch2** `test/cpp/test_*.cpp` | Pure functions only: URI parsing, glob matching, error classification, JWT claim construction. No `duckdb.hpp`, no I/O — so there is **nothing to mock**. | no | `make unit_test` |
| **Live SQL** `test/sql/*.test` | Everything else, against **real Google Drive**. | yes | `make test` / `make test_live` |

There is **no fake Drive server and no HTTP replay layer** (decision D-1). If
a behaviour needs a socket it gets a live test. If it does not, it gets a
Catch2 test. No behaviour gets both.

`make test` lets live tests **skip** when credentials are absent, so a
developer without a Google account still gets a green run. `make test_live`
**fails** instead — CI uses that, because a silent skip is a false green.

Run one thing:

```bash
./build/release/test/unittest test/sql/gdrive_load.test
./build/release/test/gdrive_unit_tests "[uri]"        # by tag
```

## Live-test credentials

One-time setup: `./scripts/setup_ci_drive.sh`, then `make seed_fixtures`.

**What CI actually runs against (verified 2026-11-13).** `GDRIVE_CI_DRIVE_ID`
is NOT a Shared Drive. It is a plain folder named `duckdb-gdrive` in the
delegated user's **My Drive** (owned by that data-zoo.de user, no `driveId`;
`drives.get` on it answers 404), shared with the CI service account as
`writer`. Live tests therefore bind it as `ROOT_FOLDER_ID` -- the templates'
`${DRIVE_ID}` placeholder is that folder id, despite its name. The harness
detects which kind of root it has (`Drive._detect_shared_drive`).

That works because of who writes. A service account has no Drive storage
quota: any upload that the SA would OWN -- i.e. anywhere outside a Shared
Drive, which owns its own content -- returns `403 storageQuotaExceeded`
(*"Service Accounts do not have storage quota. Leverage shared drives…"*).
Folder *creation* succeeds (folders consume no quota), so the failure looks
like a permissions problem right up until you try to write a byte. Verified
against the real API 2026-07-26. So the SA only reads, and everything that
creates content runs as the delegated user, whose quota pays for it.

**The Shared Drive path (D-5) is not exercised by the main live suite.** A
separate, optional Shared Drive (`GDRIVE_CI_SHARED_DRIVE_ID`) backs
`test/sql/gdrive_shared_drive.test.template`; see "Known gap" below.
Creating a Shared Drive needs a Google **Workspace user** -- `drives.create`
refuses a bare service account -- so that step is manual and
`scripts/setup_ci_drive.sh` walks you through it.

### Two identities, and why

Reads run as the **service account**; writes and fixture seeding run as a
**delegated user**. That is not a style choice — a service account has no
Drive storage quota and gets `403 storageQuotaExceeded` on any upload it
would own, i.e. anywhere outside a Shared Drive. In the My Drive folder CI
uses, it literally cannot create the fixtures it then reads.

`make oauth_consent` does the one-time browser consent and stores the refresh
token in `.env.gdrive`.

**CI** cannot do browser consent, so the token is minted once locally and
stored as repository secrets:

| Secret | Used for |
|---|---|
| `GDRIVE_CI_SA_KEY_B64` | service-account key, base64 — reads |
| `GDRIVE_CI_DRIVE_ID` | the fixture root: today a My Drive folder of the delegated user, shared with the SA (the harness also accepts a Shared Drive id) |
| `GDRIVE_OAUTH_CLIENT_ID` / `GDRIVE_OAUTH_CLIENT_SECRET` | the OAuth client |
| `GDRIVE_USER_REFRESH_TOKEN` | delegated user — writes and seeding |
| `GDRIVE_CI_SHARED_DRIVE_ID` | *optional, not yet created*: a Shared Drive with both the SA and the delegated user as members, for `gdrive_shared_drive.test` (D-5) |

**Known gap: no live test of `DRIVE_ID` runs yet.** No Shared Drive exists
for CI, so `GDRIVE_CI_SHARED_DRIVE_ID` is unset everywhere and the materialiser
leaves `gdrive_shared_drive.test.template` out, printing a WARNING. It is
deliberately NOT in the required live set: "a gate that can skip will
eventually skip" cuts both ways, and requiring a secret nobody can provision
would only make every run red. To close the gap: (1) a Workspace USER creates
a Shared Drive (`setup_ci_drive.sh` step 5) and adds the SA as **Content manager** and the
delegated user as **Manager** (teardown permanently deletes the run folder); (2) store its id as `GDRIVE_CI_SHARED_DRIVE_ID`
(locally in `.env.gdrive`, in CI as a repository secret -- the workflow
already passes it); (3) make it required by setting
`GDRIVE_REQUIRE_SHARED_DRIVE=1` in the live job, which turns the materialiser's
warning into a failure. Until then `make test_live` and CI cannot catch a
`DRIVE_ID` regression. The template was written without a Shared Drive to run
it against, so expect to adjust it the first time it runs.

A Google refresh token does not expire on a timer, but it *is* revoked if the
user revokes access, if the OAuth client is deleted, or after ~6 months
unused on a project still in "Testing" publishing status. If the live job
starts failing auth, re-run `make oauth_consent` and update the secret — that
is the expected maintenance, not a bug.

Fixtures are two-tier: permanent read-only `/fixtures` seeded
once, and per-test `/scratch/run-<uuid>` deleted on teardown so concurrent CI
runs cannot collide. `make sweep_orphans` cleans up after crashed runs.

**The nightly sweep had been dead since 2026-07-29 and nobody noticed**, for
three independent reasons worth remembering. (1) The workflow job checks out
WITHOUT submodules, and the Makefile includes
`extension-ci-tools/makefiles/duckdb_extension.Makefile` at the top, so `make`
died on the include before reaching any target -- a job that fails in 3
seconds looks like an infrastructure blip. (2) `sweep()` let a single failed
delete propagate, so even run by hand it removed one folder of 61 and stopped.
(3) It authenticated as the SERVICE ACCOUNT, but scratch folders are created by
writes, and writes run as the DELEGATED USER -- the user owns them. The CI root
is a My Drive folder, and in a My Drive only the OWNER may trash or delete an
item; a `writer` may add children and edit, nothing more. Checked read-only
2026-11-13: on the root, `/scratch` and a `run-*` folder, the SA's
`capabilities` are `canEdit`/`canAddChildren` true and `canTrash`/`canDelete`
**false**; the user's are all true. That is the measured 2026-08-02 result --
0 of 58 deletable as the SA, 58 of 58 as the user. (An earlier note blamed
"a Shared Drive"; there is none here. In a Shared Drive, deletion is decided
by membership role, not ownership -- untested here.)
The sweep now runs the module directly (no submodules needed), collects
per-folder failures and exits non-zero, and authenticates as the user.

**Do not run `make seed_fixtures` while live tests are running.** Seeding
deletes a fixture before re-uploading it, so a concurrent test can observe
the gap and fail for a reason that has nothing to do with the code. The
robust fix is staging plus a pointer swap; it was judged not worth the work
for a case that only arises if someone seeds during CI, so the nightly sweep
and seed jobs are simply scheduled not to overlap. Revisit if it ever bites.

## Repository layout

```
src/
  gdrive_extension.cpp        entry point: DUCKDB_CPP_EXTENSION_ENTRY -> LoadInternal
  gdrive_uri.cpp              PURE: gdrive:// parsing
  gdrive_errors.cpp           PURE: Drive error -> DuckDB exception classification
  gdrive_glob.cpp             PURE: local glob (Drive's API cannot glob)
  gdrive_service_account_pure.cpp  PURE: RFC 7523 assertion construction
  gdrive_rows.cpp             PURE: Drive API JSON -> rows for the table functions
  gdrive_change_scope.cpp     PURE: is a changed file under the folder, at what path
  gdrive_weburl.cpp           PURE: drive.google.com / docs.google.com address -> id
  gdrive_sheets.cpp           PURE: A1 ranges, write blocks, chunking, CellData, grid parsing
  gdrive_sheets_functions.cpp read_sheet_range, COPY ... (FORMAT sheet_range) -- Sheets API v4
  gdrive_files_functions.cpp  read_gdrive_files, search_gdrive, gdrive_drives
  gdrive_permissions_functions.cpp, gdrive_versions.cpp, gdrive_changes.cpp
                              the other metadata table functions
  include/                    one header per module; the pure/DuckDB split
                              shares a header
test/cpp/                     Catch2, pure logic only
test/cpp/testdata/            REAL captured Drive error bodies — data, not mocks
test/sql/                     SQLLogicTest; *.test.template gets fixture ids
                              substituted at run time into test/sql/live/
e2e/                          uv + pytest harness: fixture provisioning,
                              API-call-count assertions, write round trips
examples/                     one SQL file each, run against live Drive
plugins/duckdb-gdrive/        Claude Code plugin: skills documenting the SQL API
                              (.claude-plugin/marketplace.json at the root)
duckdb/                       submodule, v2.0.1 (latest stable)
extension-ci-tools/           submodule, v2.0-cyanoptera (rolling 2.0 branch)
```

## SQL surface conventions (shared with duckdb-sharepoint)

The two extensions are the same product over two APIs, and a user who knows
one should be able to guess the other. New SQL follows these rules, which
duckdb-sharepoint established first:

- **Paths stay paths.** Anything that names a file is a path a *reader* can
  take, not a named parameter: `?version=<id>` for an earlier version, a
  browser address for a file. Then `read_parquet`, `read_csv`, `read_blob`
  and every future reader inherit it for free. Only a trailing `?version=` is
  special; `?` elsewhere stays a glob character.
- **`read_<ext>_<thing>(path or glob)`** returns rows of a thing
  (`read_gdrive_files`). **`<ext>_<noun>(path, opt := …)`** returns metadata
  about a thing (`gdrive_versions`, `gdrive_changes`, `gdrive_permissions`,
  `gdrive_drives`). **`search_<ext>(text)`** searches. Options are named
  parameters, never positional beyond the first.
- **Same column names for the same idea**: `path`, `name`, `size`,
  `created`, `modified`, `modified_by`, `modified_by_email`, `web_url`, `id`;
  `_change` / `token` with one final `checkpoint` row for change feeds;
  `granted_by` = `direct` | `inherited` | `link` and `link_scope` =
  `anonymous` | `organization` for permissions. Where the API genuinely
  differs the column says so in its own words (Drive has one `role` per
  permission, Graph a `roles` list) rather than faking the other's shape.
- **Timestamps are UTC `TIMESTAMP`**, NULL when the API omits them; empty
  API text is NULL, not `''`.
- **A path a function returns reads back**: a search hit is a
  `gdrive://id:` path, a version row's `path` carries its `?version=`.
- **Table functions take no subqueries** (DuckDB's rule): documentation shows
  `SET VARIABLE x = (...)` + `getvariable('x')`.
- **Bind-time, materialised rows** (`gdrive_table_util.hpp`): metadata is
  small and the column set never depends on scan time. Each function counts
  its own calls in `gdrive_stats()`, and its live test asserts the cost.

## Pure vs DuckDB source split

A module with both pure logic and DuckDB integration is split into two `.cpp`
files sharing one header. The Catch2 binary compiles only the pure one; the
extension compiles both. `CMakeLists.txt` **GLOBs** the pure sources rather
than listing them — it is the highest-collision file in the repo and several
tracks add sources concurrently.

Pure code must not `#include "duckdb.hpp"`, must not do I/O, and must not
throw across its API — it returns a result struct with an error string, and
the DuckDB-side caller turns that into the right exception type.

## Working several tracks in parallel

`CMakeLists.txt` GLOBs the pure sources so concurrent tracks never contend on
it. The trade-off, learned the hard way: **one track's red test breaks
everyone's build**, because all pure sources link into one Catch2 binary. A
track that has written its failing test but not yet its implementation leaves
`make unit_test` unlinkable for every other track.

So when verifying one track's work while another is mid-slice, compile that
track standalone instead of waiting:

```bash
L=$(ls -d build/release/vcpkg_installed/*/ | head -1)
g++ -std=c++17 -DPICOJSON_USE_INT64 -Isrc/include -I"$L/include" \
    test/cpp/test_uri.cpp src/gdrive_uri.cpp \
    "$L/lib/manual-link/libCatch2Main.a" "$L/lib/libCatch2.a" -o /tmp/t && /tmp/t
```

vcpkg puts `Catch2Main` under `lib/manual-link/`, so `-lCatch2Main` on `lib/`
does not find it. `-DPICOJSON_USE_INT64` for any source that parses JSON (see
the pitfall below).

The same trap bites **stacked branches**: an untracked `test_*.cpp` that
belongs to a LATER branch is GLOBbed into this one's Catch2 binary and breaks
its link. Park it outside the tree (or `git stash -u` it) while building.

## Common pitfalls

**The build needs at least one git commit.** DuckDB's
`duckdb_extension_generate_version` runs `git log -1 --format=%h` and fails
configure with a confusing "git has failed to execute" on a repo with no
commits.

**`git submodule add --depth 1 -b v1.5.3` fails on a tag.** `-b` wants a
branch; the checkout step then tries to create a local branch from
`origin/v1.5.3` and dies. Add the submodule, then `git -C <path> checkout
v1.5.3`. Note `extension-ci-tools` uses version *branches*, `duckdb` uses
*tags*.

**C++17 must be forced for the whole build**, not just our targets — see the
long comment in `extension_config.cmake`. Two separate failures (a
weak/strong symbol clash on Linux/GCC, `error C7525` in bundled `fmt` on
MSVC) both trace back to DuckDB caching `CMAKE_CXX_STANDARD=11`.

**`PICOJSON_USE_INT64` must be defined project-wide** (it is, in
`CMakeLists.txt`). picojson stores parsed numbers as `int64_t` only when that
macro is set before its first include in a TU, else as `double`. jwt-cpp's
`traits/kazuho-picojson/defaults.h` defines it; a direct
`#include <picojson/picojson.h>` does not. Mixing both in one binary is an ODR
violation whose symptom — whether `get<int64_t>()` works or throws — depends
on link order. Do not "fix" this per-file.

**Drive API calls must set `supportsAllDrives` and
`includeItemsFromAllDrives`.** Without them the API behaves as if Shared
Drives do not exist and returns "not found" for files that plainly do.

**`google-cloud-cpp` cannot authenticate to Drive with a service account.**
Its `oauth2::MakeAccessTokenGenerator`, given service-account credentials,
returns a **self-signed JWT** (RS256, three segments, ~750 chars) rather than
an OAuth2 access token. Google *Cloud* APIs accept those; Drive — a Workspace
API — answers `401 Invalid Credentials`. `ScopesOption` does not help: it is
documented as configuring `MakeImpersonateServiceAccountCredentials()` only.
Verified against the real API 2026-07-31 with a real key. The user-ADC arm is
fine (a real 256-char `ya29.` token). This is why `credential_chain` resolves
ADC itself (D-10) instead of following `northpolesec/duckdb-gcs` all the way —
that extension only ever talks to GCS, where the self-signed JWT works.
Diagnostic that makes this obvious in seconds: count the dots in the token.
Two means JWT, one means `ya29.`.

**gcloud's default ADC scope does not include Drive.** `gcloud auth
application-default login` requests `cloud-platform`, so every Drive call
returns `403` — and `errors[0].reason` is `insufficientPermissions`, exactly
what a genuine file-sharing denial returns. The only discriminator is
`error.details[].reason == "ACCESS_TOKEN_SCOPE_INSUFFICIENT"`, which is why
`ParseErrorBody` reads `details[]` at all and why `INSUFFICIENT_SCOPE` is a
separate `GDriveErrorKind`. Without that split the message sends people to
audit Drive sharing for a problem entirely inside their token. Fix is
`--scopes=openid,https://www.googleapis.com/auth/drive`.

**Consuming `datazoo-http` has traps of its own.** (1) A file handle
cancels its upload while the query is still marked as interrupted. A request
that obeys that flag never goes out, so `CancelUpload` uses
`GDriveQuery::ForCleanup`, which has a deadline instead. **DuckDB marks a query
as interrupted on EVERY error**, not only Ctrl-C, and then calls `TryRemoveFile`
for the files of a failed `COPY` (2.0, for output in several files; `gdrive://`
is not on DuckDB's list of remote prefixes, so these are not "remote" to it).
That, and what must not be left half done (a move that replaces a file, a Sheet
written in parts), runs in `GDriveQuery::ToTheEnd`: it goes on until Google has
said nothing for 30 s since the stop. `RemoveFile` obeys the query, so that
Ctrl-C ends a `SELECT remove_file(...)` over many files. (1b) An `ATTACH`ed file
is read by every connection. Never keep the `ClientContext` of the one that
attached it: its interrupts stop the others, and logging through its logger,
which is freed after each statement, crashes DuckDB. `GDriveQuery(opener, flags)`
decides. The same holds for whoever waits for another thread's fetch (block
cache, metadata cache): the leader may belong to another query. (2) A kept connection
that turns out to be gone is replaced at once and the request sent again,
outside the five attempts, for everything that may be repeated.
`policy.observe` sees both sends, so counters, trace and `AttemptLog` do too.
(3) The upload loop's chunk must never be repeated by the library: only the
session knows what arrived. `Repeat::NEVER` plus `pooled`. (4) DuckDB
*exports* the extension target, so any library it links must
`install(... EXPORT "${DUCKDB_EXPORT_SET}")`.

**`OAuth2Browser` does not check for a display.** It shells out to `xdg-open`
and hopes, so on a headless host the flow blocks until the listener
times out and then reports a *timeout* — which reads as "you were too slow"
rather than "this machine has no browser". `CanLaunchBrowser` in
`gdrive_oauth_params.cpp` is checked before the flow starts. Note
`SSH_CONNECTION` is deliberately not a veto: with X11 forwarding `DISPLAY` is
set and the browser really does open, on the user's own machine. Its
`IsPortAvailable*` are also stubs that always return true, on every platform —
pinned by a regression test in the library, so do not "fix" them there.

**Drive permits two files with the same name in one folder.** A path is
therefore not a unique identifier (R-4). Multiple matches are an error naming
both ids — silently picking one makes query results depend on Drive's
internal ordering.

**A drifted `duckdb` submodule makes every local green meaningless.** It once
sat ~9,600 commits past its tag on DuckDB main; every local build passed and
every release build failed, because `BaseSecret::GetName()` returns
`const string &` on all released 1.x versions and `const Identifier &` on
main. `make check_pin` now enforces the tag. Local builds cover **v2.0.1
only** — CI also builds v1.5.6, so a local pass is necessary but not
sufficient.

**Drive picks the native type from the SOURCE content type, not the target.**
`files.create` with `mimeType: application/vnd.google-apps.document` and a
`text/csv` body produces a **Sheet**, silently. Upload `text/plain` for a Doc
and `text/csv` for a Sheet (`Drive._NATIVE_SOURCE_MIME` in
`e2e/helpers/drive.py`). Because of this the "Notes" fixture was a spreadsheet
for a long time and every "create only when absent" seeding run skipped it —
seeding now verifies the mimeType instead of treating present as correct.

**A grep pattern starting with `-` is parsed as options.** `grep -qE "$pat"
"$f"` where `$pat` begins `-----BEGIN` prints usage and exits **2**, and
`if grep ...; then` reads that as "no match". Always `grep -qE -e "$pat" --
"$f"`, and treat exit status >= 2 as an error rather than a miss — that is how
the credential scanner silently never looked for private keys.

**Drive transfers need a size-based timeout.** A flat 60 s socket timeout kills
a 100 MB upload mid-body with a bare `ConnectionError` naming neither the file
nor the size. See `Drive._transfer_timeout()`.

**After moving the `duckdb` submodule you MUST `rm -rf build/release`.**
CMake caches the DuckDB version it computed at configure time. Keep a stale
build directory and every later `make` produces an extension stamped for the
OLD DuckDB -- ours was stamped `d8cdaa33fd` instead of `v1.5.5` and refused to
load into any stock DuckDB, while the whole suite stayed green because the
tests use the statically linked shell and never load the shipped artifact.
`make check_stamp` and `make smoke_loadable` now catch this; the warning in
the Build section above was already there and was not enough.

**A gate that can skip will eventually skip, and a skip reads as a pass.**
`smoke_loadable` exits 0 when there is no matching stock `duckdb` on PATH, so
CI installs one -- but "the CLI was installed" and "the check ran" are two
different facts, and nothing asserted the second. It now treats a skip as
FATAL whenever `CI` is set (`SMOKE_LOADABLE_STRICT=0` opts out, `=1` demands
the real check locally), so a broken install step or a `WANT_VERSION` that
drifts from the version `Checks.yml` downloads fails loudly. The same class of
bug shipped fleet-wide in the smoke-test rollout: the reusable workflow's skip
gate matched `exclude_archs` by SUBSTRING, so `windows_amd64_mingw` also
matched `windows_amd64` and every Windows smoke job reported success without
downloading an artifact. Five repos merged green before a *different* bug made
Linux and macOS fail while Windows "passed". When part of a matrix fails, ask
why the rest passed -- an implausible pass is a lead, not a relief.

**DuckDB versions ITSELF from `git describe --tags` inside `duckdb/`.**
`actions/checkout` does not fetch submodule tags, so without an explicit
`git -C duckdb fetch --tags` the build falls back to a dummy `v0.0.1` and
stamps the artifact for a DuckDB that does not exist. Verified:

```
with tags:    v1.5.5-0-gd8cdaa33fd
without tags: fatal: No names found, cannot describe anything.
```

The Checks workflow now fetches them. Release artifacts were never affected —
the distribution pipeline checks DuckDB out properly.

**DuckDB 2.0 does NOT version itself from `git describe` (found 2026-11-21).**
Its CMake reads `DUCKDB_VERSION` (env) or `OVERRIDE_GIT_DESCRIBE`; with
neither it builds `v2.0.0-devN` and stamps the artifact with the commit hash
(`8d78114e90` instead of `v2.0.1`), even with the submodule exactly on the
tag. `make check_stamp` caught it on the first local 2.0.1 build.
extension-ci-tools' distribution workflow sets `DUCKDB_VERSION`; a plain
`make` did not, so the Makefile now derives it from `git describe --tags
--exact-match` in `duckdb/` -- which is why the tag fetch above still matters.

**DuckDB 2.0's async COPY writer does not bound memory for a slow sink
(found 2026-11-21, root-caused 2026-11-22).** 2.0 routes COPY output through
`AsyncFileWriter` (`async_threads`, default 128). Against Drive/Graph, where a
write is an HTTP round trip, peak RSS grows with the file: 124 MiB -> ~240 MiB,
373 MiB -> 470-840 MiB, while `upload_buffer_peak_bytes` stays one chunk.

It is core, not us -- proven, not inferred:
- **No extension needed.** Stock v2.0.1 CLI, `COPY ... TO '/dev/stdout'`
  drained by a reader that sleeps 5 ms per 256 KiB: 373 MiB of output peaks at
  433 MiB RSS (379 MiB with `threads=1`, 42 MiB with `async_threads=0`; v1.5.6:
  29 MiB). The script is in the upstream-issue draft (`.crew/`).
- **Our heap is flat.** heaptrack sees every allocation the extension makes
  (system malloc): 34 MB peak while RSS was 310 MB.
- **The growth is DuckDB's own allocator.** The binary statically links its
  bundled jemalloc (`duckdb_je_malloc`), which heaptrack and `LD_PRELOAD`
  cannot see. So `LD_PRELOAD` jemalloc/tcmalloc, `MALLOC_ARENA_MAX=1` and
  `MALLOC_MMAP_THRESHOLD_` change nothing, and that is not evidence about us.
  It is live, not retained: `allocator_background_threads` and
  `allocator_flush_threshold='8MB'` move it by <15%. Thread stacks: ~1 MiB.
- **Why it is unbounded.** The backlog budget (`ManagedAsyncMemoryGovernor`,
  async_memory_governor.cpp:16) is `min(64 MiB * threads, memory_limit / 8)`
  per writer -- ~1.5 GiB at 24 threads, more than the file -- and a SEQUENTIAL
  target drains one request at a time, so the queue fills at producer speed.
  Even at `threads=1` RSS exceeds the nominal 64 MiB, so core's accounting
  understates what the queue holds; not pinned down further.
- **Our API use is right.** `GetWriteMode` (SEQUENTIAL), `OnDiskFile`,
  `CanSeek` are truthful; changing them cannot move the bound. No 2.0 FileSystem
  hook opts a filesystem out; `TryGetNetworkThroughput` is read-side only.

Decision: document `SET async_threads = 0` in the README, run the memory e2e
tests with it (they test the extension, not core), report upstream (draft in
`.crew/upstream-duckdb-async-copy-memory.md`). For failure-path tests: a COPY
that errors early may have handed the extension NOTHING yet (non-local targets
wait for 8 MiB before the first drain) -- the failing-query test produces
~108 MB first. Not caught for weeks because e2e had only ever run on 1.5.6.

The investigation also found one real defect of ours, separate from the
growth: the upload PUT used httplib's (pointer, length) overload, which copies
the whole chunk into `req.body` -- a second 16 MiB per chunk that
`upload_buffer_peak_bytes` never saw, under a comment claiming the opposite. It
now streams from the buffer through a content provider. Transient (one chunk at
peak), so it never explained the growth. duckdb-sharepoint's upload path
writes from its buffer directly and had no such copy.

**DuckDB 2.0 renamed its CLI release assets.** `duckdb_cli-linux-amd64.zip`
(1.x) is `duckdb-cli-linux-amd64.tar.gz` from 2.0 on (Windows: `.zip`; macOS
per-arch, no universal), and the old names 404. `scripts/smoke_test.py`
picks the table by major version; Checks.yml downloads the tarball.

**A new .cpp must include `<cstdint>` itself, even if its header does.** The
musl gate caught `gdrive_trace.cpp` in 3 seconds of CI: the TU named `uint64_t`
and glibc supplied it transitively where musl does not, and linux_amd64_musl
is a DuckDB distribution target (opt-in on 1.5/2.0). `make check_cstdint` exists for exactly this and is worth running
before pushing a new source file.

**`fopen(path, "we")` is glibc-only.** The `e` (O_CLOEXEC) mode extension is
not standard C and is undefined behaviour on MSVC's CRT. This repo ships to
glibc, musl, macOS and Windows, so plain `"w"` it is.

**The two retry branches were not symmetric.** The old retry loop's
transport-failure path had a careful idempotency gate — a retried POST
`files.create` manufactures an R-4 duplicate — but the HTTP-error path (5xx,
429) had none until 2026-08-01. A 5xx is exactly as ambiguous as a dropped
connection. It bit hardest on FOLDER creation, which unlike file creation
reserved no id via `files.generateIds` and so could not recognise its own retry.

*2026-11-13: every write is retry-safe now, folders included.* Spiked live
first: Drive DOES accept a supplied id on a folder `files.create` (mimeType
folder, no media part), and the repeat answers `409` with `errors[0].reason
"fileIdInUse"` -- byte-identical to the file case and to a resumable session's
final chunk, whose session also accepts `id` in its initiation metadata and
publishes under it (nothing exists under the id before the final chunk: 404).
The same `409` comes back for the reserved id under a DIFFERENT name, so the
409 policy is STRICT (user decision): it is adopted as "our earlier attempt
landed" ONLY when an earlier attempt of the same call went unanswered
(`DriveResponse::had_ambiguous_attempt`, from `AttemptLog`: a re-sent
transport failure or 5xx -- not a 429, not a connection that never opened) AND `files.get` on the id shows
our name and kind. A 409 `fileIdInUse` with no unanswered attempt is
`CreateOutcome::ID_IN_USE`: a loud error naming the id, because a foreign use
of a reserved id is a bug or a concurrent writer. A
never-issued id is `400 fileIdNotUsable`. A repeated move PATCH (name +
addParents + removeParents) and a repeated `{trashed:true}` both answer 200
with the same state, and a repeated content PATCH just adds a revision. So the
rule is `IsRetrySafe(WriteKind, has_reserved_id)` per call site, not
`IsIdempotent(verb)`; a write into a new subtree reserves the chain AND the
file with ONE `generateIds?count=N` (counted as `generate_ids`, no longer as
`files_get`); and a create that cannot reserve an id is refused (fail closed)
-- it used to be sent unreserved. No lost-reply hook exists to prove the
recovery end to end (D-1); `e2e/tests/test_idempotent_create.py` pins Drive's
side and Catch2 pins `InterpretCreateReply` on the captured 409 body.

**Read-time stale-id recovery is not "strictly better" than validating at
open**, whatever the old comment said. It covers more (a file deleted *after*
the handle opened), but DuckDB is told the file size at open and no read-time
mechanism can retract a number already reported, so a different-length
replacement reads short. It converts a hard failure into a bounded read.

**DuckLake has no local data-file cache of its own** (checked at `d8a1881e`).
`duckdb_settings()` returns retry and inlining knobs and nothing about caching
data files; the relevant control is DuckDB core's
`enable_external_file_cache`, which is IN MEMORY and therefore does nothing for
the cold-process workload that matters on Drive (measured: every delta inside
the noise, on all three backends). `duckdb-diskcache` is a separate extension.
Do not cite a DuckLake cache setting from memory — enumerate it.

**A benchmark needs its cloud logins checked first.** `gcloud` and `aws`
sessions both expired mid-session during the 2026-08-01 measurements, one of
them between creating a bucket and uploading to it. `make bench` fails loudly
on a missing leg, which is right, but the reauth is interactive and cannot be
done from a script.

**Real-world drill, 2026-08-02 — what live use broke that unit tests did not.**
Six defects, every one of them silent or a wrong answer rather than an error.
The pattern worth remembering: *`FileExists` returning false is not proof of
absence.* `GDriveFileSystem::FileExists` deliberately answers false when no
secret is configured, because DuckDB core probes speculatively during
replacement-scan binding (`bind_basetableref.cpp`) and during direct file reads
(`direct_file_reader.cpp`) and would break if it threw. That leniency is right
for core and wrong as a user-facing contract: `file_size` and `remove_file`
built "does not exist" on top of it and reported an unconfigured extension as a
missing file. They now confirm absence with an explicit
`FILE_FLAGS_NULL_IF_NOT_EXISTS` open, which the gdrive `OpenFile` had also been
ignoring outright.

Also: writing under a path whose parent is a FILE used to create a same-named
FOLDER beside it — the extension manufacturing the exact R-4 duplicate it
refuses to create elsewhere, and making the original file unreadable. And
`glob` returned folders for a literal path, though the listing branch filtered
them; local `glob` of a directory returns zero rows, which is the parity to
match.

**Cost assertions belong in their own test file.** The mkdir depth-invariance
check lived in `gdrive_write.test` and started failing the moment an unrelated
fix changed how DuckDB probes a COPY target — the property was fine, the shared
scratch state was not. It is now `gdrive_mkdir_cost.test.template`, which
touches its own subtrees and nothing else. Note also that anything appended to
`gdrive_write.test.template` must go BEFORE the service-account section: that
block drops the delegated-user secret and runs as an identity with no Drive
storage quota, so a write after it cannot succeed.

**Concurrent directory creation duplicates too, not just files.** Three
parallel `COPY` calls into one new subtree produced three copies of the
top-level folder, and every writer reported success. `OpenFile`'s mkdir walk
now adopts a folder another writer created if its second listing sees one,
which narrows the window; it cannot close it, because Drive has no atomic
create-if-absent. A create-then-reconcile (delete the losing duplicates) was
considered and rejected: another writer may already have written into the one
you would delete. Documented as a limitation instead.

**A live test must not assert on the whole CI drive.** `test_harness.py`
snapshotted every child of `/scratch` and required the set to be unchanged
across a create-and-delete. That is not a property of teardown; it is a
property of nobody else being busy, and the Drive is shared by CI, the nightly
sweep and any developer running the live suite. It went red in CI on
2026-08-02 while a local drill happened to be writing scratch folders. Assert
about the object the test itself created.

The same trap, one level less visible, in a COST bound (2026-11-13):
`test_since_token_cost_is_bounded_by_folders_not_files` asserted
`files_get < 12` for a `gdrive_changes` call since a token -- but the changes
feed is per IDENTITY, so every concurrent writer's changes are in the window
and each costs a parent walk. It got exactly 12. A fixed bound over a feed is
a bound on other people's activity. The test now reads the same window raw
(before and after the call, merged), computes the folders above everything
that is not its own, and asserts `files_get <= 1 + that`; listings, which
foreign changes never cause, keep a fixed bound.

**Handles hold a token SOURCE, never a token (2026-10-14).** A handle used
to capture `access_token` at open, so a scan or an `ATTACH` living past the
~1 h token lifetime failed mid-way with 401. `GDriveAuthContext::tokens` is now
a `GDriveTokenSource` (ported from duckdb-sharepoint): every request asks it
for a token, it re-mints a minute before expiry, and a 401 gets ONE
`Token(rejected)` and one re-send (safe for POST too: a 401 is decided before
Drive applies anything; the re-send is outside the five attempts). Since the
move to datazoo-http the store behind it is `datazoo::oauth2::TokenStore`: one
request at a time per cache key, and a newer token is reused if another thread
already replaced the rejected one. N threads rejected at once mint once; that
race is proven only by the library's tests: no live test can force it, because DuckDB makes the first request of every query (bind, glob
listing) single-threaded, so the refresh lands before any worker starts. A
failed mint is remembered for 30 s and rethrown, so a revoked credential does
not cost one token POST per Drive request. `auth_refresh` and `token_request` in
`gdrive_stats()` are the live proof. `gdrive_debug_token_max_age_seconds` is
validated where it is read: negative is an error, and 1..60 is clamped to 61,
because with a 60 s refresh margin any smaller cap makes every token stale on
arrival -- one token request per Drive request.

Credential material vs. cache identity: the token source must sign as the
principal its identity was stamped from, because the path and block caches are
keyed on that identity. So service_account parses `KEY_FILE` at RESOLUTION and
the source keeps the parsed key, as credential_chain keeps its parsed ADC
document. It used to re-read the file at mint time, which after an in-place
key swap would mint the NEW principal's token under the OLD identity. The
trade-off, accepted knowingly: the private key stays in process memory for as
long as a handle holds the source (REQ-NF-03 forbids disk and error text, not
memory -- the secret itself is in memory anyway), every resolution reads the
key file once, and a live handle never picks up a rotated key or a re-run
`gcloud auth application-default login` -- the next open does, under its new
stamp.

Two testing lessons: (1) a token aged out by
`gdrive_debug_token_max_age_seconds` is still VALID at Google, so a
captured-token regression passes any "the read succeeded" check -- assert
`token_request >= 1` instead (verified: a handle that captures its token at
open gives 0); (2) the cheapest real 401 is a pasted garbage `ACCESS_TOKEN`
beside a valid refresh token -- Drive rejects it exactly as it rejects an
expired one.

**Streaming writes ride on Drive's resumable protocol (2026-10-14).** A write
handle holds one chunk (`gdrive_upload_chunk_bytes`); past that it opens a
resumable session and PUTs chunks as they fill (HLD section 7). Verified
live: a non-final chunk may say `bytes a-b/*`, but must be a 256-KiB multiple
(else 400 even with `/*`); `308` + `Range: bytes=0-N` acknowledges, and a
`308` with NO `Range` means "nothing yet"; nothing is visible in the folder
until the final chunk, and an overwritten file keeps its old content until
then; `DELETE` on the session URI cancels it (`499`); a status query after a
lost final reply answers `200` + the file. Chunk PUTs carry no bearer -- the
session URI is the credential -- so do not "fix" that. Two DuckDB facts that
shape the tests: a FileHandle destructor never calls `Close()` (so cancelling
an open session in `~GDriveFileHandleImpl` is what makes a failed `COPY`
publish nothing), and a failed `COPY` itself `TryRemoveFile`s every file it
created -- with `USE_TMP_FILE false` that is the real target, so an
overwrite that fails mid-stream deletes the old file exactly as on local
disk; with the default tmp-file staging the old file survives.

**Drive drops a file-level grant that does not exceed an inherited one
(2026-11-07).** `permissions.create` of `reader` or `writer` on a file, for
someone who already inherits `writer` from the folder, answers 200 -- and the
permission's `permissionDetails` still list only the inherited writer. Nothing
records the file-level grant, so `gdrive_permissions` says `inherited`, which is
what Drive will act on. Only a grant ABOVE the inherited role shows up as a
direct detail (the owner: `[writer inherited, owner direct]`). Pinned in
`e2e/tests/test_permissions.py`. A `link` row (type `anyone`) is not tested
live: it would make a file public, so its mapping is covered by the captured
bodies in `test/cpp/test_rows.cpp` only.

**Drive's changes feed is per drive and lags (2026-11-07).** `changes.list`
reports every file the identity can see, not a folder's, so `gdrive_changes`
places each change by walking parents (`ChangeScope`, pure, one `files.get`
per folder at most). A change outside the folder is emitted as a path-less
`delete`, deliberately: it may be a move OUT, which a mirror must drop. And a
file uploaded seconds ago is often not in the feed yet (3 s was not enough),
so anything asserting on changes SINCE a token polls, in
`e2e/tests/test_changes.py`, never in SQLLogicTest. An unknown token answers
`400 Invalid Value` on `pageToken`.

**Crew review + exploratory testing, 2026-11-07 -- what they found that the
suites did not.** Every live suite was green; independent reviewers and three
testers acting as users found seven data-loss or wrong-answer bugs. The
lessons:

- *A path alias is a deletion hazard.* COPY stages at `dir/tmp_<name>` and, on
  failure, `TryRemoveFile`s what it "created" (v1.5.6: the global state's
  destructor; 2.0: `copy_output_lifecycle.cpp`). A browser address's tmp path
  maps to the SAME file id, so the cleanup trashed the user's file.
  `GDriveFileSystem::TryRemoveFile` is a no-op for addresses. Test the FAILURE
  path of every write form, not just success.
- *Drive's `name='...'` query is case-insensitive*, Drive's names are not:
  writing `report.csv` replaced `Report.csv`. Name matches are filtered to the
  exact name client-side.
- *Drive accepts writes that destroy*: `files.update` with bytes onto a folder
  (discarded) or a native Sheet (content gone), a move onto a Sheet (trashed).
  `RefuseReplacing` gates every write and move.
- *Translating a URL must keep everything that changes its meaning*: dropping
  `?version=` turned `remove_file(<address>?version=...)` into removing the
  current file.
- *The changes feed reports a folder, not its children*, when the folder is
  renamed or moved; and it is per drive, so "outside the folder" is every
  other change the identity can see. `gdrive_changes` expands folder events
  and makes out-of-folder deletes opt-in (`outside := true`).
- *Empty is not "nothing"*: a literal path that names nothing must error, or a
  permissions audit with a typo reports "nothing shared".
- Native Docs/Sheets report `size: 1024` whatever their content.

**A delete from the changes feed is confirmed first (2026-11-13).** One CI
run of `test_a_mirror_that_follows_the_feed_equals_the_folder` lost `c.csv`
from the mirror although its id was in the polled rows -- in the same run in
which a raw `changes.list` read missed an id `gdrive_changes` had just seen,
i.e. the feed is served by replicas that lag each other. The suspected path:
a LIVE in-folder file arrives as `removed`, without a file record, or without
`parents`, becomes a path-less `delete`, and once the mirror moves past the
token it is never seen again. A 26-round live investigation (~3,800 feed
entries, both identities) could NOT reproduce it -- the feed was current that
day. Fix: such an entry gets ONE `files.get` (FileRowFields, counted as
`files_get`) before it may become a delete; Drive placing it under the folder
makes it an upsert (a folder brings its subtree), a 404 keeps the delete. The
decision is pure (`DecideChange` in `gdrive_change_scope.cpp`, whole table in
Catch2). **Cost rule, exactly: +1 `files_get` per removed / no-file entry in
the window, in both modes; +1 per parents-less entry ONLY with `outside :=
true`.** Without `outside`, a parents-less entry emits nothing and is not
looked up (user decision): those are typically shared-with-me items and must
not cost a call per change. Entries WITH parents are placed as before at no
extra cost. `e2e/tests/test_changes_cost.py` pins that between a floor (one
`files_get` per path-less delete row, which only a confirm produces without
`outside`) and a ceiling computed from the raw feed (one per removed entry +
foreign folders), with 8 permanent deletes and 8 uploads in the window. An exact "+1
per delete" read off a token split was tried first and does not work: in 24
samples (4 splits) our entries never sat between the tokens taken just
before and just after the writes -- a feed position is not ordered with the
write's reply. Do not build a cost test on token splits. A `removed` entry
that `files.get` shows alive OUTSIDE the
folder stays a delete even without `outside := true` -- that is what a move
out looks like. This narrows the window, it does not close it: a lagging
`files.get` can be wrong too (and could even keep a ghost of a just-deleted
file alive in a mirror), so the README tells mirrors that must never lose a
file to re-list now and then. Captured bodies: `test/cpp/testdata/
changes_feed.json` and `drive_errors.json` `not_found_deleted_get`.

**Drive locks guard bytes, not names (2026-11-13).** A content restriction
(`contentRestrictions: [{readOnly: true, reason}]` via files.update -- the
UI's *Lock*) makes Drive refuse a content write with `403
contentRestrictionViolation`, but NOT the move-and-trash that COPY's default
tmp-file staging ends in: a COPY over a locked file reported success. So the
metadata mask (`FileFieldsMask`) asks for `contentRestrictions(readOnly)` and
`RefuseReplacing` refuses a locked target. Drive drops the whole array on
unlock rather than sending `readOnly: false`. A service account sees the
restricting user's display name only ("jr", not the full name), no address.
The live test's locked file is made by `materialise.py` in the run's scratch
folder (the extension cannot set a lock); a lock does not stop deleting the
folder.

`.crew/` holds the crew runs (git-ignored). `helpers.drop_scratch` only
accepts `run-*` names -- exploratory testers need their own cleanup.

**Sheets by range (2026-11-13) -- what the Sheets API taught.** (1) A CSV
uploaded with a Sheet as target mime gets ONE tab named after the FILE, not
`Sheet1` -- `Drive.upload_sheet` renames it, so tests can say `Sheet1!A1`.
(2) The Sheets API is a OnePlatform API: error bodies have `status` and
`details[]` but NO `errors[]`, so `errors[0].reason` is empty for every Sheets
error and classification must go by `details[].reason` or the status. A tab
that does not exist is `400 "Unable to parse range: 'X'!A1"`, not 404. (3) A
spreadsheet's first tab has `sheetId` 0, and proto3 OMITS it from the JSON;
read a missing `sheetId` as 0. (4) **A failed COPY on v1.5.6 TRASHED the
Sheet it was writing into** -- verified red: `CopyToFunctionGlobalState`'s
destructor calls `TryRemoveFile` on `op.file_path`, pushed into
`created_files` before `copy_to_initialize_global` ever runs, so an in-place
writer's target counts as "created". `TryRemoveFile` now never removes a native
Google file. (Since 2026-11-13 FORMAT sheet_range CAN create one -- a missing
Sheet -- and that one is deliberately left in place on a failure too, named in
the error, so the rule still holds: no cleanup removes a native file.) 2.0's
`CopyOutputLifecycle` preserves a target that existed before the COPY, so it
was 1.5.6 only -- but `duckdb-sharepoint`'s `excel_range` has the same shape
and no guard: check it there. (5) `updateCells` with a `range` and NO `rows`
clears exactly the fields its mask names -- `userEnteredValue` clears values
and formulas and leaves formats, which is what OVERWRITE wants, inside the same
atomic batch as the write. (6) `stringValue` in `userEnteredValue` is never
parsed, which is RAW semantics without `values.update`; dates therefore go as
`numberValue` serials plus a `repeatCell` number format, or they read back as
numbers. (7) Grid growth uses `updateSheetProperties` (set rowCount), not
`appendDimension`: it is idempotent, so an OVERWRITE batch can be retried.

**Creating a native Sheet (2026-11-13) -- Drive will not reserve its id.**
Spiked live before building `COPY … (FORMAT sheet_range)` into a missing
Sheet: (a) a metadata-only `files.create` with a `generateIds` id and
`mimeType` spreadsheet answers **403 `generatedIdNotSupported`**, "Generated
IDs are not supported for Docs Editors formats" -- no media part does not
help; (b) `spreadsheets.create` rejects a supplied id too ("The id is
invalid", or with a Drive-reserved one "The id is for a different type of
document"). `e2e/helpers/drive.py`'s `upload_native` had recorded the same 403
for a CSV conversion since 2026-10-16, but nothing here did, and the first
plan assumed the reserved-id path would work. So this one create is NOT
retry-safe by id: `GDriveClient::CreateNative` sends it ONCE
(retry_non_idempotent=false) with `appProperties: {gdrive_create: <nonce>}`,
and on a transport failure / 5xx does one `files.list` for the nonce
(`NonceLookupQuery`, counted as files_list): one hit adopted, none = "may not
have been created; nothing was retried; it is safe to re-run", several = an
error naming them (pure: `InterpretNonceCreateReply`, `DecideNonceLookup`).
The residual risk is real and UNPROVEN: if Drive's listing lags a create that
did land, the lookup misses it and a re-run duplicates. No lost-reply hook
exists to test it (D-1). Also verified: the new Sheet is visible to the
Sheets API at once (`spreadsheets.get` 1.3 s after, 200; a `batchUpdate`
straight after, 200 -- no 404 retry needed); its one tab is `sheetId` 0,
"Sheet1" in en_GB, 1000 x 26 -- the title is locale-dependent, so it is never
read, only renamed (`SheetSetTabRequest`) in the first batch, which is
idempotent (repeat answers 200). A tab title over 100 characters is a
reliable `400` ("cannot be greater than 100 characters") -- that is how the
e2e failure-after-create test fails a write on purpose. The create runs in
finalize, after `ValidateNewSheetWrite`, and the mkdir walk is shared with
`OpenFile` as `GDriveFileSystem::PrepareWriteTarget` (folders still reserve
ids in one `generateIds`; the Sheet adds none). Two writers creating one new
Sheet at the same moment can both create it, exactly as with folders.

**The community v1.5.6 binary lagged a whole release and every check said
fine (found 2026-11-08).** community-extensions builds only DuckDB 2.0 on
merge; v1.5.6 needs a maintainer to dispatch `build.yml`. Nobody did for
v2026.10.18, so `INSTALL gdrive` on stable DuckDB served v2026.09.26 for three
weeks, while RELEASE.md's "done" check, an HTTP 200 on the file, passed,
because a stale binary is still a file. Check the STAMP of both lines after a
bump. Asking for the v1.5.6 build in the bump PR's description got it run at
merge for v2026.11.08. Same release, second trap: the upstream descriptor
had been edited upstream (a workload-identity paragraph), and copying our
staged file over would have silently reverted it. Diff against upstream
before copying.

**Releasing:** follow `docs/RELEASE.md`. The community-extensions repo builds
from a tagged commit and runs none of our live tests, so whatever is broken
at tag time ships.

### A name listing that lags makes duplicates (2026-11-20)

`ListByName` (`files.list` with `name=`) is eventually consistent: a file
created seconds ago can be missing from it. A write that looks a name up,
finds nothing and creates will then make a SECOND file if the same name was
created moments earlier -- reserved ids do not help, they protect one create's
retries, not two creates. heron-escurel (a Shared Drive) wrote a new
`skills/agent.md` twice ~3 s apart and got two identical files; the path was
ambiguous and the gateway stopped booting. CI's My Drive folder did not lag in
12/12 back-to-back pairs, so the race is real but not reproducible on demand.

Two defences (`gdrive_duplicates.*`): `RecentCreates` remembers what this
process created, and `PrepareWriteTarget` asks for that file by id (files.get,
strongly consistent) instead of listing -- cost-neutral, one call replaces
another; and a WRITE to a name shared only by byte-identical files (md5 + size)
keeps the oldest and trashes the rest (`gdrive_heal_identical_duplicates`,
default on; always trash, never delete). Reads never heal. Live tests:
`e2e/tests/test_duplicate_names.py`.

## Credential hygiene

`make check_credentials` (also a CI job) fails on tracked files matching
Google key-file patterns and on PEM private-key content in tracked files.
`.gitignore` only protects people who never ran `git add -f`.

Tokens live in memory or DuckDB secrets, are never written to disk by this
extension, and never appear in error text — there are tests asserting the
last part specifically (REQ-NF-03).

## Sibling contract with duckdb-sharepoint

`../duckdb-sharepoint` is the same extension over Microsoft Graph. Two things
are shared and must stay in step:
- `src/gdrive_vfs_functions.cpp` (write_blob / remove_file / move_file /
  file_size) is registered by BOTH extensions with `IGNORE_ON_CONFLICT`, so
  whichever loads first provides it. Keep it identical to sharepoint's copy up
  to the names: `scripts/check_vfs_parity.sh [../duckdb-sharepoint]`.
- CI, pin and artifact gates, the e2e harness shape and the scenario matrix
  (`e2e/tests/test_scenario_matrix.py`) are deliberately parallel; a fix found
  in one repo is checked in the other (see `docs/exploratory-testing.md`).
