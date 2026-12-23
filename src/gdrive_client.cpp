// S-2.2 / S-2.5 / part of S-4.1 -- the Drive API v3 transport.
//
// See src/include/gdrive_client.hpp for the frozen contract and rationale,
// and CLAUDE.md's decision D-1 (real Drive is the
// only integration target, no fake server, no HTTP replay) for why this file
// has no Catch2 coverage of its networking behaviour.
//
// Deliberately has ZERO #include of duckdb.hpp or any duckdb/... header: the
// frozen GDriveClient interface never needs a ClientContext (only forward-
// declares it). That, plus the GDRIVE_CLIENT_PURE_ONLY guard below, is what
// lets test/cpp/test_client.cpp pull this file in directly (via #include of
// this .cpp as a single translation unit -- CMakeLists.txt's PURE_SOURCES
// list is a fixed, explicit list we are not allowed to edit, so this is the
// only way to Catch2-test this file's pure pieces without a build-system
// change) and exercise them -- URL/field-mask/Range building, ParseFileMeta,
// ParseFileList -- with no DuckDB linkage at all.
//
// IMPORTANT: duckdb's vendored httplib.hpp is NOT a drop-in for upstream
// cpp-httplib -- it is implemented in terms of duckdb::InternalException and
// duckdb_re2::Regex, both of which only exist once linked against DuckDB
// (confirmed the hard way: linking it into the Catch2 binary, which links no
// DuckDB code at all, fails with undefined references to both). So the
// networking section below -- everything that #includes httplib.hpp, i.e.
// GDriveClientImpl and its supporting retry/multipart helpers -- is compiled
// out under GDRIVE_CLIENT_PURE_ONLY. test_client.cpp defines that macro
// before including this file; the real extension build (this file compiled
// normally as part of DUCKDB_SOURCES, already listed in CMakeLists.txt) never
// defines it, so it gets everything.
#include "gdrive_client.hpp"
#include "gdrive_errors.hpp"

#include <cstdint>
#include <picojson/picojson.h>

#include <cstdlib>
#include <sstream>

namespace duckdb {
namespace gdrive {

// ---------------------------------------------------------------------------
// DriveFileMeta / DriveCallStats -- method bodies for the frozen struct
// declarations in gdrive_client.hpp.
// ---------------------------------------------------------------------------

namespace {
constexpr const char *kNativeGoogleAppsPrefix = "application/vnd.google-apps.";
constexpr const char *kFolderMimeType = "application/vnd.google-apps.folder";
} // namespace

bool DriveFileMeta::IsFolder() const {
	return mime_type == kFolderMimeType;
}

bool DriveFileMeta::IsNativeGoogleFormat() const {
	// Every vnd.google-apps.* type has no byte stream EXCEPT the folder type,
	// which is not a "format" with an export mapping at all -- it is handled
	// via IsFolder()/directory operations, never via files.export.
	if (mime_type.rfind(kNativeGoogleAppsPrefix, 0) != 0) {
		return false;
	}
	return mime_type != kFolderMimeType;
}

int64_t DriveCallStats::Total() const {
	// Deliberately excludes cache_hits/cache_misses (not Drive API calls) and
	// `retries` (a retry is already counted once in whichever kind counter it
	// belongs to -- see GDriveClientImpl::ExecuteWithRetry, which increments
	// the kind counter on every attempt including retries, so Total() below
	// already reflects the true round-trip count Google would see, which is
	// exactly what the R-1 amplification measurement needs). Likewise
	// auth_refresh (the re-send is counted in its kind) and token_request
	// (a token endpoint, not the Drive API). Resumable-session PUTs (chunks
	// and status queries) and cancels are real round trips too; the buffer
	// peak is a gauge and is not.
	return files_get + files_list + files_media + files_export + files_create + files_update + files_delete +
	       generate_ids + upload_chunks + upload_status_queries + upload_aborts + permissions_list + revisions_list +
	       revisions_media + changes_list + drives_list + sheets_get + sheets_update + sheets_append;
}

// ---------------------------------------------------------------------------
// Pure helpers -- URL encoding, field masks, Range header, JSON parsing.
// Not in an anonymous namespace: test/cpp/test_client.cpp includes this file
// directly (see file header comment) and calls these by name, tagged [client].
// ---------------------------------------------------------------------------

namespace internal {

std::string UrlEncode(const std::string &value) {
	static const char *hex = "0123456789ABCDEF";
	std::string out;
	out.reserve(value.size());
	for (unsigned char c : value) {
		if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			out.push_back(static_cast<char>(c));
		} else {
			out.push_back('%');
			out.push_back(hex[(c >> 4) & 0xF]);
			out.push_back(hex[c & 0xF]);
		}
	}
	return out;
}

//! The exact field mask REQ-NF-01 requires for a single file resource: no
//! more, no less than what the extension actually consumes.
std::string FileFieldsMask() {
	// contentRestrictions(readOnly): a LOCKED file must not be replaced --
	// COPY's tmp-file-then-move would otherwise trash it and move the new
	// bytes in, which Drive allows (found live 2026-11-13). Drive omits the
	// field for an unlocked file, so it costs nothing on the common path.
	return "id,name,mimeType,size,modifiedTime,headRevisionId,trashed,contentRestrictions(readOnly)";
}

//! Same fields, nested under a files.list response's `files` array, plus
//! nextPageToken so pagination can be followed.
std::string ListFieldsMask() {
	return "nextPageToken,files(" + FileFieldsMask() + ")";
}

//! `Range: bytes=start-end`, inclusive per HTTP semantics. end < 0 means "to
//! end of file" -- omit the end value entirely rather than writing a
//! sentinel, which is what "bytes=start-" means to a real HTTP server.
std::string BuildRangeHeader(int64_t start, int64_t end) {
	std::ostringstream oss;
	oss << "bytes=" << start << "-";
	if (end >= 0) {
		oss << end;
	}
	return oss.str();
}

//! `supportsAllDrives=true&includeItemsFromAllDrives=true` on every single
//! call -- requirement 1. `includeItemsFromAllDrives` is documented by Google
//! as meaningful only for files.list, but sending it unconditionally (rather
//! than threading a per-call-kind exception through every call site) is
//! simpler and Drive ignores parameters it does not recognise for a given
//! endpoint; the alternative (a caller forgetting it on the one endpoint that
//! needs it) is the actual failure mode this requirement exists to prevent.
std::string AllDrivesParams() {
	return "supportsAllDrives=true&includeItemsFromAllDrives=true";
}

} // namespace internal

std::string AllDrivesQuery() {
	return internal::AllDrivesParams();
}

std::string QueryEncode(const std::string &value) {
	return internal::UrlEncode(value);
}

using internal::AllDrivesParams;
using internal::BuildRangeHeader;
using internal::FileFieldsMask;
using internal::ListFieldsMask;
using internal::UrlEncode;

namespace {

//! Best-effort string extraction; absent/wrong-typed fields are left as the
//! caller's default rather than treated as a parse failure -- Drive's field
//! mask means most responses only carry the fields we asked for, but a
//! partial or defensively-parsed response should still yield what it can.
bool GetString(const picojson::object &obj, const char *key, std::string &out) {
	auto it = obj.find(key);
	if (it == obj.end() || !it->second.is<std::string>()) {
		return false;
	}
	out = it->second.get<std::string>();
	return true;
}

//! Drive's `size` field is a string-encoded int64 in the JSON wire format
//! (Google's convention for values that may exceed a JS safe integer), so it
//! must be parsed from a string, not read as a JSON number.
bool GetInt64FromString(const picojson::object &obj, const char *key, int64_t &out) {
	std::string s;
	if (!GetString(obj, key, s) || s.empty()) {
		return false;
	}
	errno = 0;
	char *end = nullptr;
	long long v = std::strtoll(s.c_str(), &end, 10);
	if (end == s.c_str() || errno == ERANGE) {
		return false;
	}
	out = static_cast<int64_t>(v);
	return true;
}

bool ParseFileMetaObject(const picojson::object &obj, DriveFileMeta &out) {
	// `id` is the one field whose absence means "this is not a file resource
	// at all" (an error body, a malformed payload, ...) -- everything else is
	// optional-ish and defaults sensibly.
	if (!GetString(obj, "id", out.id)) {
		return false;
	}
	GetString(obj, "name", out.name);
	GetString(obj, "mimeType", out.mime_type);
	GetString(obj, "modifiedTime", out.modified_time);
	GetString(obj, "headRevisionId", out.head_revision_id);
	{
		auto it = obj.find("trashed");
		out.trashed = it != obj.end() && it->second.is<bool>() && it->second.get<bool>();
	}
	out.locked = false;
	{
		auto it = obj.find("contentRestrictions");
		if (it != obj.end() && it->second.is<picojson::array>()) {
			for (auto &r : it->second.get<picojson::array>()) {
				if (!r.is<picojson::object>()) {
					continue;
				}
				const auto &ro = r.get<picojson::object>();
				auto f = ro.find("readOnly");
				if (f != ro.end() && f->second.is<bool>() && f->second.get<bool>()) {
					out.locked = true;
				}
			}
		}
	}
	int64_t size = -1;
	if (GetInt64FromString(obj, "size", size)) {
		out.size = size;
	} else {
		out.size = -1;
	}
	return true;
}

} // namespace

//! The ids of a files.generateIds response: {"ids":["...", ...]}.
//!
//! Pure, and deliberately placed with the other parsers so test_client.cpp
//! can exercise it without any DuckDB linkage.
bool ParseGeneratedFileIds(const std::string &json, std::size_t count, std::vector<std::string> &out) {
	out.clear();
	picojson::value root;
	if (!picojson::parse(root, json).empty() || !root.is<picojson::object>()) {
		return false;
	}
	const auto &obj = root.get<picojson::object>();
	auto it = obj.find("ids");
	if (it == obj.end() || !it->second.is<picojson::array>()) {
		return false;
	}
	for (const auto &v : it->second.get<picojson::array>()) {
		if (!v.is<std::string>() || v.get<std::string>().empty()) {
			out.clear();
			return false;
		}
		out.push_back(v.get<std::string>());
	}
	if (out.size() != count) {
		out.clear();
		return false;
	}
	return true;
}

bool ParseNameAndParents(const std::string &json, std::string &name, std::vector<std::string> &parents) {
	name.clear();
	parents.clear();
	picojson::value root;
	if (!picojson::parse(root, json).empty() || !root.is<picojson::object>()) {
		return false;
	}
	const auto &obj = root.get<picojson::object>();
	if (!GetString(obj, "name", name)) {
		return false;
	}
	auto it = obj.find("parents");
	if (it != obj.end() && it->second.is<picojson::array>()) {
		for (const auto &v : it->second.get<picojson::array>()) {
			if (v.is<std::string>()) {
				parents.push_back(v.get<std::string>());
			}
		}
	}
	return true;
}

bool ParseFileMeta(const std::string &json_object, DriveFileMeta &out) {
	picojson::value root;
	std::string parse_err = picojson::parse(root, json_object);
	if (!parse_err.empty() || !root.is<picojson::object>()) {
		return false;
	}
	return ParseFileMetaObject(root.get<picojson::object>(), out);
}

bool ParseFileList(const std::string &json_body, std::vector<DriveFileMeta> &out, std::string &next_page_token) {
	out.clear();
	next_page_token.clear();

	picojson::value root;
	std::string parse_err = picojson::parse(root, json_body);
	if (!parse_err.empty() || !root.is<picojson::object>()) {
		return false;
	}
	const auto &top = root.get<picojson::object>();

	auto token_it = top.find("nextPageToken");
	if (token_it != top.end() && token_it->second.is<std::string>()) {
		next_page_token = token_it->second.get<std::string>();
	}

	auto files_it = top.find("files");
	if (files_it == top.end()) {
		// No `files` key at all is still a well-formed (empty) listing, not a
		// parse failure -- an empty folder's files.list response omits the key.
		return true;
	}
	if (!files_it->second.is<picojson::array>()) {
		return false;
	}
	const auto &arr = files_it->second.get<picojson::array>();
	out.reserve(arr.size());
	for (const auto &entry : arr) {
		if (!entry.is<picojson::object>()) {
			continue;
		}
		DriveFileMeta meta;
		if (ParseFileMetaObject(entry.get<picojson::object>(), meta)) {
			out.push_back(std::move(meta));
		}
	}
	return true;
}

} // namespace gdrive
} // namespace duckdb

// ---------------------------------------------------------------------------
// Everything below this line does real network I/O (or supports it) and is
// compiled out of the pure-logic test build. See the file header comment for
// why: duckdb's vendored httplib.hpp needs duckdb linked in, which the
// Catch2 binary does not do.
// ---------------------------------------------------------------------------
#ifndef GDRIVE_CLIENT_PURE_ONLY

#include "gdrive_auth.hpp"
#include "gdrive_stats.hpp"
#include "gdrive_token_policy.hpp"
#include "gdrive_trace.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"
#include "gdrive_sigpipe.hpp"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

namespace duckdb {
namespace gdrive {

// ---------------------------------------------------------------------------
// Process-wide stats aggregate (gdrive_stats.hpp). A function-local static
// behind a mutex -- simplest thing that works for "one DuckDB process talks
// to one Drive account", which is the only case there is today. If a future
// multi-database-instance-per-process scenario needs isolation, this is the
// seam to key by DatabaseInstance rather than being process-global; not
// needed now and would be speculative complexity today.
// ---------------------------------------------------------------------------

namespace {
struct GlobalStatsBox {
	std::mutex mu;
	DriveCallStats stats;
};

GlobalStatsBox &Box() {
	static GlobalStatsBox box;
	return box;
}

void RecordGlobalCall(int64_t DriveCallStats::*counter) {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats.*counter += 1;
}

void RecordGlobalRetry() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats.retries += 1;
}

void RecordGlobalAuthRefresh() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats.auth_refresh += 1;
}
} // namespace

void RecordGlobalUploadBufferPeak(uint64_t bytes) {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	if (static_cast<int64_t>(bytes) > box.stats.upload_buffer_peak_bytes) {
		box.stats.upload_buffer_peak_bytes = static_cast<int64_t>(bytes);
	}
}

DriveCallStats GetGlobalDriveCallStats() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	return box.stats;
}

void ResetGlobalDriveCallStats() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats = DriveCallStats();
}

// A GAUGE, not a counter, and therefore deliberately NOT part of
// DriveCallStats: ResetGlobalDriveCallStats() must not zero it, because the
// cache would still be holding those entries and gdrive_stats() would then
// report a size that is simply false.
std::atomic<uint64_t> &PathCacheGauge() {
	static std::atomic<uint64_t> gauge {0};
	return gauge;
}

void SetGlobalPathCacheEntries(uint64_t entries) {
	PathCacheGauge().store(entries, std::memory_order_relaxed);
}

uint64_t GetGlobalPathCacheEntries() {
	return PathCacheGauge().load(std::memory_order_relaxed);
}

void IncrementGlobalCacheHit() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats.cache_hits += 1;
}

void IncrementGlobalCacheMiss() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats.cache_misses += 1;
}

void IncrementGlobalTokenRequest() {
	auto &box = Box();
	std::lock_guard<std::mutex> guard(box.mu);
	box.stats.token_request += 1;
}

// ---------------------------------------------------------------------------
// GDriveClientImpl -- the concrete transport.
// ---------------------------------------------------------------------------

namespace {

constexpr const char *kDriveHost = "www.googleapis.com";
constexpr int kDrivePort = 443;

// Retry policy (requirement 6): bounded, jittered exponential backoff.
//   - Up to kMaxAttempts total HTTP attempts per logical call (1 initial +
//     up to kMaxAttempts-1 retries), plus at most ONE re-send after a 401
//     with a refreshed token, which does not count against the budget.
//   - Base delay kInitialBackoffMs, doubling each attempt, capped at
//     kMaxBackoffMs.
//   - +/-25% jitter, so concurrent callers hitting the same transient
//     failure don't retry in lockstep (thundering herd).
//   - When Drive supplies a Retry-After, the computed delay is never allowed
//     to be shorter than it.
//   - Only TRANSIENT (5xx) and RATE_LIMIT (429) are retried. Any other 4xx is
//     the caller's problem (bad query, bad field mask, auth, permissions,
//     not-found) and retrying it would just waste 4 more round trips arriving
//     at the same answer.
constexpr int kMaxAttempts = 5;
constexpr int kInitialBackoffMs = 500;
constexpr int kMaxBackoffMs = 20000;

void SleepBackoff(int attempt_number_one_based, int retry_after_seconds) {
	// attempt_number_one_based is the attempt that just failed (1, 2, 3, ...);
	// the delay before the NEXT attempt doubles each time starting at
	// kInitialBackoffMs.
	long long base = static_cast<long long>(kInitialBackoffMs) << (attempt_number_one_based - 1);
	if (base > kMaxBackoffMs || base <= 0) {
		base = kMaxBackoffMs;
	}
	static thread_local std::mt19937 rng(std::random_device {}());
	std::uniform_real_distribution<double> jitter(0.75, 1.25);
	long long delay_ms = static_cast<long long>(static_cast<double>(base) * jitter(rng));
	long long retry_after_ms = static_cast<long long>(retry_after_seconds) * 1000;
	if (retry_after_ms > delay_ms) {
		delay_ms = retry_after_ms;
	}
	if (delay_ms > 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
	}
}

std::string BuildMultipartBoundary() {
	static thread_local std::mt19937 rng(std::random_device {}());
	std::uniform_int_distribution<int> dist(0, 15);
	static const char *hex = "0123456789abcdef";
	std::string out = "gdrive_ext_boundary_";
	for (int i = 0; i < 24; ++i) {
		out.push_back(hex[dist(rng)]);
	}
	return out;
}

//! Google's "multipart" upload type: one request containing a JSON metadata
//! part and a media part. This is NOT the full chunked resumable-upload
//! session protocol (initiate -> series of PUTs with Content-Range) that the
//! frozen header's doc comment on Upload() calls "resumable" -- it is a
//! deliberate simplification for a first working transport. It works
//! correctly for whole-file uploads of the sizes this extension's write path
//! produces (HLD section 7: buffered-then-uploaded-once), but does not get
//! resumability across a dropped connection on a very large upload. Flagged
//! in the report as follow-up work once live credentials exist to test the
//! larger-file path.
std::string BuildMultipartBody(const std::string &boundary, const std::string &metadata_json,
                                const std::string &content_type, const std::string &data) {
	std::ostringstream body;
	body << "--" << boundary << "\r\n";
	body << "Content-Type: application/json; charset=UTF-8\r\n\r\n";
	body << metadata_json << "\r\n";
	body << "--" << boundary << "\r\n";
	body << "Content-Type: " << (content_type.empty() ? "application/octet-stream" : content_type) << "\r\n\r\n";
	body << data << "\r\n";
	body << "--" << boundary << "--\r\n";
	return body.str();
}

//! Minimal JSON string-escaping sufficient for the handful of values (file
//! names, ids) that end up embedded in a metadata part or a PATCH body here.
//! Not a general-purpose JSON writer -- picojson only gives us a parser API
//! we use for that, so hand-rolling escaping for the few string values we
//! ever emit is simpler than pulling in a JSON serializer for four call sites.
std::string JsonEscape(const std::string &s) {
	std::string out;
	out.reserve(s.size() + 8);
	for (char c : s) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (static_cast<unsigned char>(c) < 0x20) {
				char buf[8];
				std::snprintf(buf, sizeof(buf), "\\u%04x", c);
				out += buf;
			} else {
				out.push_back(c);
			}
		}
	}
	return out;
}

} // namespace

class GDriveClientImpl : public GDriveClient {
public:
	GDriveClientImpl(std::shared_ptr<GDriveTokenSource> tokens, std::string drive_id, std::string quota_project_id = "")
	    : tokens_(std::move(tokens)), drive_id_(std::move(drive_id)),
	      quota_project_id_(std::move(quota_project_id)) {
	}

	DriveResponse GetMetadata(const std::string &file_id) override {
		std::string path = "/drive/v3/files/" + UrlEncode(file_id) + "?fields=" + UrlEncode(FileFieldsMask()) + "&" +
		                    AllDrivesParams();
		return ExecuteWithRetry(HttpMethod::GET, path, {}, "", "", &DriveCallStats::files_get, {200});
	}

	DriveResponse List(const std::string &query, const std::string &page_token,
	                   const std::string &file_fields) override {
		const std::string fields =
		    file_fields.empty() ? ListFieldsMask() : "nextPageToken,files(" + file_fields + ")";
		// Drive's own file objects, kept whole: a caller that asked for more
		// fields than DriveFileMeta holds gets them in the combined body.
		picojson::array files_array;
		std::string token = page_token;
		DriveResponse last;

		// Follows nextPageToken to exhaustion (requirement 2) -- a caller must
		// never observe a partial listing. Each page is a separate counted
		// files_list call; if any page fails, the failure (with whatever was
		// already accumulated discarded) is returned rather than a silently
		// truncated success.
		for (;;) {
			std::ostringstream qs;
			qs << "/drive/v3/files?q=" << UrlEncode(query) << "&pageSize=1000&fields=" << UrlEncode(fields) << "&"
			   << AllDrivesParams();
			if (!drive_id_.empty()) {
				qs << "&corpora=drive&driveId=" << UrlEncode(drive_id_);
			}
			if (!token.empty()) {
				qs << "&pageToken=" << UrlEncode(token);
			}

			last = ExecuteWithRetry(HttpMethod::GET, qs.str(), {}, "", "", &DriveCallStats::files_list, {200});
			if (!last.ok) {
				return last;
			}

			picojson::value page;
			const auto parse_err = picojson::parse(page, last.body);
			if (!parse_err.empty() || !page.is<picojson::object>()) {
				DriveResponse bad;
				bad.ok = false;
				bad.http_status = last.http_status;
				bad.error.kind = GDriveErrorKind::UNKNOWN;
				bad.error.message = "malformed files.list response body";
				return bad;
			}
			auto &top = page.get<picojson::object>();
			auto files_it = top.find("files");
			if (files_it != top.end()) {
				if (!files_it->second.is<picojson::array>()) {
					DriveResponse bad;
					bad.ok = false;
					bad.http_status = last.http_status;
					bad.error.kind = GDriveErrorKind::UNKNOWN;
					bad.error.message = "malformed files.list response body";
					return bad;
				}
				for (auto &f : files_it->second.get<picojson::array>()) {
					if (f.is<picojson::object>()) {
						files_array.push_back(std::move(f));
					}
				}
			}
			std::string next_token;
			auto token_it = top.find("nextPageToken");
			if (token_it != top.end() && token_it->second.is<std::string>()) {
				next_token = token_it->second.get<std::string>();
			}
			if (next_token.empty()) {
				break;
			}
			token = next_token;
		}

		// One body for the fully-paginated result, so the caller's
		// ParseFileList() sees the complete set with an empty next_page_token
		// (there is nothing left to follow).
		picojson::object top;
		top["files"] = picojson::value(files_array);

		DriveResponse out;
		out.ok = true;
		out.http_status = 200;
		out.body = picojson::value(top).serialize();
		return out;
	}

	DriveResponse ApiGet(const std::string &path_and_query, int64_t DriveCallStats::*counter) override {
		return ExecuteWithRetry(HttpMethod::GET, path_and_query, {}, "", "", counter, {200});
	}

	DriveResponse HostRequest(const std::string &host, const std::string &method, const std::string &path_and_query,
	                          const std::string &body, int64_t DriveCallStats::*counter,
	                          bool retry_ambiguous) override {
		HttpMethod m;
		if (method == "GET") {
			m = HttpMethod::GET;
		} else if (method == "POST") {
			m = HttpMethod::POST;
		} else if (method == "PUT") {
			m = HttpMethod::PUT;
		} else if (method == "PATCH") {
			m = HttpMethod::PATCH;
		} else if (method == "DELETE") {
			m = HttpMethod::DELETE_;
		} else {
			DriveResponse bad;
			bad.error.kind = GDriveErrorKind::INVALID_REQUEST;
			bad.error.message = "unsupported HTTP method " + method;
			return bad;
		}
		return ExecuteWithRetry(m, path_and_query, {}, body, body.empty() ? "" : "application/json", counter,
		                        {200, 201, 202, 204}, retry_ambiguous, -1, -1, host);
	}

	DriveResponse Download(const std::string &file_id, int64_t start, int64_t end) override {
		// GDRIVE_TRACE_RANGES predates the span tracer and is kept working:
		// it is quoted in docs/benchmark.md and in shell one-liners. For a
		// timeline use GDRIVE_TRACE_FILE, which covers every call kind rather
		// than media only, and records overlap rather than just duration.
		const bool trace = getenv("GDRIVE_TRACE_RANGES") != nullptr;
		auto t0 = std::chrono::steady_clock::now();
		auto out = ExecuteWithRetry(HttpMethod::GET,
		                            "/drive/v3/files/" + UrlEncode(file_id) + "?alt=media&" + AllDrivesParams(),
		                            {{"Range", BuildRangeHeader(start, end)}}, "", "",
		                            &DriveCallStats::files_media, {200, 206}, /*retry_non_idempotent=*/false,
		                            /*trace_range_off=*/start, /*trace_range_len=*/end - start + 1);
		if (trace) {
			auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
			              .count();
			fprintf(stderr, "GDRIVE_RANGE off=%lld len=%lld ms=%lld\n", (long long)start,
			        (long long)(end - start + 1), (long long)ms);
		}
		return out;
	}

	DriveResponse DownloadRevision(const std::string &file_id, const std::string &revision_id, int64_t start,
	                               int64_t end) override {
		return ExecuteWithRetry(HttpMethod::GET,
		                        "/drive/v3/files/" + UrlEncode(file_id) + "/revisions/" + UrlEncode(revision_id) +
		                            "?alt=media&" + AllDrivesParams(),
		                        {{"Range", BuildRangeHeader(start, end)}}, "", "", &DriveCallStats::revisions_media,
		                        {200, 206}, /*retry_non_idempotent=*/false, /*trace_range_off=*/start,
		                        /*trace_range_len=*/end - start + 1);
	}

	DriveResponse DownloadUnused(const std::string &file_id, int64_t start, int64_t end) {
		std::string path =
		    "/drive/v3/files/" + UrlEncode(file_id) + "?alt=media&" + AllDrivesParams();
		std::vector<std::pair<std::string, std::string>> headers = {{"Range", BuildRangeHeader(start, end)}};
		// Both 200 (server chose to ignore Range, e.g. whole small file) and
		// 206 (Partial Content, the normal case) are success -- requirement 4.
		return ExecuteWithRetry(HttpMethod::GET, path, headers, "", "", &DriveCallStats::files_media, {200, 206});
	}

	DriveResponse Export(const std::string &file_id, const std::string &mime_type) override {
		// files.export does not support Range (HLD section 6) -- no Range
		// header is ever sent here, by design, not by omission.
		std::string path = "/drive/v3/files/" + UrlEncode(file_id) + "/export?mimeType=" + UrlEncode(mime_type) +
		                    "&" + AllDrivesParams();
		return ExecuteWithRetry(HttpMethod::GET, path, {}, "", "", &DriveCallStats::files_export, {200});
	}

	DriveResponse GenerateFileIds(int count) override {
		std::string path = "/drive/v3/files/generateIds?count=" + std::to_string(count) + "&space=drive&" +
		                   AllDrivesParams();
		return ExecuteWithRetry(HttpMethod::GET, path, {}, "", "", &DriveCallStats::generate_ids, {200});
	}

	DriveResponse Upload(const std::string &file_id, const std::string &parent_id, const std::string &name,
	                     const std::string &content_type, const std::string &data,
	                     const std::string &reserved_id) override {
		// BUG FIX (live run 2026-07-26): `content_type` is a real MIME type
		// for every caller EXCEPT MutateCreateDirectory, which passes Drive's
		// pseudo-type "application/vnd.google-apps.folder" -- not a valid
		// media type for uploaded bytes, because a folder has no bytes at
		// all. Passing it as the *media part's* Content-Type (the old
		// behaviour) makes Google reject the whole request with "Invalid
		// MIME type provided for the uploaded content." even though the
		// metadata part is perfectly well-formed. Folder creation needs no
		// media part whatsoever -- Drive learns the type from metadata's
		// "mimeType" field -- so it is sent as a plain JSON files.create,
		// never as a multipart upload.
		const bool is_folder_create = content_type == kFolderMimeType;

		std::ostringstream metadata;
		metadata << "{";
		bool first = true;
		if (!name.empty()) {
			metadata << "\"name\":\"" << JsonEscape(name) << "\"";
			first = false;
		}
		if (!parent_id.empty() && file_id.empty()) {
			// Parents are only set on create; files.update (an existing file
			// being overwritten) leaves parents untouched here -- MoveFile is
			// the dedicated path for changing parents (requirement: don't
			// conflate "write new content" with "move").
			if (!first) {
				metadata << ",";
			}
			metadata << "\"parents\":[\"" << JsonEscape(parent_id) << "\"]";
			first = false;
		}
		if (is_folder_create) {
			if (!first) {
				metadata << ",";
			}
			metadata << "\"mimeType\":\"" << JsonEscape(content_type) << "\"";
			first = false;
		}
		if (!reserved_id.empty() && file_id.empty()) {
			// A CREATE with a pre-reserved id. Drive rejects a second create
			// with the same id (409), which is exactly what makes the request
			// safe to retry -- see GenerateFileIds.
			if (!first) {
				metadata << ",";
			}
			metadata << "\"id\":\"" << JsonEscape(reserved_id) << "\"";
		}
		metadata << "}";

		const bool retry_safe =
		    IsRetrySafe(file_id.empty() ? WriteKind::CREATE : WriteKind::OVERWRITE, !reserved_id.empty());
		if (is_folder_create) {
			// Plain files.create, no /upload/ prefix and no media part --
			// there is nothing to upload. A reserved id works for folders
			// exactly as for files (verified live 2026-11-13: the repeat
			// answers 409 fileIdInUse).
			std::string path = "/drive/v3/files?fields=" + UrlEncode(FileFieldsMask()) + "&" + AllDrivesParams();
			auto resp = ExecuteWithRetry(HttpMethod::POST, path, {}, metadata.str(),
			                             "application/json; charset=UTF-8", &DriveCallStats::files_create, {200},
			                             retry_safe);
			return FinishCreate(std::move(resp), reserved_id, name, /*is_folder=*/true);
		}

		std::string boundary = BuildMultipartBoundary();
		std::string body = BuildMultipartBody(boundary, metadata.str(), content_type, data);
		std::string content_type_header = "multipart/related; boundary=" + boundary;

		std::ostringstream path;
		if (file_id.empty()) {
			path << "/upload/drive/v3/files?uploadType=multipart&fields=" << UrlEncode(FileFieldsMask()) << "&"
			     << AllDrivesParams();
			// With a reserved id the create IS retryable: a duplicate attempt
			// cannot make a second file, it can only collide with the first.
			auto resp = ExecuteWithRetry(HttpMethod::POST, path.str(), {}, body, content_type_header,
			                             &DriveCallStats::files_create, {200}, retry_safe);
			return FinishCreate(std::move(resp), reserved_id, name, /*is_folder=*/false);
		}
		// OVERWRITE: the same bytes on the same id. A repeat after a lost
		// answer only adds a revision, so it is retried like a GET.
		path << "/upload/drive/v3/files/" << UrlEncode(file_id) << "?uploadType=multipart&fields="
		     << UrlEncode(FileFieldsMask()) << "&" << AllDrivesParams();
		return ExecuteWithRetry(HttpMethod::PATCH, path.str(), {}, body, content_type_header,
		                        &DriveCallStats::files_update, {200}, retry_safe);
	}

	//! A create's final reply, after ExecuteWithRetry's own retries, made
	//! definite where the reserved id allows (InterpretCreateReply).
	DriveResponse FinishCreate(DriveResponse resp, const std::string &reserved_id, const std::string &name,
	                           bool is_folder) {
		const bool transport_ok = resp.ok || resp.http_status != 0;
		switch (InterpretCreateReply(transport_ok, resp.http_status, resp.error.reason, !reserved_id.empty(),
		                             resp.had_ambiguous_attempt)) {
		case CreateOutcome::DONE:
		case CreateOutcome::FAIL_CLEAN:
		case CreateOutcome::FAIL_UNKNOWN:
			return resp;
		case CreateOutcome::ID_IN_USE:
			resp.error.kind = GDriveErrorKind::UNKNOWN;
			resp.error.message = ReservedIdInUseMessage(reserved_id);
			return resp;
		case CreateOutcome::ADOPT_RESERVED:
		case CreateOutcome::CHECK_RESERVED:
			break;
		}
		return LookUpReserved(std::move(resp), reserved_id, name, is_folder);
	}

	//! No attempt of ours went unanswered, so none can own the id: a foreign
	//! use of a reserved id, which is never adopted.
	static std::string ReservedIdInUseMessage(const std::string &reserved_id) {
		return "Drive reports the id reserved for this create (" + reserved_id +
		       ") is already in use, but no earlier attempt of this create went unanswered, so it is not ours. "
		       "That is a bug or a concurrent writer; nothing was created by this call.";
	}

	//! Is the object under our reserved id the one we meant to create? An
	//! earlier attempt that landed is adopted; a 404 proves nothing was
	//! created; anything else leaves the outcome open -- but the id is
	//! reserved, so re-running cannot duplicate it.
	DriveResponse LookUpReserved(DriveResponse failed, const std::string &reserved_id, const std::string &name,
	                             bool is_folder) {
		auto meta_resp = GetMetadata(reserved_id);
		DriveFileMeta meta;
		if (meta_resp.ok && ParseFileMeta(meta_resp.body, meta)) {
			if (meta.name == name && meta.IsFolder() == is_folder && !meta.trashed) {
				return meta_resp;
			}
			failed.ok = false;
			failed.error.kind = GDriveErrorKind::UNKNOWN;
			failed.error.message = "the id reserved for this create is in use by a different object (id " +
			                       reserved_id + "); nothing was created";
			return failed;
		}
		failed.ok = false;
		if (!meta_resp.ok && meta_resp.error.kind == GDriveErrorKind::NOT_FOUND) {
			// Nothing exists under the reserved id: no attempt landed.
			failed.error.kind = GDriveErrorKind::TRANSIENT;
			failed.error.message =
			    "Drive could not be reached on any attempt (" +
			    (failed.http_status == 0 ? std::string("no response") : "HTTP " + std::to_string(failed.http_status)) +
			    "). Nothing was written: the reserved id is unused. It is safe to re-run.";
			return failed;
		}
		failed.error.kind = GDriveErrorKind::TRANSIENT;
		failed.error.message = "Drive could not be reached on any attempt, so whether the create landed is not "
		                       "known. It is safe to re-run: the create carried a reserved id, so it cannot have "
		                       "made a second object, and a re-run finds and reuses anything it did make.";
		return failed;
	}

	DriveResponse CreateNative(const std::string &parent_id, const std::string &name, const std::string &mime_type,
	                           const std::string &nonce) override {
		const std::string metadata = "{\"name\":\"" + JsonEscape(name) + "\",\"parents\":[\"" + JsonEscape(parent_id) +
		                             "\"],\"mimeType\":\"" + JsonEscape(mime_type) + "\",\"appProperties\":{\"" +
		                             kCreateNonceKey + "\":\"" + JsonEscape(nonce) + "\"}}";
		const std::string path = "/drive/v3/files?fields=" + UrlEncode(FileFieldsMask()) + "&" + AllDrivesParams();
		// Sent ONCE: no reserved id is possible for a Docs Editors type, so a
		// repeat could make a second file (R-4). retry_non_idempotent=false.
		auto resp = ExecuteWithRetry(HttpMethod::POST, path, {}, metadata, "application/json; charset=UTF-8",
		                             &DriveCallStats::files_create, {200}, /*retry_non_idempotent=*/false);
		const bool transport_ok = resp.ok || resp.http_status != 0;
		switch (InterpretNonceCreateReply(transport_ok, resp.http_status)) {
		case NonceCreateOutcome::DONE:
		case NonceCreateOutcome::FAIL_CLEAN:
			return resp;
		case NonceCreateOutcome::LOOK_UP:
			break;
		}
		const std::string cause =
		    resp.http_status == 0 ? std::string("no response") : "HTTP " + std::to_string(resp.http_status);
		auto listed = List(NonceLookupQuery(parent_id, nonce), "", "");
		std::vector<DriveFileMeta> matches;
		std::string next;
		if (!listed.ok || !ParseFileList(listed.body, matches, next)) {
			resp.ok = false;
			resp.error.kind = GDriveErrorKind::UNKNOWN;
			resp.error.message = "creating '" + name + "' got no usable answer (" + cause +
			                     "), and looking it up failed too, so whether it was created is not known. It was "
			                     "NOT retried: check the folder for it before re-running.";
			return resp;
		}
		switch (DecideNonceLookup(matches.size())) {
		case NonceLookupOutcome::ADOPT: {
			// The create landed and only its answer was lost: hand back the
			// object as the create would have.
			picojson::value top;
			picojson::parse(top, listed.body);
			DriveResponse adopted;
			adopted.ok = true;
			adopted.http_status = 200;
			adopted.body = top.get("files").get(0).serialize();
			adopted.had_ambiguous_attempt = true;
			return adopted;
		}
		case NonceLookupOutcome::NOT_CREATED:
			resp.ok = false;
			resp.error.kind = GDriveErrorKind::TRANSIENT;
			resp.error.message = "creating '" + name + "' got no usable answer (" + cause +
			                     "), and Drive lists nothing carrying this create's marker: the Sheet may not have "
			                     "been created; nothing was retried; it is safe to re-run.";
			return resp;
		case NonceLookupOutcome::DUPLICATED:
			break;
		}
		std::string ids;
		for (const auto &m : matches) {
			ids += (ids.empty() ? "" : ", ") + m.id;
		}
		resp.ok = false;
		resp.error.kind = GDriveErrorKind::UNKNOWN;
		resp.error.message = "creating '" + name + "' got no usable answer (" + cause + "), and " +
		                     std::to_string(matches.size()) +
		                     " objects carry this create's marker, though it was sent once (ids: " + ids +
		                     "). That is a bug; nothing was adopted.";
		return resp;
	}

	DriveResponse StartResumableUpload(const std::string &file_id, const std::string &parent_id,
	                                   const std::string &name, const std::string &content_type,
	                                   const std::string &reserved_id) override {
		std::ostringstream metadata;
		metadata << "{";
		bool first = true;
		if (!name.empty()) {
			metadata << "\"name\":\"" << JsonEscape(name) << "\"";
			first = false;
		}
		if (!parent_id.empty() && file_id.empty()) {
			// Parents only on create, as in Upload().
			metadata << (first ? "" : ",") << "\"parents\":[\"" << JsonEscape(parent_id) << "\"]";
			first = false;
		}
		if (!reserved_id.empty() && file_id.empty()) {
			// The final chunk then publishes under this id (verified live
			// 2026-11-13), so an ambiguous final chunk can be looked up.
			metadata << (first ? "" : ",") << "\"id\":\"" << JsonEscape(reserved_id) << "\"";
		}
		metadata << "}";
		const std::vector<std::pair<std::string, std::string>> headers = {
		    {"X-Upload-Content-Type", content_type.empty() ? "application/octet-stream" : content_type}};
		// `fields` rides along in the session URI, so the FINAL chunk's reply
		// carries exactly the metadata ParseFileMeta wants.
		std::ostringstream path;
		if (file_id.empty()) {
			path << "/upload/drive/v3/files?uploadType=resumable&fields=" << UrlEncode(FileFieldsMask()) << "&"
			     << AllDrivesParams();
		} else {
			path << "/upload/drive/v3/files/" << UrlEncode(file_id) << "?uploadType=resumable&fields="
			     << UrlEncode(FileFieldsMask()) << "&" << AllDrivesParams();
		}
		// Initiation creates no file (Drive publishes on the final chunk), so
		// unlike a multipart create it is safe to retry: a lost reply only
		// orphans a session, which expires on its own.
		auto resp = ExecuteWithRetry(file_id.empty() ? HttpMethod::POST : HttpMethod::PATCH, path.str(), headers,
		                             metadata.str(), "application/json; charset=UTF-8",
		                             file_id.empty() ? &DriveCallStats::files_create : &DriveCallStats::files_update,
		                             {200}, /*retry_non_idempotent=*/true);
		std::string ignored;
		if (resp.ok && !DriveSessionPath(resp.location, ignored)) {
			resp.ok = false;
			resp.error.kind = GDriveErrorKind::UNKNOWN;
			resp.error.message = "Drive returned no usable resumable-session URI (expected an https Location on "
			                     "www.googleapis.com)";
		}
		return resp;
	}

	DriveResponse UploadChunk(const std::string &session_uri, const ChunkedUploadBuffer &buf, bool final) override {
		DriveResponse response;
		std::string path;
		if (!DriveSessionPath(session_uri, path)) {
			response.error.kind = GDriveErrorKind::UNKNOWN;
			response.error.message = "refusing to upload to a resumable-session URI that is not https on "
			                         "www.googleapis.com";
			return response;
		}
		const std::string &pending = buf.Pending();
		const std::string total = final ? std::to_string(buf.Total()) : "*";
		// The decisions -- resume point, stall/failure bounds, backoff,
		// ambiguity -- are the pure NextUploadStep (Catch2-tested); this loop
		// only does the I/O it asks for.
		ChunkUploadState state;
		UploadStep step; // first action: SEND from skip 0
		for (;;) {
			RawResult raw;
			if (step.kind == UploadStepKind::SEND && state.skip < pending.size()) {
				raw = SessionRequest(path, buf.ContentRange(final, state.skip), pending.data() + state.skip,
				                     pending.size() - state.skip, static_cast<int64_t>(buf.Offset() + state.skip),
				                     &DriveCallStats::upload_chunks);
			} else {
				// ASK_STATUS, or SEND of a final chunk Drive already holds whole:
				// "bytes */*" (or "*/total") answers 308 + Range, or 200/201 +
				// the file once a final chunk completed.
				raw = SessionRequest(path, "bytes */" + total, nullptr, 0, -1, &DriveCallStats::upload_status_queries);
			}
			UploadReply reply;
			reply.transport_ok = raw.transport_ok;
			reply.status = raw.status;
			reply.range = raw.range;
			GDriveError err;
			if (raw.transport_ok && raw.status != 308 && (raw.status < 200 || raw.status >= 300)) {
				err = ClassifyDriveError(raw.status, raw.body, raw.retry_after);
				reply.retryable = err.kind == GDriveErrorKind::TRANSIENT || err.kind == GDriveErrorKind::RATE_LIMIT;
			}
			step = NextUploadStep(buf, final, state, reply);
			switch (step.kind) {
			case UploadStepKind::DONE:
				response.ok = true;
				response.http_status = raw.status;
				response.body = std::move(raw.body);
				return response;
			case UploadStepKind::ACCEPTED:
				response.ok = true;
				response.http_status = 308;
				return response;
			case UploadStepKind::SEND:
			case UploadStepKind::ASK_STATUS:
				if (step.backoff) {
					stats_.retries += 1;
					RecordGlobalRetry();
					SleepBackoff(std::max(1, std::max(state.failures, state.stalls)),
					             raw.transport_ok ? err.retry_after_seconds : 0);
				}
				continue;
			case UploadStepKind::FAIL:
				break;
			}
			response.ok = false;
			response.http_status = raw.transport_ok ? raw.status : 0;
			response.body = raw.body;
			response.had_ambiguous_attempt = final && state.final_maybe_sent;
			if (step.ambiguous) {
				// The final chunk may have reached Drive and published the file;
				// only its replies were lost. Same honesty as the multipart path.
				response.error.kind = GDriveErrorKind::TRANSIENT;
				response.error.message =
				    "the final chunk of a resumable upload got no usable answer from Drive on any attempt, so "
				    "whether the file was published is not known. It is safe to re-run: an overwrite replaces "
				    "the file by id, and a create carries a reserved id, so neither can make a second file.";
			} else if (raw.transport_ok && raw.status != 308 && (raw.status < 200 || raw.status >= 300)) {
				response.error = err;
			} else {
				response.error.kind = raw.transport_ok ? GDriveErrorKind::UNKNOWN : GDriveErrorKind::TRANSIENT;
				response.error.message = step.error;
			}
			return response;
		}
	}

	void CancelUpload(const std::string &session_uri) override {
		std::string path;
		if (!DriveSessionPath(session_uri, path)) {
			return;
		}
		stats_.upload_aborts += 1;
		RecordGlobalCall(&DriveCallStats::upload_aborts);
		// Its own short-lived connection with SHORT timeouts, not the shared
		// per-thread one: this runs from a destructor while a failed query
		// unwinds, and a cancel that never arrives is harmless (the session
		// never publishes and expires on its own). Drive answers 499.
		const bool tracing = trace::Enabled();
		const uint64_t t_start = tracing ? trace::NowMicros() : 0;
		int status = 0;
		{
			HoldSigpipe hold;
			duckdb_httplib_openssl::SSLClient client(kDriveHost, kDrivePort);
			NoSigpipeSocket(client);
			client.enable_server_certificate_verification(true);
			client.set_connection_timeout(std::chrono::seconds(5));
			client.set_read_timeout(std::chrono::seconds(5));
			client.set_write_timeout(std::chrono::seconds(5));
			auto res = client.Delete(path.c_str());
			status = res ? res->status : 0;
		}
		if (tracing) {
			trace::Span span;
			span.kind = TraceKind(&DriveCallStats::upload_aborts);
			span.start_us = t_start;
			span.end_us = trace::NowMicros();
			span.http_status = status;
			trace::Emit(span);
		}
	}

	DriveResponse Delete(const std::string &file_id, bool permanent) override {
		std::string path = "/drive/v3/files/" + UrlEncode(file_id) + "?" + AllDrivesParams();
		if (permanent) {
			// files.delete: 204 No Content on success, empty body.
			return ExecuteWithRetry(HttpMethod::DELETE_, path, {}, "", "", &DriveCallStats::files_delete, {204});
		}
		// D-6: default is trash, which is a files.update({trashed: true}) under
		// the hood. Still counted as files_delete -- callers of Delete() are
		// asking for a delete-shaped operation regardless of the HTTP verb
		// Drive happens to use for the trash variant.
		std::string body = "{\"trashed\":true}";
		return ExecuteWithRetry(HttpMethod::PATCH, path + "&fields=" + UrlEncode(FileFieldsMask()), {}, body,
		                        "application/json", &DriveCallStats::files_delete, {200},
		                        IsRetrySafe(WriteKind::TRASH, false));
	}

	DriveResponse Move(const std::string &file_id, const std::string &new_parent_id, const std::string &new_name,
	                   const std::string &old_parent_id) override {
		std::ostringstream path;
		path << "/drive/v3/files/" << UrlEncode(file_id) << "?fields=" << UrlEncode(FileFieldsMask()) << "&"
		     << AllDrivesParams();
		if (!new_parent_id.empty()) {
			path << "&addParents=" << UrlEncode(new_parent_id);
		}
		if (!old_parent_id.empty()) {
			path << "&removeParents=" << UrlEncode(old_parent_id);
		}
		std::string body = "{}";
		if (!new_name.empty()) {
			body = "{\"name\":\"" + JsonEscape(new_name) + "\"}";
		}
		// Absolute state (name, addParents, removeParents): a repeat after
		// a lost answer is a 200 with the same result (verified live
		// 2026-11-13), so it is retried.
		return ExecuteWithRetry(HttpMethod::PATCH, path.str(), {}, body, "application/json",
		                        &DriveCallStats::files_update, {200}, IsRetrySafe(WriteKind::MOVE, false));
	}

	const DriveCallStats &Stats() const override {
		return stats_;
	}

	void ResetStats() override {
		// Resets THIS instance's view only. The process-wide aggregate
		// (gdrive_stats.hpp) is deliberately independent -- see the comment on
		// RecordGlobalCall below for why.
		stats_ = DriveCallStats();
	}

private:
	enum class HttpMethod { GET, POST, PATCH, DELETE_, PUT };

	//! Is retrying this method after an AMBIGUOUS failure safe, absent the
	//! caller saying more?
	//!
	//! RFC 9110 idempotency: GET and DELETE may be repeated with the same
	//! end state. POST may not -- a repeated files.create makes a second
	//! file. PATCH is decided per call, not per verb: every write call site
	//! passes IsRetrySafe(WriteKind, ...) (gdrive_upload_plan.hpp) as
	//! `retry_non_idempotent`, which is where that reasoning lives.
	static bool IsIdempotent(HttpMethod method) {
		return method == HttpMethod::GET || method == HttpMethod::DELETE_;
	}

	struct RawResult {
		bool transport_ok = false;
		int status = 0;
		std::string body;
		std::string retry_after;
		//! Resumable-session headers: the session URI on initiation, and what
		//! the session holds on a 308.
		std::string location;
		std::string range;
		//! True when this attempt was the first request on this thread, and so
		//! paid DNS + TCP + TLS. Only meaningful under tracing; costs one bool.
		bool fresh_conn = false;
	};

	//! Map the stats counter this call increments onto a stable name for the
	//! trace. Derived from the counter rather than passed in at every call
	//! site, so adding a traced call cannot silently mislabel itself -- the
	//! counter is already mandatory.
	static const char *TraceKind(int64_t DriveCallStats::*counter) {
		if (counter == &DriveCallStats::files_get) {
			return "files.get";
		}
		if (counter == &DriveCallStats::files_list) {
			return "files.list";
		}
		if (counter == &DriveCallStats::files_media) {
			return "files.media";
		}
		if (counter == &DriveCallStats::files_export) {
			return "files.export";
		}
		if (counter == &DriveCallStats::files_create) {
			return "files.create";
		}
		if (counter == &DriveCallStats::files_update) {
			return "files.update";
		}
		if (counter == &DriveCallStats::files_delete) {
			return "files.delete";
		}
		if (counter == &DriveCallStats::generate_ids) {
			return "files.generateIds";
		}
		if (counter == &DriveCallStats::upload_chunks) {
			return "upload.chunk";
		}
		if (counter == &DriveCallStats::upload_aborts) {
			return "upload.cancel";
		}
		if (counter == &DriveCallStats::upload_status_queries) {
			return "upload.status";
		}
		if (counter == &DriveCallStats::permissions_list) {
			return "permissions.list";
		}
		if (counter == &DriveCallStats::revisions_list) {
			return "revisions.list";
		}
		if (counter == &DriveCallStats::revisions_media) {
			return "revisions.media";
		}
		if (counter == &DriveCallStats::changes_list) {
			return "changes.list";
		}
		if (counter == &DriveCallStats::drives_list) {
			return "drives.list";
		}
		if (counter == &DriveCallStats::sheets_get) {
			return "sheets.get";
		}
		if (counter == &DriveCallStats::sheets_update) {
			return "sheets.batchUpdate";
		}
		if (counter == &DriveCallStats::sheets_append) {
			return "sheets.values.append";
		}
		return "unknown";
	}

	RawResult DoHttp(HttpMethod method, const std::string &access_token, const std::string &path_and_query,
	                 const std::vector<std::pair<std::string, std::string>> &extra_headers, const std::string &body,
	                 const std::string &content_type, bool with_auth = true, const char *put_body = nullptr,
	                 size_t put_body_len = 0, const std::string &host = kDriveHost) {
		// ---------------------------------------------------------------
		// One TLS connection PER THREAD, reused for every request that
		// thread makes.
		//
		// This used to construct an SSLClient here, per call -- a fresh TCP
		// connection and a full TLS handshake for every single request.
		// Measured on the benchmark query: 35 requests, median 1558 ms each,
		// minimum 1298 ms even for a 128 KB read. Against a marginal
		// transfer rate of roughly 160 MB/s, essentially all of that was
		// connection setup.
		//
		// thread_local rather than a shared pool because httplib's Client
		// owns a socket and is not safe for concurrent use. DuckDB's scan
		// gives each thread its own file handle, so per-thread is both the
		// natural granularity and lock-free. Connections survive across
		// queries, so a second query on a warm thread pays nothing.
		//
		// The bearer token is a PER-REQUEST header, never a property of the
		// connection, so reusing one across secrets leaks nothing -- the
		// same reason ordinary HTTP connection pools are safe.
		// ---------------------------------------------------------------
		//
		// One connection per thread PER HOST: the Drive host, and any other
		// Google API a caller reaches through HostRequest (sheets.googleapis.com).
		// A handful of hosts at most, so a small list beats a map.
		struct HostConnection {
			std::string host;
			std::unique_ptr<duckdb_httplib_openssl::SSLClient, CloseConnection> client;
			bool configured = false;
		};
		static thread_local std::vector<HostConnection> connections;
		// For this request, on a connection that may have broken since the last one. CloseConnection holds it back
		// again when the thread ends and closes them.
		HoldSigpipe hold;
		HostConnection *conn = nullptr;
		for (auto &c : connections) {
			if (c.host == host) {
				conn = &c;
			}
		}
		if (!conn) {
			connections.push_back(
			    HostConnection {host,
			                    std::unique_ptr<duckdb_httplib_openssl::SSLClient, CloseConnection>(
			                        new duckdb_httplib_openssl::SSLClient(host, kDrivePort)),
			                    false});
			conn = &connections.back();
		}
		auto &client = *conn->client;
		bool &configured = conn->configured;
		// Captured before the request: the FIRST call on this thread is the one
		// that pays DNS + TCP + TLS, and a timeline that cannot distinguish it
		// from a warm call misattributes the cost of a cold scan.
		const bool fresh_conn = !configured;
		if (!configured) {
			client.enable_server_certificate_verification(true);
			client.set_connection_timeout(std::chrono::seconds(10));
			client.set_read_timeout(std::chrono::seconds(60));
			client.set_write_timeout(std::chrono::seconds(60));
			client.set_keep_alive(true);
			NoSigpipeSocket(client);
			configured = true;
		}

		duckdb_httplib_openssl::Headers headers;
		// REQ-NF-03: the bearer token lives ONLY in this header, built fresh
		// per attempt, never copied into a string that could end up in a log
		// or an error. Nothing in this file logs request headers.
		// A resumable session URI is its own credential: chunk PUTs carry no
		// token (with_auth false), so once the session is open a long
		// streaming upload cannot fail on token expiry.
		if (with_auth) {
			headers.emplace("Authorization", "Bearer " + access_token);
		}
		// Drive rejects a user credential that names no quota project outright
		// ("the drive.googleapis.com API requires a quota project"), so this is
		// a correctness header, not a billing one. Empty for service accounts,
		// which must NOT send it.
		if (with_auth && !quota_project_id_.empty()) {
			headers.emplace("x-goog-user-project", quota_project_id_);
		}
		for (const auto &kv : extra_headers) {
			headers.emplace(kv.first, kv.second);
		}

		duckdb_httplib_openssl::Result res;
		switch (method) {
		case HttpMethod::GET:
			res = client.Get(path_and_query.c_str(), headers);
			break;
		case HttpMethod::POST:
			res = client.Post(path_and_query.c_str(), headers, body, content_type);
			break;
		case HttpMethod::PATCH:
			res = client.Patch(path_and_query.c_str(), headers, body, content_type);
			break;
		case HttpMethod::DELETE_:
			res = client.Delete(path_and_query.c_str(), headers);
			break;
		case HttpMethod::PUT: {
			// An upload chunk is streamed from the caller's buffer by a content
			// provider. The (pointer, length) overload looks copy-free but is
			// not: httplib assigns it into req.body, a second full chunk (16 MiB
			// by default) that upload_buffer_peak_bytes never saw. An empty body
			// (a resumable status query) has nothing to copy and keeps that call.
			const char *data = put_body ? put_body : body.data();
			const size_t len = put_body ? put_body_len : body.size();
			if (len == 0) {
				res = client.Put(path_and_query.c_str(), headers, data, len, content_type);
			} else {
				res = client.Put(
				    path_and_query.c_str(), headers, len,
				    [data](size_t offset, size_t length, duckdb_httplib_openssl::DataSink &sink) {
					    return sink.write(data + offset, length);
				    },
				    content_type);
			}
			break;
		}
		}

		RawResult out;
		out.fresh_conn = fresh_conn;
		if (!res) {
			out.transport_ok = false;
			return out;
		}
		out.transport_ok = true;
		out.status = res->status;
		out.body = std::move(res->body);
		auto it = res->headers.find("Retry-After");
		if (it != res->headers.end()) {
			out.retry_after = it->second;
		}
		it = res->headers.find("Location");
		if (it != res->headers.end()) {
			out.location = it->second;
		}
		it = res->headers.find("Range");
		if (it != res->headers.end()) {
			out.range = it->second;
		}
		return out;
	}

	//! One PUT to a resumable session URI (path already validated by
	//! DriveSessionPath), counted as `counter` (upload_chunks for data, or
	//! upload_status_queries for an empty status query) and traced with the
	//! byte range it carried. No bearer: the session URI is the credential.
	RawResult SessionRequest(const std::string &path, const std::string &content_range, const char *data,
	                         size_t len, int64_t range_off, int64_t DriveCallStats::*counter) {
		stats_.*counter += 1;
		RecordGlobalCall(counter);
		const bool tracing = trace::Enabled();
		const uint64_t t_start = tracing ? trace::NowMicros() : 0;
		static const std::string kEmpty;
		RawResult raw = DoHttp(HttpMethod::PUT, /*access_token=*/"", path, {{"Content-Range", content_range}}, kEmpty,
		                       "application/octet-stream", /*with_auth=*/false, data ? data : "", len);
		if (tracing) {
			trace::Span span;
			span.kind = TraceKind(counter);
			span.start_us = t_start;
			span.end_us = trace::NowMicros();
			span.attempt = 1;
			span.http_status = raw.transport_ok ? raw.status : 0;
			span.bytes = raw.body.size();
			span.fresh_conn = raw.fresh_conn;
			span.range_off = len > 0 ? range_off : -1;
			span.range_len = len > 0 ? static_cast<int64_t>(len) : -1;
			trace::Emit(span);
		}
		return raw;
	}

	DriveResponse ExecuteWithRetry(HttpMethod method, const std::string &path_and_query,
	                               const std::vector<std::pair<std::string, std::string>> &extra_headers,
	                               const std::string &body, const std::string &content_type,
	                               int64_t DriveCallStats::*counter, const std::vector<int> &success_statuses,
	                               bool retry_non_idempotent = false, int64_t trace_range_off = -1,
	                               int64_t trace_range_len = -1, const std::string &host = kDriveHost) {
		int attempt = 0;
		// Asked of the SOURCE, per logical call: a handle opened an hour ago
		// gets a token that is valid now, not the one it was opened with.
		std::string access_token = tokens_->Token();
		bool refreshed = false;
		bool had_ambiguous_attempt = false;
		for (;;) {
			++attempt;
			stats_.*counter += 1;
			RecordGlobalCall(counter);

			// Everything trace-related is inside this guard, including the
			// clock reads -- a normal query never calls steady_clock here.
			const bool tracing = trace::Enabled();
			const uint64_t t_start = tracing ? trace::NowMicros() : 0;

			RawResult raw = DoHttp(method, access_token, path_and_query, extra_headers, body, content_type,
			                       /*with_auth=*/true, nullptr, 0, host);

			if (tracing) {
				trace::Span span;
				span.kind = TraceKind(counter);
				span.start_us = t_start;
				span.end_us = trace::NowMicros();
				span.attempt = attempt;
				span.http_status = raw.transport_ok ? raw.status : 0;
				span.bytes = raw.body.size();
				span.fresh_conn = raw.fresh_conn;
				span.range_off = trace_range_off;
				span.range_len = trace_range_len;
				trace::Emit(span);
			}

			if (!raw.transport_ok) {
				// A transport-level failure (DNS, connect, TLS, timeout) never
				// reaches ClassifyDriveError (there is no HTTP status or body
				// to classify) -- treat it as TRANSIENT so it gets the same
				// bounded retry treatment as a 5xx.
				//
				// ...but ONLY for idempotent methods. A transport failure is
				// ambiguous by definition: the request may have been fully
				// processed and only the RESPONSE lost. Retrying a
				// `POST files.create` in that state produces a SECOND file
				// with the same name in the same parent.
				//
				// That is worse here than in most filesystems, because
				// duplicate names in one folder are a hard error by design
				// (R-4). A retry can therefore poison a path permanently, and
				// the user sees "ambiguous" on a path they wrote exactly once
				// -- with no way to tell which copy is theirs.
				//
				// So a write is retried only when its caller says repeating it
				// is safe (`retry_non_idempotent`, from IsRetrySafe): a create
				// carrying a reserved id, an overwrite by id, a move, a trash.
				// Every write this extension sends is one of those now; an
				// unreserved POST would still get the honest "may or may not"
				// below.
				if ((retry_non_idempotent || IsIdempotent(method)) && attempt < kMaxAttempts) {
					stats_.retries += 1;
					RecordGlobalRetry();
					had_ambiguous_attempt = true;
					SleepBackoff(attempt, 0);
					continue;
				}
				DriveResponse response;
				response.had_ambiguous_attempt = had_ambiguous_attempt;
				response.ok = false;
				response.http_status = 0;
				response.error.kind = GDriveErrorKind::TRANSIENT;
				if (retry_non_idempotent) {
					// A write its caller declared safe to repeat (IsRetrySafe).
					response.error.message =
					    "network transport failure: Drive could not be reached on any of " +
					    std::to_string(kMaxAttempts) +
					    " attempts. This write is safe to repeat, which is why it was retried, so it is safe "
					    "to re-run.";
				} else if (IsIdempotent(method)) {
					response.error.message = "network transport failure (no response from Drive)";
				} else {
					// Say plainly that the outcome is unknown. "Failed" would
					// imply nothing happened, and the user could safely retry
					// -- but Drive may have committed the change and only the
					// response was lost, in which case a manual retry creates
					// the duplicate we just declined to create automatically.
					response.error.message =
					    "network transport failure with no response from Drive; the change may or may "
					    "not have been applied. It was NOT retried automatically, because repeating a "
					    "write whose outcome is unknown can create a second file with the same name "
					    "(a path with duplicate names cannot be addressed). Check the destination "
					    "before retrying.";
				}
				return response;
			}

			bool success = std::find(success_statuses.begin(), success_statuses.end(), raw.status) !=
			               success_statuses.end();
			if (success) {
				DriveResponse response;
				response.ok = true;
				response.http_status = raw.status;
				response.body = std::move(raw.body);
				response.location = std::move(raw.location);
				response.had_ambiguous_attempt = had_ambiguous_attempt;
				return response;
			}

			GDriveError err = ClassifyDriveError(raw.status, raw.body, raw.retry_after);
			// A 401: the token expired early or was revoked. Ask the source for
			// a fresh one ONCE and re-send. Safe for every method, POST
			// included: a 401 is decided before Drive applies anything, so
			// unlike a 5xx it is not ambiguous. A second 401 falls through and
			// surfaces as an authentication error -- no loop. Under the
			// source's mint lock, N threads rejected at once mint ONE token.
			if (err.kind == GDriveErrorKind::UNAUTHENTICATED && !refreshed) {
				RecordGlobalAuthRefresh();
				std::string replacement = tokens_->Refresh(access_token);
				const bool resend = ShouldResendAfter401(refreshed, access_token, replacement);
				refreshed = true;
				if (resend) {
					access_token = std::move(replacement);
					// The re-send is not a failed attempt: it does not use up a
					// transient-retry slot, and kMaxAttempts stays the bound on
					// retries. A call therefore makes at most kMaxAttempts + 1
					// HTTP requests, the +1 being this one re-send (each still
					// counted in its kind counter).
					attempt--;
					continue;
				}
			}
			bool retryable = (err.kind == GDriveErrorKind::TRANSIENT || err.kind == GDriveErrorKind::RATE_LIMIT);
			// The SAME idempotency gate as the transport branch above, which it
			// was missing. A 5xx is exactly as ambiguous as a dropped
			// connection: Drive may have committed the change and failed only
			// while telling us. Retrying a POST files.create then produces a
			// SECOND file -- and because duplicate names in one folder are a
			// hard error here (R-4), that permanently poisons the path.
			//
			// It mattered most for FOLDER creation, which until 2026-11-13 did
			// not reserve an id and so could not recognise its own retry. Found
			// in review; the asymmetry between the two retry branches was not
			// deliberate.
			if (retryable && attempt < kMaxAttempts && (retry_non_idempotent || IsIdempotent(method))) {
				stats_.retries += 1;
				RecordGlobalRetry();
				// A 5xx may have been applied; a 429 was refused before anything.
				if (err.kind == GDriveErrorKind::TRANSIENT) {
					had_ambiguous_attempt = true;
				}
				SleepBackoff(attempt, err.retry_after_seconds);
				continue;
			}

			DriveResponse response;
			response.had_ambiguous_attempt = had_ambiguous_attempt;
			response.ok = false;
			response.http_status = raw.status;
			response.body = raw.body;
			response.error = err;
			return response;
		}
	}

	//! Never a captured token: see ExecuteWithRetry.
	std::shared_ptr<GDriveTokenSource> tokens_;
	std::string drive_id_;
	//! Sent as x-goog-user-project when non-empty; see the header emission
	//! in DoHttp for why Drive treats this as mandatory for user credentials.
	std::string quota_project_id_;
	DriveCallStats stats_;
};

} // namespace gdrive
} // namespace duckdb

// ---------------------------------------------------------------------------
// Factory + global stats accessors declared in gdrive_stats.hpp.
// ---------------------------------------------------------------------------
namespace duckdb {
namespace gdrive {

std::unique_ptr<GDriveClient> CreateGDriveClient(std::shared_ptr<GDriveTokenSource> tokens,
                                                 const std::string &drive_id, const std::string &quota_project_id) {
	return std::make_unique<GDriveClientImpl>(std::move(tokens), drive_id, quota_project_id);
}

} // namespace gdrive
} // namespace duckdb

#endif // GDRIVE_CLIENT_PURE_ONLY
