#pragma once

#include "gdrive_blockcache.hpp"
#include "gdrive_client.hpp"
#include "gdrive_duplicates.hpp"
#include "gdrive_rows.hpp"
#include "gdrive_uri.hpp"

#include "duckdb/common/file_system.hpp"

#include <functional>
#include <future>
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/unordered_map.hpp"

#include <cstdint>

namespace duckdb {
namespace gdrive {

// ---------------------------------------------------------------------------
// GDriveFileSystem -- the extension point (HLD section 2).
//
// DuckDB routes every file access through a virtual filesystem, so everything
// layered on it inherits gdrive:// without knowing it exists: read_parquet,
// read_csv, COPY, glob, ATTACH, and table formats such as DuckLake whose data
// files and cleanup routines go through the same interface. That inheritance
// is the whole reason to implement here rather than in any one consumer.
//
// The obligation is larger than the happy path suggests -- see the method map
// in HLD section 3. Two mappings are deliberately hostile:
//
//   * Write(handle, buffer, n, location) throws. Drive cannot write at a byte
//     offset, and failing loudly beats corrupting silently (R-3).
//   * MoveFile is not atomic. DuckDB's storage manager assumes rename
//     atomicity; Drive does not provide it. Documented, not papered over.
// ---------------------------------------------------------------------------

//! Resolves gdrive:// paths to Drive file ids.
//!
//! This is the core problem (HLD section 4). Drive has NO path addressing, so
//! "a/b/c.parquet" costs one files.list per segment -- three round trips
//! before a single byte is read. That is risk R-1 and the most likely thing
//! to sink the project, so the cache is not an optimisation, it is the
//! mitigation.
//!
//! ---------------------------------------------------------------------
//! SECURITY: entries MUST be keyed by identity, not by path alone.
//!
//! The plan called this a "per-connection" cache, but the filesystem object
//! is registered once as a subsystem on the DatabaseInstance and therefore
//! outlives and spans every ClientContext. A cache keyed on the path string
//! alone would let connection A, authenticated with a read-only secret
//! against Shared Drive X, serve a resolved file id to connection B holding a
//! different secret and a different root -- a cross-tenant leak that looks
//! like a caching bug and reads like a permissions bug.
//!
//! CacheKey therefore includes the identity (a fingerprint of the secret's
//! credentials -- GDriveAuthContext::identity -- not merely its name), drive id
//! and root folder, and a hit is only honoured when the *current* auth context
//! matches. Found in
//! codex review #1 (docs/reviews/2026-07-26-codex-review-1-wave0.md), before
//! any of it was implemented.
//! ---------------------------------------------------------------------
struct CacheKey {
	std::string identity;
	std::string drive_id;
	std::string root_folder_id;
	std::string canonical_path;

	bool operator==(const CacheKey &other) const;
	//! Stable string form, used as the map key.
	std::string ToString() const;
};

// GDriveBlockCache lives in gdrive_blockcache.hpp (pure, unit-tested).

class GDrivePathCache {
public:
	//! Look up a fully-resolved path. Returns false on a miss.
	//!
	//! `fresh_in_query`, when non-null, reports whether the entry was stored by
	//! a live files.list during the CURRENT query. That matters because
	//! files.list returns the same size and headRevisionId that files.get
	//! would, so an entry put this query needs no refresh -- and DuckDB's
	//! multi-file reader globs a path before opening it, which means the
	//! common case is a cache HIT on an entry that is nonetheless brand new.
	//! Without this flag that hit is indistinguishable from one left over from
	//! a previous query, and the redundant files.get is paid anyway.
	bool TryGet(const CacheKey &key, DriveFileMeta &out, bool *fresh_in_query = nullptr);
	void Put(const CacheKey &key, const DriveFileMeta &meta);
	//! Drop `key` and everything beneath it, within the SAME identity. A
	//! rename or delete invalidates every descendant path, but must not
	//! disturb another identity's entries.
	void InvalidatePrefix(const CacheKey &key);

	//! ---------------------------------------------------------------------
	//! Metadata by FILE ID, for one identity, scoped to ONE QUERY.
	//!
	//! Separate from the path map above because it answers a different
	//! question ("what are this id's size and headRevisionId?") and because
	//! its validity is bounded, which path->id mappings' is not.
	//!
	//! Scoped by DuckDB's active query number rather than a wall-clock TTL.
	//! A TTL was tried first and was wrong: it let a file deleted and
	//! recreated between two queries be read at its OLD size, because
	//! OpenFile's metadata refresh -- which is what detects a dead id -- was
	//! served from cache instead of hitting Drive. The e2e stale-cache test
	//! caught it. Query scoping gives the same saving (all of a scan's
	//! per-thread opens share one fetch) with no staleness across queries at
	//! all, and no dependence on timing.
	//!
	//! Why it exists: DuckDB's parallel Parquet scan opens one handle PER
	//! THREAD, and every OpenFile fetched metadata. Measured on a 32-thread
	//! box: 19 identical files.get calls for one query, ~150 ms each. The
	//! count scaled with `SET threads` (1->3, 4->6, 32->19) while the data
	//! requests stayed at 35, which is what identified this as the fixable
	//! half of REQ-NF-01's failure.
	//!
	//! Keyed by identity, exactly like the path map, and for the same reason:
	//! one FileSystem object serves every ClientContext, so a cache keyed by
	//! file id alone would serve one tenant's metadata to another. That is
	//! not hypothetical -- the token cache had precisely this bug.
	//! ---------------------------------------------------------------------
	//! Start of a query. Clears metadata if `generation` differs from the
	//! last one seen. Generation 0 means "no query context": nothing is
	//! cached or served, because an entry we cannot scope is one we cannot
	//! safely reuse.
	//! Cap on path->id entries. 0 means unbounded, which is what this was
	//! before a bound existed: entries were only ever removed by explicit
	//! invalidation, so a long-lived process globbing many folders grew the
	//! map forever.
	void SetMaxEntries(idx_t max_entries);

	void BeginQuery(idx_t generation);

	//! Metadata for `file_id`, fetching it at most ONCE however many threads
	//! ask concurrently.
	//!
	//! Single-flight matters here for the same reason it does in the block
	//! cache: DuckDB opens a handle per thread, and a plain
	//! check-then-fetch lets all of them miss together and issue the same
	//! files.get. That is the very amplification this cache exists to remove,
	//! reappearing at the moment of a cold start.
	//!
	//! `fetch` returns false for "no such file" (which is NOT cached -- a
	//! later create must be visible) and throws for anything else. `check` as
	//! for GDriveBlockCache::GetBlock.
	bool GetOrFetchMetadata(const CacheKey &identity, const std::string &file_id,
	                        const std::function<bool(DriveFileMeta &)> &fetch, DriveFileMeta &out,
	                        const std::function<void()> &check);
	void Clear();
	idx_t Size();

private:
	mutex lock;
	struct PathEntry {
		DriveFileMeta meta;
		uint64_t used_at = 0;
		//! Query generation during which this entry was stored from a live
		//! files.list. 0 means "stored with no query context", which is never
		//! treated as fresh -- an entry we cannot scope is one we cannot make
		//! claims about.
		idx_t fresh_generation = 0;
	};
	unordered_map<std::string, PathEntry> entries;
	idx_t max_entries = 0;
	uint64_t path_clock = 0;

	//! Caller must hold `lock`.
	void EvictPathsLocked();

	struct MetaEntry {
		std::shared_future<shared_ptr<const DriveFileMeta>> value;
	};
	unordered_map<std::string, MetaEntry> metadata_entries;
	idx_t metadata_generation = 0;
};

//! Per-handle state. Metadata is captured once at OpenFile and reused: asking
//! Drive again for a size we already know is exactly the amplification REQ-NF-02
//! forbids.
class GDriveFileHandle : public FileHandle {
public:
	GDriveFileHandle(FileSystem &fs, string path, FileOpenFlags flags, DriveFileMeta meta);
	~GDriveFileHandle() override;

	void Close() override;
	//! Cancel an in-flight write WITHOUT publishing it: the resumable session
	//! is cancelled and a later Close() is a no-op. See
	//! GDriveFileSystem::AbortFileWrite.
	void CancelWrite() noexcept;

	DriveFileMeta meta;
	//! Sequential read/write cursor.
	idx_t position = 0;

	//! Native Google formats have no byte stream, so the whole export is
	//! fetched once and served from here. GetFileSize then reports the
	//! EXPORTED length -- Drive reports no `size` for such files at all.
	bool is_export = false;
	std::string export_buffer;

	//! Write path: Drive has no append and no positional write, so writes are
	//! sequential only. Bytes STREAM through a one-chunk buffer into a
	//! resumable upload session (GDriveFileHandleImpl::upload) and the file is
	//! published on Close() -- see gdrive_internal.hpp.
	bool is_write = false;
	std::string write_parent_id;
	std::string write_name;
	//! Set when a write failed, so Close() does NOT upload a truncated file.
	//! Uploading whatever happened to be buffered when an exception unwound
	//! would silently publish a corrupt file to the user's Drive.
	bool write_failed = false;
};

//! One match of a path argument, for the table functions: the gdrive:// path
//! (an `id:` path for a duplicate name, as Glob returns it), the narrow
//! metadata every caller has, and -- when the caller asked for it -- Drive's
//! full file row from the same listing.
struct GDriveItem {
	std::string path;
	DriveFileMeta meta;
	bool has_row = false;
	FileRow row;
};

struct GDriveAuthContext;

//! Where a write lands once its parent chain exists (PrepareWriteTarget).
struct GDriveWriteTarget {
	std::string parent_id;
	std::string name;
	//! The leaf already exists in the parent (one match; more is an R-4 error).
	bool exists = false;
	DriveFileMeta existing;
	//! The leaf's reserved id when the parent was just created and the caller
	//! asked for one; else empty (reserved on first use, or not reservable).
	std::string leaf_reserved_id;
	//! Folders this call created.
	int folders_created = 0;
};

//! The outcome of CreateNativeFile.
struct GDriveNativeCreate {
	//! Something of that name exists at the path by now: nothing was created.
	bool appeared = false;
	DriveFileMeta meta; //!< the created object, or what appeared
};

class GDriveFileSystem : public FileSystem {
public:
	GDriveFileSystem();
	~GDriveFileSystem() override;

	//! Resolve a literal path (gdrive://, id: or browser address) through the
	//! path cache. False for "names nothing"; ambiguity (R-4) and API errors
	//! throw -- the probe a writer needs before deciding to create.
	bool TryResolveLiteral(const string &path, optional_ptr<FileOpener> opener, DriveFileMeta &out);

	//! Create an empty native Google file (`mime_type`) at a gdrive:// PATH,
	//! creating missing parent folders first (one generateIds for them; the
	//! native file itself cannot reserve an id -- GDriveClient::CreateNative).
	//! When the leaf already exists, nothing is created and `appeared` says so.
	GDriveNativeCreate CreateNativeFile(const string &path, optional_ptr<FileOpener> opener,
	                                    const std::string &mime_type);

	//! The instance registered for `db`. The table functions resolve paths
	//! through it, so they share the filesystem's path cache rather than
	//! walking Drive again. Throws when the extension is not loaded into `db`.
	static GDriveFileSystem &ForDatabase(DatabaseInstance &db);
	//! Called once from LoadInternal, before the filesystem is handed to the
	//! VFS. The destructor deregisters it.
	void AttachToDatabase(DatabaseInstance &db);

	//! What a path argument names, for the table functions:
	//!  - a glob: the files it matches, exactly as Glob() finds them (and,
	//!    when `folder_as_item`, the folders it matches too);
	//!  - a literal file (or `id:`): that file;
	//!  - a literal folder: the folder itself when `folder_as_item`, else the
	//!    files directly in it.
	//! Not found is an empty result; ambiguity and API errors throw, as in
	//! Glob(). `rich` asks the listings for the FileRow fields as well -- no
	//! extra calls for a listed match, one files.get for a literal one.
	std::vector<GDriveItem> ResolveItems(const string &path, optional_ptr<FileOpener> opener, bool rich,
	                                     bool folder_as_item);

	//! Cheap prefix test; DuckDB calls this on every path for every filesystem.
	//! gdrive:// paths, and browser addresses on Drive's hosts
	//! (gdrive_weburl.hpp).
	bool CanHandleFile(const string &fpath) override;
	//! httpfs claims every https:// address, and the VFS gives a path to the
	//! LAST filesystem that claims it unless one is "manually set". Drive
	//! addresses must reach this extension even when httpfs loads later (it
	//! autoloads on the first other https:// path), or they are fetched
	//! without credentials. Same answer as duckdb-sharepoint's.
	bool IsManuallySet() override {
		return true;
	}
	//! gdrive:// paths are already canonical. The base implementation
	//! collapses "//" for any scheme missing from DuckDB's hard-coded list of
	//! remote prefixes, which turned `ATTACH 'gdrive://a/db.duckdb'` into
	//! "gdrive:/a/db.duckdb" and "database does not exist". (DuckDB 1.5+.)
	string CanonicalizePath(const string &path, optional_ptr<FileOpener> opener = nullptr) override {
		return path;
	}
	std::string GetName() const override {
		return "GDriveFileSystem";
	}

	//! NB: this is the *virtual* OpenFile in v1.5.3. The OpenFileInfo overload
	//! on the base class is non-virtual and delegates here; the richer
	//! OpenFileExtended hook is protected and opt-in via
	//! SupportsOpenFileExtended(). Overriding the wrong one compiles fine and
	//! is simply never called, which is a memorable afternoon.
	unique_ptr<FileHandle> OpenFile(const string &path, FileOpenFlags flags,
	                                optional_ptr<FileOpener> opener = nullptr) override;

	//! The hot path. Issues GET files/{id}?alt=media with a Range header.
	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override;
	int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes) override;

	//! Sequential only -- streams full chunks into a resumable session, publishes on Close().
	void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override;
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override;

	//! DuckDB 2.0 calls this when a COPY fails mid-write. The base default is
	//! handle.Close() -- which for Drive PUBLISHES the truncated file, and over
	//! an existing file leaves it there (2.0's cleanup preserves pre-existing
	//! targets). Cancel instead. Deliberately NOT `override`: DuckDB 1.x has no
	//! such hook, so there it is an uncalled method; on 2.0 it overrides.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#endif
	void AbortFileWrite(FileHandle &handle); // NOLINT(modernize-use-override)
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

	int64_t GetFileSize(FileHandle &handle) override;
	timestamp_t GetLastModifiedTime(FileHandle &handle) override;
	//! Returns headRevisionId. Core documents this as the cache-invalidation
	//! tag used by the HTTP filesystem's caching layer, and Drive's revision
	//! id fits that contract exactly -- so caching integrates properly rather
	//! than being bolted on.
	std::string GetVersionTag(FileHandle &handle) override;

	bool FileExists(const string &filename, optional_ptr<FileOpener> opener = nullptr) override;
	bool DirectoryExists(const string &directory, optional_ptr<FileOpener> opener = nullptr) override;
	void CreateDirectory(const string &directory, optional_ptr<FileOpener> opener = nullptr) override;
	void RemoveDirectory(const string &directory, optional_ptr<FileOpener> opener = nullptr) override;
	bool ListFiles(const string &directory,
	               const std::function<void(const string &, bool)> &callback,
	               FileOpener *opener = nullptr) override;
	void MoveFile(const string &source, const string &target,
	              optional_ptr<FileOpener> opener = nullptr) override;
	void RemoveFile(const string &filename, optional_ptr<FileOpener> opener = nullptr) override;
	//! DuckDB's cleanup of a failed COPY: "remove what I created". A browser
	//! address names a file that existed BEFORE the COPY -- its tmp path maps
	//! to the same id -- so that cleanup must never remove one. It used to:
	//! a failed COPY to an address trashed (or deleted) the user's file.
	//! remove_file() calls RemoveFile and is unaffected.
	bool TryRemoveFile(const string &filename, optional_ptr<FileOpener> opener = nullptr) override;
	vector<OpenFileInfo> Glob(const string &path, FileOpener *opener = nullptr) override;

	void FileSync(FileHandle &handle) override;
	void Seek(FileHandle &handle, idx_t location) override;
	idx_t SeekPosition(FileHandle &handle) override;
	bool CanSeek() override {
		return true;
	}
	bool OnDiskFile(FileHandle &handle) override {
		return false;
	}

	//! Drive cannot truncate or trim in place; both throw.
	void Truncate(FileHandle &handle, int64_t new_size) override;
	bool Trim(FileHandle &handle, idx_t offset_bytes, idx_t length_bytes) override;

	//! R-4 prevention (gdrive_duplicates.hpp): `file_id` was just created by
	//! THIS process as `name` in folder `parent_id`. The next write of that
	//! name looks the file up by id instead of trusting Drive's name listing,
	//! which can lag a fresh create by seconds -- the lag that once made a
	//! second write of a new name create a second file.
	void RememberCreate(const GDriveAuthContext &auth, const std::string &parent_id, const std::string &name,
	                    const std::string &file_id);

private:
	//! Glob's engine. `file_fields` non-empty asks every listing for those
	//! fields too; `items`, when non-null, receives each match with its
	//! metadata (and FileRow, from the same listing).
	//! `include_folders` adds the folders a listing walks to `items` (never to
	//! the returned paths): gdrive_permissions audits folders too.
	vector<OpenFileInfo> GlobImpl(const string &path, optional_ptr<FileOpener> opener, const std::string &file_fields,
	                              std::vector<GDriveItem> *items, bool include_folders = false);

	DatabaseInstance *attached_db = nullptr;

	//! The write path's mkdir -p walk: resolve (and create, mkdir -p) the
	//! parent chain of a PATH uri and probe the leaf. Missing folders reserve
	//! their ids in ONE generateIds, plus the leaf's when `reserve_leaf`.
	//! Shared by OpenFile and CreateNativeFile.
	//! `heal_identical` (gdrive_heal_identical_duplicates): a leaf name shared
	//! by byte-identical files is reduced to the oldest, the rest trashed;
	//! any other duplicate stays an R-4 error.
	GDriveWriteTarget PrepareWriteTarget(GDriveClient &client, const GDriveAuthContext &auth, const GDriveUri &uri,
	                                     const std::string &path, bool reserve_leaf, bool heal_identical);

	//! The id this process created for (parent_id, name) within the recall
	//! window, or empty.
	std::string RecallCreate(const GDriveAuthContext &auth, const std::string &parent_id, const std::string &name);
	void ForgetCreate(const GDriveAuthContext &auth, const std::string &parent_id, const std::string &name);

	//! Resolve a gdrive:// path to metadata, consulting the cache first.
	//!
	//! More than one match is an ERROR naming both file ids and suggesting
	//! the id: form (R-4). Drive permits duplicate names in one folder, so
	//! silently picking one would make query results depend on Drive's
	//! internal ordering -- a bug that reproduces only sometimes.
	DriveFileMeta ResolveOrThrow(optional_ptr<FileOpener> context, const GDriveUri &uri);

	//! R-4 applies to LISTING too, not just resolution.
	//!
	//! Glob and ListFiles return paths, and two siblings sharing a name
	//! produce two identical paths -- indistinguishable to the caller, and
	//! ambiguous again when one is later opened. Deferring the error to open
	//! time means a scan can half-succeed.
	//!
	//! Rule: when a listing contains duplicate sibling names, emit the
	//! `gdrive://id:<fileId>` form for the affected entries so every returned
	//! path addresses exactly one file. Unambiguous entries keep their
	//! readable path form.
	static std::string DisambiguatePath(const std::string &parent_path,
	                                    const DriveFileMeta &meta, bool name_is_ambiguous);

	GDrivePathCache cache;
	GDriveBlockCache blocks;

	mutex recent_creates_lock;
	RecentCreates recent_creates;

	//! Re-resolve a handle whose cached file id has gone dead. See the .cpp.
	//! Takes the base handle: GDriveFileHandleImpl lives in the private
	//! gdrive_internal.hpp, which this public contract must not depend on.
	bool TryRecoverStaleHandle(GDriveFileHandle &handle);

	//! The block-cache read strategy, split out so Read() can wrap it in a
	//! single stale-id retry. Sets `not_found` when a fetch failed
	//! specifically with NOT_FOUND, because ThrowGDriveError erases the kind
	//! into a DuckDB exception type and the caller must not match on text.
	//! Base handle for the same reason as above.
	void ReadViaBlockCache(GDriveFileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location, bool &not_found);
};

} // namespace gdrive
} // namespace duckdb
