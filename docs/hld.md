# HLD — `duckdb-gdrive`

**Status:** Draft. Companion to `brd.md`.
**Date:** 2026-07-26
**Target:** DuckDB v1.5.x

---

## 1. Architecture

DuckDB routes every file access through a virtual filesystem. Extensions add
schemes by subclassing `duckdb::FileSystem` and registering the subclass; the
core then dispatches any path that subclass claims.

`duckdb-gdrive` is one such subclass — `GDriveFileSystem`, claiming
`gdrive://` — translating DuckDB's byte-oriented, path-addressed calls into
Google Drive API v3 calls, which are fileId-addressed and HTTP-ranged.

Everything layered on DuckDB's filesystem inherits the scheme without knowing
it exists: `read_parquet`, `read_csv`, `COPY`, `glob`, and table formats such
as DuckLake whose data files and cleanup routines go through the same
interface. (`ATTACH` of a DuckLake works for the same reason. `ATTACH` of a
DuckDB *database file* does not: DuckDB opens those through a path that never
reaches the virtual filesystem. This document said "`ATTACH`" unqualified
until it was tested.) That inheritance is the reason to implement at this layer
rather than inside any single consumer.

```
  read_parquet('gdrive://Finance/2026/actuals.parquet')
            │
            ▼
  duckdb::FileSystem::CanHandleFile("gdrive://…")  ──► GDriveFileSystem
            │
   ┌────────┴──────────┬─────────────────┬──────────────────┐
   ▼                   ▼                 ▼                  ▼
 PathResolver      RangeReader       Uploader          SecretProvider
 (path→fileId,     (GET alt=media,   (resumable        (CREATE SECRET
  cached)           Range: bytes=)    upload)           TYPE gdrive)
   │                   │                 │                  │
   └───────────────────┴────────┬────────┴──────────────────┘
                                ▼
                     Google Drive API v3 (HTTPS)
```

---

## 2. The extension point

From `duckdb/src/include/duckdb/common/file_system.hpp`:

```cpp
DUCKDB_API virtual void RegisterSubSystem(unique_ptr<FileSystem> sub_fs);   // :267
DUCKDB_API virtual bool CanHandleFile(const string &fpath);                 // :281
DUCKDB_API virtual vector<OpenFileInfo> Glob(const string &path, ...);      // :258
```

Registration happens once, in the extension's load entrypoint:

```cpp
db.GetFileSystem().RegisterSubSystem(make_uniq<GDriveFileSystem>());
```

---

## 3. Method mapping

The interface obligation is larger than the happy path suggests:

| DuckDB method | Drive API | Notes |
|---|---|---|
| `CanHandleFile(path)` | — | `path.starts_with("gdrive://")` |
| `OpenFile(path, flags)` | `files.get` (metadata) | Resolves path→fileId; caches size, `modifiedTime`, `headRevisionId`, `mimeType` on the handle |
| `Read(h, buf, n, location)` | `files.get?alt=media` + `Range: bytes=…` | **The hot path.** Drive honours HTTP Range |
| `Read(h, buf, n)` | as above | Sequential; handle tracks the pointer |
| `Write(h, buf, n)` | resumable-session chunk `PUT`s once the file outgrows one chunk | At most one chunk in memory; Drive publishes the file only on the final chunk (§7) |
| `Write(h, buf, n, location)` | — | **`NotImplementedException`.** Drive cannot write at an offset; failing loudly beats corrupting silently |
| `GetFileSize(h)` | cached from `OpenFile` | |
| `GetLastModifiedTime(h)` | cached | `modifiedTime` |
| `GetVersionTag(h)` | `headRevisionId` | Core documents this as the cache-invalidation tag used by the HTTP filesystem's caching layer. Drive's revision id fits exactly, so caching integrates properly instead of being bolted on |
| `FileExists(path)` | `files.list` name query | Via resolver |
| `ListFiles(dir, cb)` | `files.list?q='<parentId>' in parents` | Paginated |
| `Glob(path)` | `files.list` + local pattern match | Needed for `gdrive://folder/*.parquet` |
| `RemoveFile(path)` | `files.delete` or trash | See §8 |
| `MoveFile(src, dst)` | `files.update` (parents/name) | Core notes the storage manager relies on rename atomicity; Drive does not guarantee it — **document the limitation** |
| `CreateDirectory` / `DirectoryExists` / `RemoveDirectory` | `files.create` with folder mimeType | Drive folders are files with a folder mimeType |
| `Truncate`, `Trim` | — | `NotImplementedException` |
| `GetName()` | — | `"GDriveFileSystem"` |

**Design consequence:** the read path is genuinely well matched — ranged GETs
over effectively immutable blobs. The write path is not, and the honest answer
is a restricted one (§7).

---

## 4. Path model and the resolver

This is the core problem. Drive has **no path addressing**;
`gdrive://Finance/2026/actuals.parquet` must be walked into a fileId:

```
root (or Shared Drive id)
  └─ files.list?q="'<root>' in parents and name='Finance'"        → folderId₁
      └─ files.list?q="'<folderId₁>' in parents and name='2026'"  → folderId₂
          └─ files.list?q="'<folderId₂>' in parents and name='actuals.parquet'" → fileId
```

Three round trips before a single byte is read. This is risk R-1 and the most
likely thing to sink the project.

**Mitigations, in order:**

1. **Per-connection resolver cache** keyed on path prefix, so sibling files in
   a folder cost one lookup for the folder rather than one per file.
2. **Direct-fileId form** — `gdrive://id:<fileId>` bypasses resolution
   entirely. Cheap to implement, and the form generated or stored queries
   should use.
3. **Root binding in the secret**, so paths resolve relative to a configured
   folder or Shared Drive rather than the account root.

**Name collisions (R-4).** Drive permits duplicate names in one folder. The
rule: **more than one match is an error**, naming both file ids and suggesting
the `id:` form. Silently choosing one would make query results depend on
Drive's internal ordering.

---

## 5. Authentication

**Most of this is already built.** The `erpl-web` extension contains a
complete, provider-agnostic OAuth2 client — written for SAP, then generalised
to Microsoft Entra. Google is the third provider, and the generalisation hooks
it needs already exist.

### 5.1 What moves into the library, unchanged

These are lifted into `datazoo-oauth2` (§5.4) with no logic changes. Source
paths are their current homes in `erpl-web`.

| Component | Current home | Provides |
|---|---|---|
| `OAuth2Config` | `oauth2_types.hpp` | grant type, client id/secret, scope, redirect URI, **and `custom_auth_url` / `custom_token_url` overrides** — the hook added so a non-SAP provider could be plugged in |
| `OAuth2Tokens` | `oauth2_types.hpp` | access/refresh tokens, `IsExpired()`, `NeedsRefresh()`, `CalculateExpiresAfter()` |
| `OAuth2Utils` | `oauth2_types.hpp` | PKCE `GenerateCodeVerifier()` / `GenerateCodeChallenge()` — RFC 7636, no provider specifics |
| `OAuth2FlowV2` | `oauth2_flow_v2.hpp` | the whole authorization-code flow: build URL → browser → exchange code → parse token response |
| `OAuth2Server` | `oauth2_server.hpp` | loopback HTTP server catching the redirect; `StartAndWaitForCode(expected_state, port)` |
| `OAuth2Browser` | `oauth2_browser.hpp` | cross-platform browser launch (Windows/macOS/Linux) + free-port discovery |
| `OAuth2CallbackHandler` | `oauth2_callback_handler.hpp` | state/CSRF validation, timeout, error surfacing |
| HTTP client | `http_client.hpp` | shared client, including timeout tuning already learned against identity endpoints |

Between them these cover RFC 6749 authorization-code and RFC 7636 PKCE end to
end. Google requires exactly that flow, so the interactive path is close to
configuration rather than implementation.

### 5.2 What moves after generalisation

The Microsoft Entra secret (`microsoft_entra_secret.hpp`) is the template, but
it is Entra-shaped and must be generalised on the way in (§5.4):

- **Three creation providers** on one secret type — `client_credentials`,
  `config` (paste pre-obtained tokens), `authorization_code` (interactive).
  This maps one-to-one onto REQ-F-05.

  > **Shipped after all.** This note used to say `authorization_code` had been
  > withdrawn and was not registered. It landed in v2026.08.01 and is
  > documented in the README; `client_credentials` is the provider that does
  > not exist here, replaced by `credential_chain` (D-10) and
  > `service_account`.
- **`MicrosoftEntraTokenManager` → `OAuth2SecretTokenManager`** in the library,
  with the Entra token URL and client-credentials shape lifted out as inputs.
  The valuable part: `GetToken(context, secret)` returns a usable token,
  refreshing transparently when expired and writing the new tokens back into
  the secret. This is the difference between OAuth that works once and OAuth
  that keeps working, and it is the single highest-value thing to extract.
  Each extension then registers its own concrete secret type on top.
- **`RedactCommonKeys`** — keeps tokens out of `duckdb_secrets()` output,
  satisfying REQ-NF-03 by construction rather than by discipline.

Resulting shape:

```sql
-- This works as of v2026.08.01. See the README for the redirect-URI setup.
-- interactive: browser flow, refresh token stored in the secret
CREATE SECRET gdrive_user (
    TYPE gdrive, PROVIDER authorization_code,
    CLIENT_ID '…', CLIENT_SECRET '…',
    DRIVE_SCOPE 'https://www.googleapis.com/auth/drive.readonly'
);

-- unattended: service account
CREATE SECRET gdrive_sa (
    TYPE gdrive, PROVIDER service_account,
    KEY_FILE '/etc/creds/sa.json',
    DRIVE_SCOPE 'https://www.googleapis.com/auth/drive.readonly'
);
```

### 5.3 Genuinely new work

1. **Endpoints** — `https://accounts.google.com/o/oauth2/v2/auth` and
   `https://oauth2.googleapis.com/token`, set through the existing
   `custom_auth_url` / `custom_token_url` fields. Effectively free.

2. **`access_type=offline` + `prompt=consent`** — Google will not issue a
   refresh token without them. `BuildAuthorizationUrl` currently composes a
   fixed parameter set, so this needs a small extra-parameters hook. **It is
   the one change required to shared code**, and it should be made generically
   (a provider-supplied parameter map) rather than by branching on Google.

3. **Service-account JWT flow (RFC 7523)** — the only substantial new
   authentication code. Google's server-to-server flow is not Microsoft's
   client-credentials POST: it signs a JWT assertion with the service
   account's private key and posts it with
   `grant_type=urn:ietf:params:oauth:grant-type:jwt-bearer`. Needs RS256
   signing; `jwt-cpp` is already an established dependency in the in-house
   extension scaffold. Estimate 2–3 days.

4. **Scope strings** — `drive.readonly`, `drive.file`, `drive`; default to the
   narrowest the configuration needs (REQ-NF-04).

### 5.4 `datazoo-oauth2` — the shared library (REQ-A-01/02)

> **Superseded 2026-12.** The library is `datazoo-http` now and sends all requests of this extension, not only the login;
> the classes named below are its old ones and no longer built here. See `docs/design/datazoo-http-move.md`.

The reusable code is **extracted into a standalone library that both
extensions consume**. Vendoring a copy is rejected: it is the cheapest option
on day one and the most expensive by month six, because it silently creates a
second OAuth implementation to fix bugs in twice.

#### Boundary

| In the library | Stays in the consuming extension |
|---|---|
| `OAuth2Config`, `OAuth2Tokens` | endpoint URLs, scope strings |
| PKCE generation (RFC 7636) | secret type name and its providers |
| `OAuth2Flow` — build URL, exchange code, parse response | extra authorization parameters (Google's `access_type`/`prompt`) |
| `OAuth2Server` — loopback redirect catcher | provider-specific grants (Entra client-credentials; Google SA JWT) |
| `OAuth2Browser` — cross-platform launch, port discovery | anything naming a vendor |
| `OAuth2CallbackHandler` — state/CSRF, timeout | |
| `OAuth2SecretTokenManager` — get-token-with-refresh against a DuckDB secret, generalised from `MicrosoftEntraTokenManager` | the concrete secret registration |

REQ-A-03 makes this testable: **grep the library for a vendor name; a hit is a
design failure.**

#### Two deliberate couplings

The library is **not** a general-purpose C++ OAuth client, and pretending
otherwise would over-engineer it:

- It depends on **DuckDB** — `ClientContext`, `KeyValueSecret`, the secret
  manager — because the token manager's whole value is persisting refreshed
  tokens back into a DuckDB secret.
- It depends on DuckDB's **vendored httplib** for the loopback server and
  token requests. Both consumers are DuckDB extensions, so this costs nothing
  and avoids inventing an HTTP abstraction with two implementations.

Stated plainly so nobody later "fixes" it into a generic library with an
injectable transport. Its scope is: *OAuth2 for DuckDB extensions.*

#### Two generalisations required during extraction

The code is provider-agnostic in most places, but not all. Both changes are
behaviour-preserving for `erpl-web`:

1. **Extra authorization parameters.** `BuildAuthorizationUrl` composes a fixed
   set. Google needs `access_type=offline` and `prompt=consent` or it issues no
   refresh token. Add a `map<string,string> extra_auth_params` on the config —
   generic, not a Google branch. Empty for `erpl-web`, so no change in
   behaviour.
2. **Token manager generalisation.** `MicrosoftEntraTokenManager` hard-codes
   Entra's token URL and client-credentials shape. Extract the
   get-token → check-expiry → refresh → write-back-to-secret logic, taking the
   token URL and a refresh-request builder as inputs.

#### Consumption

Git submodule + CMake `add_subdirectory`, matching how `extension-ci-tools` is
already consumed. Each extension **pins the library by commit**, so neither is
forced to upgrade on the other's schedule (R-9).

#### Migration order — non-negotiable

`erpl-web` is a shipping extension. The sequence protects it:

1. Create `datazoo-oauth2`; move the code with **no logic changes**; add the
   library's own tests (REQ-A-04).
2. Point `erpl-web` at the library; delete its copies. **Gate: `erpl-web`'s
   existing OAuth2 suites — `test_datasphere_oauth2_consolidated.cpp` and
   `test_microsoft_entra_auth.cpp` — pass unchanged.** Unchanged is the point:
   if a test needs editing, the extraction was not behaviour-preserving and
   should be reworked, not the test.
3. Only then build the Google provider on top.

Step 2 is the acceptance gate for REQ-A-02, and the extraction is not done
until it is green. Do not start step 3 early to save time — a half-migrated
`erpl-web` is exactly the fork this requirement exists to prevent.

### 5.5 Non-negotiables

Per REQ-NF-03: tokens live in memory or in DuckDB secrets, are never written
to disk by this extension, and never appear in error text. Credential files
must never be committed; CI should fail on any file matching Google's key-file
patterns.

---

## 6. Read path

1. `OpenFile` resolves the path (§4); one `files.get` returns `size`,
   `modifiedTime`, `headRevisionId` and `mimeType`.
2. `Read(h, buf, n, location)` issues `GET files/{id}?alt=media` with
   `Range: bytes=location-(location+n-1)`.
3. `GetVersionTag` returns `headRevisionId`, letting DuckDB's caching layer
   reuse blocks across statements and invalidate correctly when the file
   changes in Drive.

**Native Google formats (REQ-F-07).** When `mimeType` is
`application/vnd.google-apps.*` the file has no bytes and `alt=media` fails.
Use `files.export` with a target type instead (Sheet → `text/csv`,
Doc → `text/plain` or `text/markdown`). Export **does not support Range**, so
the whole export is fetched once and cached on the handle, and `GetFileSize`
reports the exported length rather than `size`, which is absent for native
files. This is a genuine behavioural fork and needs dedicated tests.

---

## 7. Write path

Deliberately restricted:

- sequential `Write` only; positional throws;
- **streamed, in bounded memory** (2026-10-14). The handle holds at most one
  chunk (`gdrive_upload_chunk_bytes`, 16 MiB, a multiple of 256 KiB), in the
  pure `ChunkedUploadBuffer` (`gdrive_upload_plan.*`, Catch2-tested). A file
  that never outgrows it is sent on close as one multipart request
  (`files.create` with a reserved id, or `files.update`) -- the old path. The
  first byte past one chunk initiates a **resumable session** (`POST`/`PATCH
  /upload/drive/v3/files?uploadType=resumable`, counted as `files_create` /
  `files_update`) and every full chunk is `PUT` to the session URI with
  `Content-Range: bytes a-b/*` as it fills; close sends the last chunk with the
  total. A full chunk is sent only once MORE bytes arrive, so the final chunk is
  never empty and a file of exactly one chunk never opens a session;
- the session URI is the credential: chunk `PUT`s carry no bearer token, so
  once the session is open a long upload cannot fail on token expiry. (The
  initiation itself uses the token captured at `OpenFile`; a producer slow
  enough to outlive it before the first chunk overflows fails closed with a
  401.) The URI is only followed over
  https to `www.googleapis.com` (`DriveSessionPath`);
- per-chunk retry (transport, 5xx, 429) with the shared backoff; before each
  retry the session is asked what it holds (`PUT` with `bytes */*`, answered
  `308` + `Range`) and the rest of the chunk is re-sent. A lost reply to the
  FINAL chunk is recovered the same way: the status query answers `200` + the
  file. Only bytes of the pending chunk are in memory, so a resume point
  outside it is a hard error, as is a malformed `Range` or a non-final resume
  point off a 256 KiB boundary. A partial `308` re-sends the rest; only 308s
  that make NO progress count toward the bound (and back off). These decisions
  are the pure `NextUploadStep` (Catch2-tested); `UploadChunk` is the I/O.
  Chunks are sent from the pending buffer as (pointer, length) -- no copy.
  Status queries count as `upload_status_queries`, data PUTs (every attempt)
  as `upload_chunks`;
- **atomic publish.** Nothing appears in the folder before the final chunk,
  and an overwritten file keeps its old content until then. A write that fails
  (a chunk, or the close), and a handle destroyed without a successful close
  (a `COPY` whose query errored mid-stream), cancel the session (`DELETE` on
  the URI with a 5 s timeout, Drive answers `499`) and publish nothing. If the
  final chunk's reply and every status query after it are lost, a **create**
  is looked up by the id its session carries (reserved with
  `files.generateIds`, verified live 2026-11-13 to be the id the final chunk
  publishes under): found, it is adopted; `404`, nothing was written. An
  overwrite in that state fails saying re-running is safe -- it replaces by
  id. A failed close throws -- it is never reported as success;
- observable: `gdrive_stats()` `upload_chunks`, `upload_aborts`, and the
  high-water mark `upload_buffer_peak_bytes`.

Verified live 2026-10-14 (`test/sql/gdrive_streaming_write.test.template`,
`e2e/tests/test_streaming_writes.py`): with `SET threads = 4`, a 373 MiB `COPY` peaks at
~100 MiB RSS and a 124 MiB one at ~94 MiB -- memory does not grow with the
file (the e2e test asserts exactly that) -- against 1.6 GiB with the old buffered write. Drive behaviours found on the way: a
non-final chunk under 256 KiB is a 400 even with `/*`; `bytes a-b/*` is
accepted on any chunk but the last; a `308` with no `Range` header means the
session holds nothing yet.

This suits engines that emit whole immutable files. It does not suit anything
expecting random-access writes, and the error message says so explicitly.

---

## 8. Deletion semantics — an explicit decision

`files.delete` is permanent; moving to trash is recoverable. DuckDB's
`RemoveFile` contract implies deletion. Table-format cleanup routines delete
superseded data files, so "permanent" is the technically correct mapping — and
the more alarming default on a user's own Drive.

**Proposal:** default to **trash**, with `gdrive_permanent_delete=true` to opt
into hard deletion. Flagged for review: this is a judgement call about user
expectation, not a technical constraint.

---

## 9. Error mapping (REQ-F-08)

| Drive response | DuckDB exception |
|---|---|
| 404 | `IOException` — "no such file", naming the resolved path |
| 401 / expired | `IOException` — names the secret and that it needs re-auth |
| 403 `insufficientPermissions` | `PermissionException` — names the required scope |
| 403 / 429 rate-limit | `IOException` — explicitly "Drive API quota", with retry-after. **Must not** read as a generic failure (R-2) |
| 5xx | retried with jittered backoff, then `IOException` |

---

## 10. Testing

- **Unit** — path parsing, collision handling, Range header construction, error
  mapping. No network.
- **Integration against a fake** — ~~a local HTTP server speaking enough of
  Drive v3~~. **Superseded by decision D-1 (see `CLAUDE.md`): there is no fake
  Drive server and no HTTP replay layer.** If a behaviour needs a socket it
  gets a live test; if it does not, it gets a Catch2 test; nothing gets both.
  The consequence was accepted knowingly — fork PRs cannot run the live suite.
- **Live, on the merge path** — against a real Drive account, not behind a
  feature flag and not only scheduled. `make test` lets live tests skip when
  credentials are absent so a developer without a Google account still gets a
  green run; `make test_live` fails instead, and CI uses that, because a silent
  skip is a false green.
- **Benchmark, gating** — the Milestone-1 comparison against a FUSE mount and
  against object storage for the same file, reported as a committed number.

---

## 11. Build and release

Standard DuckDB extension layout: `CMakeLists.txt`, `extension_config.cmake`,
`vcpkg.json`, and `extension-ci-tools` as a submodule for the platform matrix.

New dependencies: an HTTP client, a JSON parser, and JWT signing for the
service-account flow (§5.3). All three are already established in in-house
DuckDB extensions, so the vcpkg manifest is a known quantity rather than new
ground.

Distribution through the DuckDB community extensions repository, so
`INSTALL gdrive; LOAD gdrive;` works — which requires public source and
acceptance of the community review process (§13).

---

## 12. Milestones

| # | Deliverable | Gate |
|---|---|---|
| **M0** | **`datazoo-oauth2` extraction + `erpl-web` migration** (§5.4, REQ-A-01/02). Behaviour-preserving move, library tests added, `erpl-web` consumes it. | **`erpl-web`'s existing OAuth2 suites pass unchanged.** Independently valuable — survives M1 killing the rest |
| **M1** | **Throwaway read-only spike.** Resolve a path, ranged-read a Parquet, run a real query. Benchmark against a FUSE mount and against object storage. Measure metadata amplification (R-1). | **Decision point.** If the mount is comparable, stop. |
| M2 | Read path proper: resolver + cache, `Glob`/`ListFiles`, error mapping, fake-server suite | Cold Parquet scan within 3× object storage (REQ-NF-01) |
| M2a | Auth: Google provider on top of the library — endpoints, extra params, secret with three providers | Interactive browser flow yields a stored refresh token that survives restart |
| M2b | Service-account JWT flow (RFC 7523) | Unattended auth with no browser |
| M3 | Native-format export (Sheets/Docs) | A Sheet is queryable with no manual export |
| M4 | Write path (sequential, streamed) | `COPY … TO 'gdrive://…'` round-trips |
| M5 | CI matrix, docs, community-extension submission | Green on all target platforms |

M1 is ≈1 week and is the only milestone the BRD recommends funding up front.
**M0 can run independently of that gate** — it stands on its own merits for
`erpl-web` whether or not the Drive extension proceeds, which is why it is
sequenced first rather than bundled into M2.

---

## 13. Open questions

1. **Does a FUSE mount already solve this well enough?** M1 must answer it.
   Nothing else matters until it does.
2. **Who owns `datazoo-oauth2`?** The library needs an owner distinct from
   "whoever last touched a consumer", or it decays into the fork REQ-A-02
   exists to prevent (R-9).
3. **Does `datazoo-oauth2` ship public or private?** It must at least match
   the most permissive consumer; see Q7.
4. **Trash or permanent delete** as the `RemoveFile` default (§8)?
5. **Shared Drives** in v1, or personal Drive only? Affects the resolver root
   and the secret shape.
6. **Which export type for Docs** — `text/markdown` or `text/plain`? Markdown
   preserves structure but is not byte-stable across exports, which makes
   caching and diffing noisier.
7. **Public or private source?** Community-extension distribution requires
   public. If it must stay private, users have to build it themselves, which
   materially reduces the value.

## 14. Drive's metadata as tables (added 2026-11)

Written after the fact, as §§13-15 of duckdb-sharepoint's HLD were: the
sibling grew a metadata surface, and this extension follows its shape (see
CLAUDE.md, "SQL surface conventions").

| function | Drive endpoint | cost |
|---|---|---|
| `read_gdrive_files(path)` | the glob's own `files.list`, with a wider field mask | a glob: the listings `glob()` makes, no call per match; a literal file: +1 `files.get` |
| `search_gdrive(text)` | `files.list?q=fullText contains …`, `corpora=allDrives` (or the secret's drive) | one call per page of 1000 |
| `gdrive_drives()` | `drives.list` | one call per page of 100 |
| `gdrive_versions(path)` | `revisions.list` | one per page; reading `?version=` is one `revisions.get` + ranged `revisions/<id>?alt=media` |
| `gdrive_changes(folder, token)` | `changes.getStartPageToken`, `changes.list` | one per page, + one `files.get` per folder the parent walk has not seen |
| `gdrive_permissions(path)` | `permissions.list` | one per item |

- **Resolution is shared with the filesystem.** `GDriveFileSystem::ResolveItems`
  runs the same glob and path cache as `glob()`; a per-database registry
  (`ForDatabase`) is how a table function finds the filesystem, since the VFS
  offers no typed lookup. `List()` takes a field-mask override and keeps
  Drive's whole objects, so the extra columns cost no extra calls.
- **The changes feed is per drive.** `ChangeScope` (pure) places each change
  by walking parents, memoised. A change it places outside the folder is a
  path-less `delete`: it may be a move out, and a mirror must drop it.
- **A version is read-only and never stale-recovers.** Writing, moving or
  removing a `?version=` path is refused (each would act on the current file),
  and the block cache keys on the revision id.
- **Browser addresses** map to `gdrive://id:` in every filesystem entry point;
  `IsManuallySet()` keeps httpfs from winning them. `COPY` to an address
  stages its tmp file at the same id, so a move onto itself is a no-op.
- Drive behaviours found on the way (verified 2026-11-07): the changes feed
  lags writes by more than 3 s; an unknown token is `400 Invalid Value`; a
  file-level grant no higher than an inherited one is not recorded; native
  Docs/Sheets list revisions but have no downloadable content for them; a
  native file reports a `size` (1024) but no `md5Checksum` or `headRevisionId`.
