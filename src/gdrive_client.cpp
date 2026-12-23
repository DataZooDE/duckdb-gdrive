// S-2.2 / S-2.5 / part of S-4.1 -- the Drive API v3 transport.
//
// See src/include/gdrive_client.hpp for the frozen contract and rationale,
// and CLAUDE.md's decision D-1 (real Drive is the
// only integration target, no fake server, no HTTP replay) for why this file
// has no Catch2 coverage of its networking behaviour.
//
// The first half has no #include of duckdb.hpp or any duckdb/... header, so
// that test/cpp/test_client.cpp can pull this file in (GDRIVE_CLIENT_PURE_ONLY)
// and test its pure pieces -- URL, field-mask and Range building, the parsers
// -- without DuckDB. The second half, GDriveClientImpl, is what Drive's
// requests are made of; datazoo::http sends them (gdrive_wire.hpp) by the
// rules in gdrive_repeat.hpp.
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
	// belongs to -- see GDriveClientImpl::Execute, which increments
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
// compiled out of the pure-logic test build, which does not link DuckDB.
// ---------------------------------------------------------------------------
#ifndef GDRIVE_CLIENT_PURE_ONLY

#include "gdrive_auth.hpp"
#include "gdrive_repeat.hpp"
#include "gdrive_stats.hpp"
#include "gdrive_trace.hpp"
#include "gdrive_wire.hpp"

#include "duckdb/common/exception.hpp"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>

namespace duckdb {
namespace gdrive {

namespace http = datazoo::http;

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
//! An answer to a range may be the whole file, so there is no smaller limit
//! that is right: the longest string DuckDB takes.
constexpr size_t kMaxAnswerBytes = size_t(4) << 30;

//! The pause of a resumable upload before it asks the session again: as long
//! as the policy's own (GooglePolicy), which cannot be used there, because what
//! follows is another request.
std::chrono::milliseconds UploadPause(int failures, int retry_after_seconds) {
	const auto policy = GooglePolicy();
	auto delay = policy.first_delay;
	for (int i = 1; i < failures && delay < policy.longest_delay; i++) {
		delay *= 2;
	}
	delay = std::min(delay, policy.longest_delay);
	static thread_local std::mt19937 rng(std::random_device {}());
	std::uniform_real_distribution<double> jitter(1 - policy.jitter, 1 + policy.jitter);
	delay = std::chrono::milliseconds(static_cast<int64_t>(static_cast<double>(delay.count()) * jitter(rng)));
	const std::chrono::milliseconds asked = std::chrono::seconds(std::max(retry_after_seconds, 0));
	return std::max(delay, std::min(asked, policy.longest_retry_after));
}

//! The bearer token for one host, asked for when a request needs it: a handle
//! opened an hour ago gets a token that is valid now, not the one it was opened
//! with. Without `tokens` it sends none (a session URI is its own credential)
//! but still shares the login's connections.
class DriveLogin : public http::Authenticator {
public:
	DriveLogin(http::Origin origin_p, const std::string &identity_p, GDriveTokenSource *tokens_p)
	    : origin(std::move(origin_p)), identity(identity_p), tokens(tokens_p) {
	}
	const http::Origin &For() const override {
		return origin;
	}
	std::string Authorization(const std::string &rejected, const http::Canceller &canceller) override {
		if (!tokens) {
			return std::string();
		}
		if (rejected.empty()) {
			return kBearer + tokens->Token(std::string(), canceller);
		}
		RecordGlobalAuthRefresh();
		return kBearer + tokens->Token(rejected.substr(std::strlen(kBearer)), canceller);
	}
	std::string Identity() const override {
		return identity;
	}

private:
	static constexpr const char *kBearer = "Bearer ";
	http::Origin origin;
	const std::string &identity;
	GDriveTokenSource *tokens;
};

//! A request body in pieces that stay where they are.
class BodyPieces {
public:
	void Add(const char *data, size_t size) {
		pieces.push_back({data, size});
		total += size;
	}
	void Add(const std::string &text) {
		Add(text.data(), text.size());
	}
	void Into(http::Request &request) const {
		request.body_source_bytes = total;
		auto parts = pieces;
		request.body_source = [parts](uint64_t offset, char *out, size_t size) {
			size_t done = 0;
			for (auto &part : parts) {
				if (offset >= part.second) {
					offset -= part.second;
					continue;
				}
				const auto n = std::min<uint64_t>(size - done, part.second - offset);
				std::memcpy(out + done, part.first + offset, n);
				done += n;
				offset = 0;
				if (done == size) {
					break;
				}
			}
			return done;
		};
	}

private:
	std::vector<std::pair<const char *, size_t>> pieces;
	uint64_t total = 0;
};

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

//! What surrounds the data in Google's "multipart" upload: one request with a
//! JSON metadata part and a media part, for files of up to one chunk. Larger
//! ones go through a resumable session.
void MultipartEnvelope(const std::string &boundary, const std::string &metadata_json, const std::string &content_type,
                       std::string &before, std::string &after) {
	before = "--" + boundary + "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n" + metadata_json + "\r\n--" +
	         boundary + "\r\nContent-Type: " + (content_type.empty() ? "application/octet-stream" : content_type) +
	         "\r\n\r\n";
	after = "\r\n--" + boundary + "--\r\n";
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
	explicit GDriveClientImpl(const GDriveAuthContext &auth)
	    : tokens_(auth.tokens), identity_(auth.tokens->Identity()), query_(auth.query), drive_id_(auth.drive_id),
	      quota_project_id_(auth.quota_project_id) {
	}

	DriveResponse GetMetadata(const std::string &file_id) override {
		std::string path = "/drive/v3/files/" + UrlEncode(file_id) + "?fields=" + UrlEncode(FileFieldsMask()) + "&" +
		                    AllDrivesParams();
		return Get(path, &DriveCallStats::files_get);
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

			last = Get(qs.str(), &DriveCallStats::files_list);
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
		return Get(path_and_query, counter);
	}

	DriveResponse HostRequest(const std::string &host, const std::string &method, const std::string &path_and_query,
	                          const std::string &body, int64_t DriveCallStats::*counter,
	                          bool retry_ambiguous) override {
		Call call(method, path_and_query, counter, host);
		call.ok = {200, 201, 202, 204};
		if (!body.empty()) {
			call.Body(body, "application/json");
		}
		if (retry_ambiguous) {
			call.request.repeat = http::Repeat::IDEMPOTENT;
		}
		return Execute(std::move(call));
	}

	DriveResponse Download(const std::string &file_id, int64_t start, int64_t end) override {
		// GDRIVE_TRACE_RANGES predates the span tracer and is kept working:
		// it is quoted in docs/benchmark.md and in shell one-liners. For a
		// timeline use GDRIVE_TRACE_FILE, which covers every call kind rather
		// than media only, and records overlap rather than just duration.
		const bool trace = getenv("GDRIVE_TRACE_RANGES") != nullptr;
		auto t0 = std::chrono::steady_clock::now();
		auto out = GetRange("/drive/v3/files/" + UrlEncode(file_id) + "?alt=media&" + AllDrivesParams(), start, end,
		                    &DriveCallStats::files_media);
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
		return GetRange("/drive/v3/files/" + UrlEncode(file_id) + "/revisions/" + UrlEncode(revision_id) +
		                    "?alt=media&" + AllDrivesParams(),
		                start, end, &DriveCallStats::revisions_media);
	}

	DriveResponse Export(const std::string &file_id, const std::string &mime_type) override {
		// files.export does not support Range (HLD section 6) -- no Range
		// header is ever sent here, by design, not by omission.
		std::string path = "/drive/v3/files/" + UrlEncode(file_id) + "/export?mimeType=" + UrlEncode(mime_type) +
		                    "&" + AllDrivesParams();
		return Get(path, &DriveCallStats::files_export);
	}

	DriveResponse GenerateFileIds(int count) override {
		std::string path = "/drive/v3/files/generateIds?count=" + std::to_string(count) + "&space=drive&" +
		                   AllDrivesParams();
		return Get(path, &DriveCallStats::generate_ids);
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

		const auto repeat =
		    RepeatOf(IsRetrySafe(file_id.empty() ? WriteKind::CREATE : WriteKind::OVERWRITE, !reserved_id.empty()));
		if (is_folder_create) {
			// Plain files.create, no /upload/ prefix and no media part --
			// there is nothing to upload. A reserved id works for folders
			// exactly as for files (verified live 2026-11-13: the repeat
			// answers 409 fileIdInUse).
			std::string path = "/drive/v3/files?fields=" + UrlEncode(FileFieldsMask()) + "&" + AllDrivesParams();
			Call call("POST", path, &DriveCallStats::files_create);
			call.Body(metadata.str(), "application/json; charset=UTF-8");
			call.request.repeat = repeat;
			return FinishCreate(Execute(std::move(call)), reserved_id, name, /*is_folder=*/true);
		}

		const std::string boundary = BuildMultipartBoundary();
		std::string before, after;
		MultipartEnvelope(boundary, metadata.str(), content_type, before, after);
		// Three pieces, so that the data is not copied: it may be a whole chunk.
		BodyPieces body;
		body.Add(before);
		body.Add(data);
		body.Add(after);

		// With a reserved id the create IS retryable: a duplicate attempt cannot
		// make a second file, it can only collide with the first. OVERWRITE: the
		// same bytes on the same id. A repeat after a lost answer only adds a
		// revision, so it is retried like a GET.
		const std::string query =
		    "?uploadType=multipart&fields=" + UrlEncode(FileFieldsMask()) + "&" + AllDrivesParams();
		Call call(file_id.empty() ? "POST" : "PATCH",
		          "/upload/drive/v3/files" + (file_id.empty() ? std::string() : "/" + UrlEncode(file_id)) + query,
		          file_id.empty() ? &DriveCallStats::files_create : &DriveCallStats::files_update);
		body.Into(call.request);
		call.request.content_type = "multipart/related; boundary=" + boundary;
		call.request.repeat = repeat;
		auto resp = Execute(std::move(call));
		return file_id.empty() ? FinishCreate(std::move(resp), reserved_id, name, /*is_folder=*/false) : resp;
	}

	//! A create's final reply, after Execute's own retries, made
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
		if (!transport_ok && !resp.may_have_landed) {
			return resp; // never left this computer, so there is nothing to look up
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
		// repeat could make a second file (R-4). Only what Drive cannot have
		// acted on (a rate limit, no connection) goes out again.
		Call call("POST", path, &DriveCallStats::files_create);
		call.Body(metadata, "application/json; charset=UTF-8");
		auto resp = Execute(std::move(call));
		const bool transport_ok = resp.ok || resp.http_status != 0;
		if (!transport_ok && !resp.may_have_landed) {
			return resp;
		}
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
		Call call(file_id.empty() ? "POST" : "PATCH", path.str(),
		          file_id.empty() ? &DriveCallStats::files_create : &DriveCallStats::files_update);
		call.Body(metadata.str(), "application/json; charset=UTF-8");
		call.request.headers.emplace_back("X-Upload-Content-Type",
		                                  content_type.empty() ? "application/octet-stream" : content_type);
		call.request.repeat = http::Repeat::IDEMPOTENT;
		auto resp = Execute(std::move(call));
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
			// What is on its way is waited for; between two requests the query may end.
			query_.Check();
			http::Attempt raw;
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
			reply.transport_ok = raw.Answered();
			if (reply.transport_ok) { // an answer that broke off says nothing, whatever status it began with
				reply.status = raw.response.status;
				reply.range = raw.response.Header("range");
			}
			const bool refused = reply.transport_ok && reply.status != 308 && (reply.status < 200 || reply.status >= 300);
			GDriveError err;
			if (refused) {
				err = ClassifyDriveError(reply.status, raw.response.body, raw.response.Header("retry-after"));
				reply.retryable = err.kind == GDriveErrorKind::TRANSIENT || err.kind == GDriveErrorKind::RATE_LIMIT;
			}
			step = NextUploadStep(buf, final, state, reply);
			switch (step.kind) {
			case UploadStepKind::DONE:
				response.ok = true;
				response.http_status = reply.status;
				response.body = std::move(raw.response.body);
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
					query_.Wait(UploadPause(std::max(state.failures, state.stalls), err.retry_after_seconds));
				}
				continue;
			case UploadStepKind::FAIL:
				break;
			}
			response.ok = false;
			response.http_status = reply.status;
			response.body = std::move(raw.response.body);
			response.had_ambiguous_attempt = final && state.final_maybe_sent;
			if (step.ambiguous) {
				// The final chunk may have reached Drive and published the file;
				// only its replies were lost. Same honesty as the multipart path.
				response.error.kind = GDriveErrorKind::TRANSIENT;
				response.error.message =
				    "the final chunk of a resumable upload got no usable answer from Drive on any attempt, so "
				    "whether the file was published is not known. It is safe to re-run: an overwrite replaces "
				    "the file by id, and a create carries a reserved id, so neither can make a second file.";
			} else if (refused) {
				response.error = err;
			} else {
				response.error.kind = reply.transport_ok ? GDriveErrorKind::UNKNOWN : GDriveErrorKind::TRANSIENT;
				response.error.message = step.error + (raw.error.empty() ? "" : " (" + raw.error + ")");
			}
			return response;
		}
	}

	void CancelUpload(const std::string &session_uri) override {
		std::string path;
		if (!DriveSessionPath(session_uri, path)) {
			return;
		}
		// This runs from a destructor while a failed query unwinds, so the query
		// does not stop it and it does not take long. A cancel that never arrives
		// is harmless: the session never publishes and expires on its own. Drive
		// answers 499.
		Call call("DELETE", path, &DriveCallStats::upload_aborts);
		call.with_token = false;
		call.at_once = true; // a pause that Google asked for would outlast the 5 seconds
		call.max_retries = 0;
		call.request.repeat = http::Repeat::SAFE; // not waited for longer than that
		AttemptLog log;
		Send(call, query_.ForCleanup(std::chrono::seconds(5)), log);
	}

	DriveResponse Delete(const std::string &file_id, bool permanent) override {
		std::string path = "/drive/v3/files/" + UrlEncode(file_id) + "?" + AllDrivesParams();
		if (permanent) {
			// files.delete: 204 No Content on success, empty body.
			Call call("DELETE", path, &DriveCallStats::files_delete);
			call.ok = {204};
			call.request.repeat = http::Repeat::IDEMPOTENT;
			return Execute(std::move(call));
		}
		// D-6: default is trash, which is a files.update({trashed: true}) under
		// the hood. Still counted as files_delete -- callers of Delete() are
		// asking for a delete-shaped operation regardless of the HTTP verb
		// Drive happens to use for the trash variant.
		Call call("PATCH", path + "&fields=" + UrlEncode(FileFieldsMask()), &DriveCallStats::files_delete);
		call.Body("{\"trashed\":true}", "application/json");
		call.request.repeat = RepeatOf(IsRetrySafe(WriteKind::TRASH, false));
		return Execute(std::move(call));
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
		Call call("PATCH", path.str(), &DriveCallStats::files_update);
		call.Body(std::move(body), "application/json");
		call.request.repeat = RepeatOf(IsRetrySafe(WriteKind::MOVE, false));
		return Execute(std::move(call));
	}

	void FinishWhatBegins() override {
		query_.Check();
		query_ = query_.ToTheEnd();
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
	//! One request and what this extension says about it.
	struct Call {
		Call(const std::string &method, const std::string &path_and_query, int64_t DriveCallStats::*counter_p,
		     const std::string &host = kDriveHost)
		    : counter(counter_p) {
			http::Url url;
			url.origin.scheme = "https";
			url.origin.host = host;
			url.origin.port = 443;
			url.target = path_and_query;
			// A GET may be repeated. A write only if Google cannot have acted on
			// it, unless the caller says more: a dropped connection or a 5xx after
			// a files.create may mean that the file exists and only the answer was
			// lost. A second one would have the same name in the same folder,
			// which this extension treats as an error (R-4), so the path would be
			// unusable from then on.
			request = http::Request::Make(method, url);
		}
		void Body(std::string body, const std::string &content_type) {
			request.body = std::move(body);
			request.content_type = content_type;
		}

		http::Request request;
		int64_t DriveCallStats::*counter;
		std::vector<int> ok = {200};
		bool with_token = true;
		bool at_once = false; //!< also while Google wants the login to wait
		int max_retries = GooglePolicy().max_retries;
		int64_t range_off = -1; //!< for the trace
		int64_t range_len = -1;
	};

	static http::Repeat RepeatOf(bool retry_safe) {
		return retry_safe ? http::Repeat::IDEMPOTENT : http::Repeat::NOT_PROCESSED_ONLY;
	}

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

	DriveResponse Get(const std::string &path_and_query, int64_t DriveCallStats::*counter) {
		return Execute(Call("GET", path_and_query, counter));
	}

	DriveResponse GetRange(const std::string &path_and_query, int64_t start, int64_t end,
	                       int64_t DriveCallStats::*counter) {
		Call call("GET", path_and_query, counter);
		call.request.headers.emplace_back("Range", BuildRangeHeader(start, end));
		// 200: the server chose to send the whole file (requirement 4).
		call.ok = {200, 206};
		call.range_off = start;
		call.range_len = end - start + 1;
		return Execute(std::move(call));
	}

	//! Sends it until it is answered or given up, counting and tracing each
	//! attempt. Throws what the token source throws, and DuckDB's error if the
	//! query is stopped.
	http::Outcome Send(Call &call, const GDriveQuery &query, AttemptLog &log) {
		auto &request = call.request;
		request.max_body_bytes = kMaxAnswerBytes;
		request.headers.emplace_back("Accept-Encoding", "identity");
		// Drive rejects a user credential that names no quota project outright
		// ("the drive.googleapis.com API requires a quota project"), so this is
		// a correctness header, not a billing one. Empty for service accounts,
		// which must NOT send it.
		if (call.with_token && !quota_project_id_.empty()) {
			request.headers.emplace_back("x-goog-user-project", quota_project_id_);
		}
		auto policy = GooglePolicy();
		policy.max_retries = call.max_retries;
		int attempts = 0;
		policy.observe = [&](const http::Request &sent, const http::Attempt &attempt) {
			attempts++;
			stats_.*call.counter += 1;
			RecordGlobalCall(call.counter);
			if (log.Add(attempt)) {
				stats_.retries += 1;
				RecordGlobalRetry();
			}
			query.Log(sent, attempt);
			// Everything trace-related is inside this guard, including the
			// clock reads: a normal query does not pay for it.
			if (trace::Enabled()) {
				trace::Span span;
				span.kind = TraceKind(call.counter);
				span.end_us = trace::NowMicros();
				const auto took = static_cast<uint64_t>(attempt.took.count()) * 1000;
				span.start_us = span.end_us > took ? span.end_us - took : 0;
				span.attempt = attempts;
				span.http_status = attempt.response.status;
				span.bytes = attempt.response.body.size();
				span.fresh_conn = attempt.opened;
				span.range_off = call.range_off;
				span.range_len = call.range_len;
				trace::Emit(span);
			}
		};
		DriveLogin login(request.origin, identity_, call.with_token ? tokens_.get() : nullptr);
		http::SharedGovernor own_pace;
		own_pace.governor.AddScan(1);
		const auto shared = GDriveWire::Get().PartsFor(request.origin, identity_);
		const http::ExchangeParts parts {shared.transport, shared.pool, call.at_once ? own_pace : shared.governor,
		                                 shared.clock};
		try {
			auto outcome =
			    http::Exchange(parts, std::move(request), query.Canceller(), std::move(policy), &login).Run();
			if (outcome.attempt.failure == http::Failure::CANCELLED) {
				query.Check();
				throw InterruptException();
			}
			return outcome;
		} catch (const std::invalid_argument &e) {
			// A line break in a header or an address, never sent. The text
			// repeats nothing of it.
			throw InvalidInputException("gdrive: the request cannot be sent: %s", e.what());
		}
	}

	DriveResponse Execute(Call call) {
		const auto repeat = call.request.repeat;
		AttemptLog log;
		auto outcome = Send(call, query_, log);
		auto &answer = outcome.attempt.response;

		DriveResponse response;
		response.had_ambiguous_attempt = log.EarlierMayHaveLanded();
		response.may_have_landed = log.MayHaveLanded();
		response.http_status = answer.status;
		if (!outcome.attempt.Answered()) {
			// Nothing to classify: no status, no body.
			response.http_status = 0;
			response.error.kind = GDriveErrorKind::TRANSIENT;
			const std::string why = " (" + outcome.attempt.error + ")";
			if (repeat == http::Repeat::SAFE) {
				response.error.message = "network transport failure (no response from Drive)" + why;
			} else if (!response.may_have_landed) {
				response.error.message = "network transport failure" + why + ". Nothing was sent, so nothing was changed.";
			} else if (repeat == http::Repeat::IDEMPOTENT) {
				response.error.message =
				    "network transport failure: Drive could not be reached on any of " +
				    std::to_string(outcome.attempts) + " attempts" + why +
				    ". This write is safe to repeat, which is why it was retried, so it is safe to re-run.";
			} else {
				// Say plainly that the outcome is unknown. "Failed" would imply
				// nothing happened, and the user could safely retry -- but Drive
				// may have committed the change and only the response was lost, in
				// which case a manual retry creates the duplicate we just declined
				// to create automatically.
				response.error.message =
				    "network transport failure with no response from Drive" + why +
				    "; the change may or may not have been applied. It was NOT retried automatically, because "
				    "repeating a write whose outcome is unknown can create a second file with the same name "
				    "(a path with duplicate names cannot be addressed). Check the destination before retrying.";
			}
			return response;
		}
		if (std::find(call.ok.begin(), call.ok.end(), answer.status) != call.ok.end()) {
			response.ok = true;
			response.location = answer.Header("location");
		} else {
			response.error = ClassifyDriveError(answer.status, answer.body, answer.Header("retry-after"));
		}
		response.body = std::move(answer.body);
		return response;
	}

	//! One PUT to a resumable session URI (path already validated by
	//! DriveSessionPath), counted as `counter` (upload_chunks for data, or
	//! upload_status_queries for an empty status query) and traced with the
	//! byte range it carried. No bearer: the session URI is the credential, so
	//! once the session is open a long upload cannot fail on token expiry. Never
	//! repeated here: only the session knows what it holds (NextUploadStep).
	http::Attempt SessionRequest(const std::string &path, const std::string &content_range, const char *data,
	                             size_t len, int64_t range_off, int64_t DriveCallStats::*counter) {
		Call call("PUT", path, counter);
		call.with_token = false;
		call.request.repeat = http::Repeat::NEVER;
		call.request.pooled = true;
		call.request.headers.emplace_back("Content-Range", content_range);
		call.request.content_type = "application/octet-stream";
		if (len > 0) {
			// From the caller's buffer: a second copy of the chunk is what
			// upload_buffer_peak_bytes would not see.
			BodyPieces body;
			body.Add(data, len);
			body.Into(call.request);
			call.range_off = range_off;
			call.range_len = static_cast<int64_t>(len);
		}
		AttemptLog log;
		return Send(call, query_, log).attempt;
	}

	std::shared_ptr<GDriveTokenSource> tokens_;
	std::string identity_; //!< of the login, for its connections and its pace
	GDriveQuery query_;
	std::string drive_id_;
	//! Sent as x-goog-user-project when non-empty; see Send() for why Drive treats this as mandatory for user credentials.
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

std::unique_ptr<GDriveClient> CreateGDriveClient(const GDriveAuthContext &auth) {
	return std::make_unique<GDriveClientImpl>(auth);
}

} // namespace gdrive
} // namespace duckdb

#endif // GDRIVE_CLIENT_PURE_ONLY
