#define DUCKDB_EXTENSION_MAIN

#include "gdrive_extension.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "gdrive_filesystem.hpp"
#include "gdrive_files_functions.hpp"
#include "gdrive_internal.hpp"
#include "gdrive_permissions_functions.hpp"
#include "gdrive_versions.hpp"
#include "gdrive_sheets_functions.hpp"
#include "gdrive_changes.hpp"
#include "gdrive_stats.hpp"
#include "gdrive_version.hpp"
#include "gdrive_vfs_functions.hpp"

#ifndef EMSCRIPTEN
#include "telemetry_duckdb.hpp"
#endif

#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "gdrive_banner.hpp"

// Deliberately outside namespace duckdb: the banner library is DuckDB-agnostic
// and the guarded filesystem methods refer to this object.
// The version comes from GdriveVersionCString(): a copied literal had left
// the banner announcing "0.1.0" while the extension was at 2026.09.26.
const datazoo::BannerInfo GDRIVE_BANNER {"gdrive", duckdb::gdrive::GdriveVersionCString(),
                                         "https://github.com/DataZooDE/duckdb-gdrive"};

namespace duckdb {

// ---------------------------------------------------------------------------
// RegisterGDriveSecrets: the `gdrive` secret type + its providers (T1.A,
// src/gdrive_secret.cpp -- not this track's file set). That track has not
// published a header for it, so it is forward-declared here rather than
// guessed at through an #include this track does not own; the signature
// matches the call site the task brief fixes.
//
// RegisterGDriveStats comes from gdrive_stats.hpp (S-4.1, src/gdrive_stats.cpp
// + src/gdrive_client.cpp), which DOES exist and is included directly above.
// ---------------------------------------------------------------------------
namespace gdrive {
void RegisterGDriveSecrets(ExtensionLoader &loader);
} // namespace gdrive

static void GdriveVersionScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	auto version = gdrive::GdriveVersion();
	ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, version);
}

static void LoadInternal(ExtensionLoader &loader) {
#ifndef EMSCRIPTEN
	// Anonymous usage telemetry -- same key, library and opt-out paths as
	// ../erpl, ../erpl-web, ../quack-oauth.
	// Before any event: none is sent while enable_external_access is false.
	FollowExternalAccess(loader.GetDatabaseInstance());
	PostHogTelemetry::Instance().SetAPIKey("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t");
	PostHogTelemetry::Instance().SetProduct("gdrive", gdrive::GdriveVersion(), "oss");
	PostHogTelemetry::Instance().AssociateGroup("deployment", PostHogTelemetry::GetDistinctId());
	PostHogTelemetry::Instance().CaptureExtensionLoad("gdrive", gdrive::GdriveVersion());
	// The opt-out the CMake comment and the docs promise. It was never
	// registered, so `SET gdrive_telemetry_enabled = false` failed and only
	// DATAZOO_DISABLE_TELEMETRY worked. Registered like the sibling DataZoo
	// extensions (anofox-*, erpl, sharepoint) do.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_telemetry_enabled", "Enable or disable anonymous usage telemetry for the gdrive extension.",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true), [](ClientContext &, SetScope, Value &parameter) {
		    PostHogTelemetry::Instance().SetEnabled(BooleanValue::Get(parameter));
	    });
#endif

	{
		CreateScalarFunctionInfo info(
		    ScalarFunction("gdrive_version", {}, LogicalType::VARCHAR, GdriveVersionScalar));
		FunctionDescription d;
		d.description = "Returns the version of the loaded gdrive extension.";
		d.examples = {"SELECT gdrive_version()"};
		d.categories = {"gdrive", "meta"};
		info.descriptions.push_back(std::move(d));
		loader.RegisterFunction(std::move(info));
	}

	// The extension point (HLD section 2): everything layered on DuckDB's
	// filesystem -- read_parquet, read_csv, COPY, glob, ATTACH -- inherits
	// gdrive:// from here without knowing it exists. Registered once; the
	// filesystem object spans every ClientContext for the life of the
	// DatabaseInstance (see the CacheKey security note in
	// gdrive_filesystem.hpp for why that matters).
	{
		auto fs = make_uniq<gdrive::GDriveFileSystem>();
		// The table functions find the filesystem (and its path cache) here.
		fs->AttachToDatabase(loader.GetDatabaseInstance());
		loader.GetDatabaseInstance().GetFileSystem().RegisterSubSystem(std::move(fs));
	}

	// D-6: RemoveFile trashes by default; this opts into permanent
	// files.delete. Trash is recoverable, which is the safer default on a
	// user's own Drive -- a table-format cleanup routine deleting the wrong
	// thing permanently is not.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_permanent_delete",
	    "RemoveFile permanently deletes instead of moving to trash (default: false, trash).",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false));

	// R-4 repair (gdrive_duplicates.hpp): a WRITE to a name that several
	// byte-identical files share keeps the oldest and trashes the rest, instead
	// of refusing the path forever. Copies that differ are never touched.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_heal_identical_duplicates",
	    "A write to a name shared by byte-identical files keeps the oldest and trashes the others (default: true).",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true));

	// B-1 / D-10: an explicit override for Application Default Credentials
	// discovery, used by PROVIDER credential_chain.
	//
	// Two reasons this exists rather than relying on the environment alone.
	// A DuckDB session cannot set an environment variable for itself, so
	// without this there is no way to point one connection at a different
	// credential -- and no deterministic way to test the not-found path,
	// which would otherwise depend on whether the machine running the suite
	// happens to have a gcloud login.
	//
	// Takes precedence over GOOGLE_APPLICATION_CREDENTIALS and CLOUDSDK_CONFIG.
	// The empty default means "resolve normally".
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_adc_file",
	    "Path to an Application Default Credentials JSON file, overriding normal discovery "
	    "for PROVIDER credential_chain. Empty (default) resolves GOOGLE_APPLICATION_CREDENTIALS, "
	    "then CLOUDSDK_CONFIG, then the well-known gcloud location.",
	    LogicalType::VARCHAR, Value(""));

	// D-7: Docs export to text/plain by default; text/markdown is not
	// byte-stable across exports, which would make GetVersionTag-keyed
	// caching lie. Sheets always export to text/csv regardless of this
	// setting.
	// Validated on SET: any other value used to fall back to text/plain
	// silently, so a user asking for PDF got text without a word.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_docs_export_mime",
	    "MIME type to export application/vnd.google-apps.document files as: 'text/plain' (default), "
	    "'text/markdown', 'text/html', 'application/pdf', 'application/rtf', "
	    "'application/vnd.openxmlformats-officedocument.wordprocessingml.document' (docx), "
	    "'application/vnd.oasis.opendocument.text', 'application/epub+zip' or 'application/zip' (HTML). "
	    "Sheets always export to text/csv.",
	    LogicalType::VARCHAR, Value("text/plain"), [](ClientContext &, SetScope, Value &parameter) {
		    if (!gdrive::IsDocsExportMime(parameter.ToString())) {
			    throw InvalidInputException("gdrive_docs_export_mime: '%s' is not a format Drive exports a Doc "
			                                "to (e.g. 'text/plain', 'text/markdown', 'application/pdf')",
			                                parameter.ToString());
		    }
	    });

	// An OPT-IN correctness/latency trade, off by default.
	//
	// Opening a file whose path came from the cache costs one files.get
	// (~270 ms) purely to confirm size and headRevisionId are current. That
	// confirmation is only meaningful if the file can be overwritten in place.
	// A lakehouse data path is the case where it cannot: DuckLake, Iceberg and
	// Delta all write NEW files and never rewrite one, so the check can never
	// find anything, and it is paid per file per query -- a snapshot spanning
	// 50 data files pays 50 of them.
	//
	// Declaring such a prefix immutable removes the call. Declaring a prefix
	// that DOES get rewritten in place is a correctness bug the extension
	// cannot detect for you: Drive keeps a file's id across an overwrite, so
	// there is no 404 to catch, and Drive offers neither an ETag nor a working
	// If-Match (verified against the live API 2026-08-01) that we could use
	// to validate cheaply. It will read the old size and serve blocks from the
	// old revision, silently. Hence: opt-in, per prefix, never a default.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_immutable_prefixes",
	    "Comma-separated gdrive:// path prefixes whose files are never overwritten in place "
	    "(e.g. a DuckLake DATA_PATH). Skips the per-open metadata refresh for them. Matching is "
	    "on whole path segments. Empty (the default) disables it. Declaring a prefix whose files "
	    "ARE rewritten in place causes stale reads that cannot be detected.",
	    LogicalType::VARCHAR, Value(""));

	// REQ-NF-01. Drive's media endpoint costs ~1.2 s per request REGARDLESS
	// of size -- a 1 KB read and a 1 MB read measure the same, and the whole
	// 87 MB benchmark file in one request takes 2.06 s. So on Drive the
	// winning move is the opposite of the usual one: fetch MORE per request,
	// in FEWER requests, and share the result between threads.
	//
	// 0 disables the cache and restores exact ranged reads (lower memory,
	// far more requests).
	// Streaming writes: a write handle holds at most one chunk in memory. A
	// file up to this size is uploaded in one request on close; a larger one
	// streams through a resumable upload session, chunk by chunk, as it is
	// written. Drive needs every non-final chunk to be a 256-KiB multiple.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_upload_chunk_bytes",
	    "Upload chunk size, and the most memory one file being written holds (default 16 MiB; rounded down "
	    "to a multiple of 256 KiB, at most 1 GiB). Files up to this size upload in one request on close; "
	    "larger ones stream through a resumable upload session as they are written.",
	    LogicalType::UBIGINT, Value::UBIGINT(16ULL * 1024 * 1024));

	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_block_size_bytes",
	    "Block size for cached reads (default 16 MiB, 0 to disable and read exact ranges). "
	    "Drive charges roughly the same for a 1 KB and a 16 MB request, so larger blocks "
	    "trade bandwidth for far fewer round trips.",
	    LogicalType::UBIGINT, Value::UBIGINT(16ULL * 1024 * 1024));

	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_block_cache_bytes",
	    "Total memory the shared block cache may hold (default 256 MiB). Least-recently-used "
	    "blocks are evicted above this. Shared by all files and all threads.",
	    LogicalType::UBIGINT, Value::UBIGINT(256ULL * 1024 * 1024));

	// S-2.11. The path->id map had no bound at all: entries were removed only
	// by explicit invalidation, so a long-lived process globbing many folders
	// grew it forever. 0 restores that unbounded behaviour deliberately.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_path_cache_entries",
	    "Maximum path->file-id mappings to cache (default 4096, 0 for unbounded). "
	    "Least-recently-used entries are dropped above this; a dropped mapping just "
	    "costs one files.list per segment to rebuild.",
	    LogicalType::UBIGINT, Value::UBIGINT(4096));

	// Testing aid: cap how long a minted token is trusted, so a handle
	// outliving its token (a long scan, an ATTACH) is exercisable in seconds
	// instead of an hour. 0 = Google's own lifetime. Same knob as
	// duckdb-sharepoint's sharepoint_debug_token_max_age_seconds.
	loader.GetDatabaseInstance().config.AddExtensionOption(
	    "gdrive_debug_token_max_age_seconds",
	    "TESTING ONLY: treat access tokens as expiring after at most this many seconds (0 = their real "
	    "lifetime).",
	    LogicalType::BIGINT, Value::BIGINT(0));

	gdrive::RegisterGDriveSecrets(loader);
	gdrive::RegisterGDriveStats(loader);
	gdrive::RegisterFileFunctions(loader);
	gdrive::RegisterPermissionFunctions(loader);
	gdrive::RegisterVersionFunctions(loader);
	gdrive::RegisterSheetsFunctions(loader);
	gdrive::RegisterChangeFunctions(loader);

	// remove_file()/move_file(): the two FileSystem operations SQL never got.
	// Registered here for want of a better home -- they are scheme-generic and
	// know nothing about Drive (see gdrive_vfs_functions.hpp).
	gdrive::RegisterVfsFunctions(loader);

	datazoo::RegisterBannerOption(loader);
	// Last, so a load that fails earlier never advertises itself. Silent unless
	// stderr is a terminal and the ~/.duckdb stamp is over a day old.
	datazoo::ShowBanner(GDRIVE_BANNER);
}

void GdriveExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

string GdriveExtension::Name() {
	return "gdrive";
}

string GdriveExtension::Version() const {
	return gdrive::GdriveVersion();
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(gdrive, loader) {
	duckdb::LoadInternal(loader);
}
}
