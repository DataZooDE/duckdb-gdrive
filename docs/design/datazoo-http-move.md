# Moving duckdb-gdrive to datazoo-http

Status: carried out. All recommendations of section 9 were taken. "Today" and "Before" mean the state before the move.

`datazoo-http` is the renamed `datazoo-oauth2`. This extension has its own HTTP client (`gdrive_client.cpp`), its own token
requests (`gdrive_auth.cpp`, `gdrive_service_account_duckdb.cpp`), and uses the library's old classes for the browser login.
This document says what those do today, what replaces them, and what a user will notice.

**Why.** When a server drops a TLS connection while a request is being sent, OpenSSL raises SIGPIPE and the DuckDB process ends.
The branch `fix/sigpipe` patches this in the extension's own code (`gdrive_sigpipe.hpp`). The library's transport sends on a thread
that blocks signals, so the patch is replaced by the move and is not merged on its own.

**How facts are marked.** [M] was measured with stock DuckDB 2.0.1 and a release build of `fix/sigpipe`, against a local TLS server
that invents just enough replies to reach the point in question. It says what *this extension* does, nothing about Google.
Everything unmarked was read in the code. Section 10 lists what was not checked.

## 1. The parts afterwards

```text
 file system      sheets, COPY     search, drives, changes,        browser login
 (read, write)    sheet_range      permissions, versions, files    (first use)
      |                |                  |                             |
      +--- GDriveClient (interface unchanged) ---+                      |
      |                                          |                      |
      |   Send(): Drive's rules for repeats,     |   Tokens: grants,    |
      |   ambiguity, counters, trace, texts      |   cache keys, texts  |
      +------------------------------------------+----------------------+
                                 |
      datazoo::http   (Exchange, Governor, ConnectionPool, HttplibTransport)
      datazoo::oauth2 (TokenStore, grants, LoopbackListener)
```

One thin product layer and no second HTTP client: `Send()` has no socket, pool, retry loop or timer of its own. The one loop that
stays is the resumable upload (`NextUploadStep`), because it follows Drive's protocol, not HTTP's.

| Today | Afterwards |
|---|---|
| `DoHttp`, one `SSLClient` per thread and host | deleted; the library's transport and one connection pool for the process |
| `ExecuteWithRetry` | `Send()` over `Exchange`; Drive's rules are given to it as a policy |
| `TokenCache`, `MintLock`, failure memory | `TokenStore` |
| `RefreshUserToken`, `MintServiceAccountToken`, `ExchangeExternalAccountToken` | grants of the library (section 6) |
| `OAuth2FlowV2` | `StartLogin`, `LoopbackListener`, `ExchangeCode` |
| `OAuth2SecretTokenManager::UpdateSecretWithTokens` | the write into the secret moves here (the library leaves it out together with its old client) |
| `gdrive_sigpipe.hpp` | deleted |
| `DownloadUnused` | deleted: dead code |
| `NextUploadStep`, `DriveSessionPath`, `ClassifyError`, cache keys, credential file reader | stay: pure Drive or Google rules |

Pool, governors and transports live as long as the process and are replaced in a forked child.

## 2. Every place that sends a request

Hosts: `www.googleapis.com` and `sheets.googleapis.com`. "Read": may be sent again. "Repeatable write": sent again, because the
result is the same (reserved id, overwrite, move, trash). "Once": never sent again if the site may have seen it.

| Call | Request | Kind | Particular to it |
|---|---|---|---|
| `GetMetadata`, `List`, `ApiGet`, `GenerateFileIds` | GET | read | all pages of a list are joined |
| `Download`, `DownloadRevision` | GET with `Range` | read | 200 and 206 accepted; blocks of 16 MiB by default; many threads on one handle |
| `Export` | GET without `Range` | read | the whole document |
| `Upload` | POST or PATCH, multipart | repeatable | up to one chunk; the body is built with a copy today |
| folder create | POST, JSON | repeatable | reserved id |
| `CreateNative` | POST | once | carries a nonce; the file is looked up if the outcome is unknown |
| `StartResumableUpload` | POST or PATCH | repeatable | `X-Upload-Content-Type`; the session URL must be on `https://www.googleapis.com/` |
| `UploadChunk` | PUT to the session, **without** bearer | own loop | 308 with `Range`; status query `bytes */*`; chunk sent without a copy (PR 67) |
| `CancelUpload` | DELETE to the session | once | from a destructor, 5 s time-outs, errors ignored |
| `Delete`, `Move` | PATCH or DELETE | repeatable | `Delete` also for DuckDB's cleanup after a failed `COPY` |
| `HostRequest`: grid data | GET | read | Sheets |
| `HostRequest`: `batchUpdate` | POST | repeatable if the caller says so | Sheets |
| `HostRequest`: `values.append` | POST | once | Sheets |

## 3. What the code relies on today, and afterwards

| Subject | Today | Afterwards |
|---|---|---|
| Redirects | Drive and Sheets: not followed. Token requests: followed, with 307 and 308 the assertion or refresh token goes to the other host [M: 307] | never followed. 308 stays an ordinary answer of the upload |
| Proxies | not used; `http_proxy` and `HTTPS_PROXY` have no effect [M: read of metadata] | the same (question 5) |
| Repeats | 5 tries: broken connection, every 5xx [M: 500], 429, 403 with a rate-limit reason [M]. Reads and repeatable writes only | the same set and number, through the library |
| Pauses | 0.5 s doubling to 20 s, ±25 %; `Retry-After` in seconds without a limit [M: 3 s] | the same pauses; `Retry-After` up to 60 s, also as a date (question 4) |
| 401 | one new token, then the request again, also for `values.append` [M] | the same |
| Ambiguity | "an earlier try got no answer or a 5xx" decides whether 409, 404 or 412 means "it was us" | computed in the policy's observer, from the same facts |
| Time-outs | connect 10 s; 60 s without progress when reading or writing; tokens 30 s | the same values |
| Connections | one per thread and host, kept for ever; a new one for each token request | a pool, idle for up to 3 min |
| `Range` and compression | `Accept-Encoding` is sent empty [M] | `identity`; gzip is a later, measured step |
| TLS | verification always on; the system's store, `SSL_CERT_FILE` works on Linux [M] | the same |
| URL encoding | done here. httplib 0.53.1 (2.0) sends it as given; httplib 0.27 (1.5.6) rebuilds the query | sent byte for byte on both lines |
| `User-Agent` | `cpp-httplib/0.53.1` [M] | `duckdb-gdrive/<version>` |
| Largest answer | no limit | 4 GiB for every call (first planned: the requested range plus some room, but Drive may answer a range with the whole file). The library's 64 MiB default would break that and exports |
| Counters, trace | counted per try; the trace holds attempt, status, bytes, range, `fresh_conn` | the same names and meaning, written in the observer |
| DuckDB's HTTP log | empty | one entry per try; tokens, upload session ids and query values redacted |
| Ctrl-C | has no effect until the server answers: answer after 12 s, query ends after 12.1 s [M] | section 5 |
| `enable_external_access` | only DuckDB's own check of file functions | section 5 |
| Fork | the child inherits the parent's TLS connections | the child starts with empty pools |
| Logins remembered | per login: provider, secret name, SHA-256 of the material, stamp of the key file | the same key |

## 4. Memory of uploads and reads

PR 67 must not get worse. Rules for the implementation, each with a test or measurement:

1. **Chunks.** `body_source` reads from the handle's buffer by offset; the library copies 64 KiB at a time. No second chunk.
2. **Small files.** The multipart body becomes three pieces (metadata, data, end) behind one `body_source`. Today the data is copied
   into a stream and then into a string, so this gets better.
3. **Reads.** The library appends to a string that grows by doubling. httplib reserves by `Content-Length` today. Without library
   change 6, a 16 MiB block could briefly need 32 MiB per reading thread.
4. **Measured** before and after: peak resident memory of a streaming `COPY`, of a 16 MiB block read with 1 and 16 threads, and
   `upload_buffer_peak_bytes`.

## 5. The query

**Finding the query.** File handles hold no `ClientContext` today. `OpenFile` receives an opener that has one for ordinary queries but
not for `ATTACH` on 1.5.6. The handle keeps a weak reference to it, for cancelling and logging. Without one, a request cannot be
cancelled, as today, and is logged for the database.

On 2.0 `ATTACH` passes the connection that runs it. Its handle must not keep that connection: other connections read the file, at a time
when the first one runs something else, has failed, or is gone. DuckDB marks such files (`FILE_FLAGS_MULTI_CLIENT_ACCESS`, both
versions), and the library's `OwningQuery` returns no query for them.

**Ctrl-C and query time-out**

| Situation | Afterwards |
|---|---|
| a read, or a pause before a repeat | ends at once |
| a write that is on its way | is waited for, then not repeated |
| an upload between two chunks | ends; the session is cancelled at Google |
| cleanup: `TryRemoveFile`, `RemoveFiles`, `CancelUpload`, and tokens for them | **not** cancelled by the query |

DuckDB removes the output of a failed `COPY` while the query is already interrupted, and it marks a query as interrupted on every
error, not only on Ctrl-C. If the cleanup obeyed that flag, files would stay in Drive. This is so on 2.0 for output in several files;
1.5.6 does not remove those. (An earlier version of this text said that 2.0 leaves them alone too. It does so only for the prefixes on
a fixed list, and `gdrive://` is not on it.)

So these run "to the end": they go on after a stop, until Google has said nothing for 30 s. The time counts for the query as a whole
and starts anew with every answer, so a hundred files on a dead line do not take a hundred times 30 s.

| Runs to the end | because otherwise |
|---|---|
| `TryRemoveFile` | the files of a failed `COPY` stay |
| the move that replaces a file: move, look-up if the outcome is unknown, delete | two files have one name, and the path is unusable |
| writing into a Sheet: each request. Between two, a stop ends it with the number of rows that landed, after their date format is set | the user does not know what landed, and repeating an `APPEND` doubles it |
| creating a Sheet | it is there and nobody was told |

`TryRemoveFile` for a stopped query does nothing for a path that this query never published: DuckDB also asks for the target of an
upload that was cut short, and Ctrl-C would otherwise wait 30 s when Google is silent or wants a pause.

`RemoveFile` obeys the query: DuckDB does not use it for cleanup, and Ctrl-C must end a `SELECT remove_file(...)` over many files.
`CancelUpload` has 5 s and does not wait for a pause that Google asked for.

**`enable_external_access = false`**

| Statement | Today |
|---|---|
| `read_text('gdrive://...')`, `glob`, `COPY ... TO` | refused by DuckDB, nothing sent [M] |
| `search_gdrive`, `gdrive_drives`, `read_gdrive_files`, `gdrive_permissions`, `gdrive_versions`, `gdrive_changes`, `read_sheet_range` | **request sent** [M: all seven] |
| the same setting with `allowed_directories = ['gdrive://a/']`, reading `gdrive://a/x.txt` | allowed: a token is asked for [M] |

The second line is a security problem and is fixed by the move. The third line is DuckDB's documented way to allow one folder. A blanket
refusal inside `Send()` would break it (question 1).

## 6. Every place that gets a token

| Login | Today | Afterwards |
|---|---|---|
| `config` with refresh token, `credential_chain` with a user login | POST, one try | `RefreshGrant`, "refresh tokens do not rotate" |
| `service_account`, `credential_chain` with a key | JWT signed here, POST to the key's `token_uri`, one try | signing stays; a new grant of the library sends it |
| `credential_chain`, external account | token exchange, then impersonation; URLs from the credential file | the same two steps as one grant; the second one is Google's own format and stays here |
| `authorization_code` | browser, listener on `http://localhost:8020`, 60 s; refresh token stored in the secret | listener and exchange of the library; same address, time and storage |
| pasted access token | used until refused | `Seed` with unknown end |

What must stay:

- A token is renewed 60 s before its end; one request at a time for each login; `gdrive_debug_token_max_age_seconds`.
- **A failed login is remembered for 30 s** and its error repeated: three statements with a failing token endpoint send one
  request [M]. The library has no such memory (change 8). Afterwards it is remembered after the repeats have failed. A cancelled login
  is never remembered.
- The error texts, including the advice for `invalid_grant` and for a missing `access_token`. The library's error lacks the HTTP
  status and drops error codes it does not know, for instance Google's `deleted_client` (change 9).
- `CREATE SECRET` sends nothing. No browser opens where there is none.

## 7. What a user notices

| Subject | Before | After |
|---|---|---|
| Server drops a TLS connection during a request | released versions: the DuckDB process can end | an ordinary error |
| `enable_external_access = false` | search, listings, permissions, versions, changes, Sheets reads still send [M] | **breaking:** refused before anything is sent, unless allowed (question 1) |
| Ctrl-C | waits for the answer [M] | ends reads and pauses at once |
| Access token pasted with its line end | the query hangs: ended after 150 s by the test, nothing was sent [M] | an error at once: the login contains a line break |
| Certificate that is not trusted | 5 tries, 7.5 s, "network transport failure (no response from Drive)" [M] | 1 try, the error names the certificate |
| Broken connection | "no response from Drive" | the same text plus the reason (refused, reset, time-out, name not found) |
| Token endpoint answers 503 once | the query fails after one try [M] | tried again, as Drive requests are |
| Token endpoint redirects | followed with the credentials [M] | an error |
| `token_uri` with `http://` in a key file | the signed assertion is sent unencrypted | refused, except for this computer |
| Browser login with a stored refresh token | any failure opens the browser, also a network failure | only if Google refuses the refresh token; a network failure is reported |
| Login page | the old library's page and printed steps | the library's page; also listens on `[::1]` |
| Quota reached | each thread waits for itself | the other requests of the same login to that host wait too |
| `Retry-After` | seconds, without a limit | up to 60 s, also as a date |
| `values.append`, `CreateNative` after 429 | an error after one try [M: append] | question 6 |
| DuckDB's HTTP log | empty | one entry per try, redacted |
| Queries on DuckDB 1.5.6 | rebuilt by httplib 0.27 | the same bytes as on 2.0 |

Also removed: httplib sends a request a second time, unseen by this extension, if the TLS connection is closed right after it. For
`values.append` that could write rows twice. This is in the code of 0.53.1, but 40 attempts to provoke it with a token request did not
succeed [M], so it is rare at most.

**Unchanged:** SQL functions, settings, secret options, counters, trace fields, partial-write messages, file-id reservation, the trash
as default, block and path caches.

## 8. Library changes, order, tests, risks

**Library changes** (own worktree, small commits with tests, no product names)

| | Change | Without it |
|---|---|---|
| 1 | A hook in `Policy` that classifies an answer: final, transient, throttled | 500 and Google's 403 for rate limits are not repeated; the governor does not learn of them |
| 2 | Renewal after 401 also for writes, on request | uploads and `values.append` fail when a token ends early |
| 3 | A mode "hand every failure back": pooled connection, no silent repeat | either a TLS handshake for each 16 MiB chunk, or a chunk repeated without asking the session for its state |
| 4 | "Do not cut off what has left" separate from "may be repeated" | Ctrl-C leaves creates and moves in an unknown state |
| 5 | A TLS handshake that broke off counts like a failed connect; an untrusted certificate stays final | one reset during a handshake fails the query |
| 6 | Reserve the body by `Content-Length`, up to the limit | section 4, point 3 |
| 7 | `Attempt` says whether the connection was new | the trace loses `fresh_conn` |
| 8 | `TokenStore`: remember a failed login for a given time; a largest age | a wrong key is sent again by every thread |
| 9 | A public token request for other grants (JWT bearer, token exchange); HTTP status and more error codes in `LoginError` | a second token client here |
| 10 | Access check for a path from a `FileOpener` or database, next to the one for `ClientContext` | question 1 cannot follow DuckDB's rule |
| 11 | Optional jitter for pauses | threads that failed together return together |

Leaving out the old client (`DATAZOO_OAUTH2_OLD_CLIENT=OFF`) already exists on the branch for erpl-odata. Changes 1, 2, 4, 5, 6 and 9
look useful to other extensions; whoever comes first should make them once.

**Order of work**

1. Pin today's behaviour: Catch2 for the pure rules; `scripts/test_broken_tls.py` extended by chunks, small uploads, cleanup after a
   failed `COPY`, `values.append`, 401, Ctrl-C, and external access.
2. Library changes, then the build: submodule, zlib in `vcpkg.json`, CMake, CI, both DuckDB lines.
3. `Send()` for reads, then writes, then the upload loop. Counters and trace stay green after each.
4. Tokens, one login after the other; the browser login last.
5. Query context, cleanup rule, access check, HTTP log.
6. Delete the old code. Update `CLAUDE.md` (D-1, D-2, D-11, D-12, library traps), README and `docs/hld.md`.
7. Prove: both lines, address and thread sanitizers, time and memory old against new, comparison of request traces.

**Rule D-1.** The broken-connection server is the one permitted exception. Proposed sentence: "The only exception is
`scripts/test_broken_tls.py`: a local server that breaks connections; the replies it invents to get that far prove nothing about
Google and are never evidence for Drive's behaviour." Tests of statuses such as 403 or 308 against an invented server do not fit this
sentence. They stay pure tests of the classification plus live tests.

**Live tests needed** (user's logins; not run by the author of the move)

| Login or suite | Proves |
|---|---|
| service account | JWT grant; reads; ranges |
| user with refresh token, write access | uploads (`test_streaming_writes`, `test_idempotent_create`, `test_write_safety`), move, delete, Sheets |
| `gdrive_token_refresh` | 401 renewal, `auth_refresh = 1`, `token_request = 1` |
| `credential_chain` with a user login | refresh grant with Google's client |
| `authorization_code` | a person at a browser; then again with the stored token |
| external account | only if a federation set-up exists; otherwise it stays unproven, as today |
| changes, permissions, versions, search, Shared Drive | listings; for Shared Drives no test data exists today |
| the benchmark in `docs/benchmark.md` | time and number of requests |

**Risks**

| Risk | Answer |
|---|---|
| Cleanup cancelled together with the query | section 5; a test that interrupts a `COPY` and expects the delete request |
| Ambiguity computed differently: a lost create reported as "id already in use", or the reverse | pin with pure tests first; count every try, also the library's silent repeat on a stale connection |
| The governor starts with one request at a time for each host | announce a high limit once per login and host, and measure 16 threads |
| One user's quota slows another's queries | governors by host **and** login |
| Chunk requests carry the bearer | they use an empty login in the same pool; a test checks the header is missing |
| Two extensions link different versions of the library's classes | hidden symbols as today; load together with another extension that has moved |

**Asynchronous I/O on DuckDB 2.0: a separate, later step.** It would help in three places: sending one chunk while the next is
filled (costs a second chunk of memory, so only as an option); listing the folders of a deep glob, and metadata or permissions of
many files, side by side; returning rows of `read_gdrive_files`, `search_gdrive` and `gdrive_changes` page by page with the library's
`PagedScan` instead of collecting them first. Parallel reads of one file are already DuckDB's business.

## 9. Questions, decided as recommended

1. **What does `enable_external_access = false` block?**
   a) *Recommended:* DuckDB's own rule. Everything is refused, except paths the user allowed with `allowed_directories` or
   `allowed_paths`. `search_gdrive` and `gdrive_drives` have no path and are always refused. Tokens are sent only for an allowed path.
   b) Every request is refused, as decided for erpl-odata. Simpler, but breaks `allowed_directories = ['gdrive://...']`, which works
   today. erpl-odata has no such paths.
2. **Does the 30 s memory also cover network failures?** *Recommended:* yes, as today, but only after the repeats. Otherwise each of
   16 threads waits through all repeats itself.
3. **Ctrl-C during a write that has left?** *Recommended:* wait for its answer (at most the 60 s time-out), so that the user knows
   whether the file exists. The alternative ends at once with "may or may not have been written".
4. **`Retry-After` longer than 60 s?** *Recommended:* wait 60 s at most each time, then report the quota error. Today a query can
   wait for as long as the server says.
5. **Proxies?** *Recommended:* no effect, as today; support is a feature of its own, for all extensions at once.
6. **Repeat `values.append` and `CreateNative` after 429, or if they never left?** *Recommended:* yes. In both cases nothing was
   written. Today the user gets the quota error at once.

## 10. What was not checked

- Nothing against Google. Google's behaviour above (rate-limit reasons, 308, reserved ids) comes from this repository's own notes.
- DuckDB 1.5.6, macOS and Windows: nothing measured.
- Memory and speed: nothing measured yet. Section 4 is read from the code.
- The crash itself was not reproduced again; the measured build already has the patch.
- The hang with a line end in the token was cut off at 150 s. Read since: httplib refuses the header, sends nothing, and still waits
  for an answer until the 60 s time-out, five times.
- Proxies: only checked for reading metadata, not for tokens or uploads.
- DuckLake: not tried with the new code.
- The telemetry library has its own TLS client. Whether it can raise SIGPIPE was not examined; it is not part of this move.

## 11. Measured after the move

Stock DuckDB 2.0.1, release builds before and after the token and client moves, against a local TLS server that throws bodies away.
It says what the extension costs, not how fast Google is. One machine that was also building other things: read the large
differences, not the small ones.

| Case | Before | After |
|---|---|---|
| streaming `COPY`, 1 GB, 16 MiB chunks | 61.6 s, 51 handshakes, peak 736 MB | 1.8 s, 1 handshake, peak 635 MB |
| 128 files of 2 MB | 2.7 s, 129 handshakes, peak 1449 MB | 0.6 s, 3 to 4 handshakes, peak 333 to 406 MB |
| Parquet scan, 800 MB, 1 thread | 1.2 to 1.4 s, 45 handshakes, peak 606 to 729 MB | 1.3 s, 1 handshake, peak 674 to 758 MB |
| the same, 16 threads | 0.5 s, 45 handshakes, peak 947 to 1049 MB | 0.45 s, 12 handshakes, peak 884 to 977 MB |
| the same, each answer 0.2 s late | 1.9 s | 1.8 s |

`upload_buffer_peak_bytes` is 16 MiB as before, and the number of requests is the same in every case. The second per chunk before the
move was httplib's: it sends `Expect: 100-continue` with a large body and waits up to a second for the reply `100`, which this test
server does not send. A server that sends it costs one round trip per chunk instead. The library does not ask.

The requests themselves were recorded for 17 statements (reads, listings, search, permissions, versions, changes, small and
chunked uploads, move, remove, Sheets) and compared decoded: apart from `Expect`, `User-Agent`, `Accept`, `Accept-Encoding`
and `Connection` they are the same, in number, path, parameters and headers.
