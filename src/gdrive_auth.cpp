// S-1.4 / S-1.7 / S-1.8 -- the Wave 1 <-> Wave 2 seam.
//
// Implements GDriveAuthContext GetAuthContext(...) and HasAnyGDriveSecret(...)
// from the frozen src/include/gdrive_auth.hpp. Resolves a gdrive:// path to a
// registered `gdrive` secret (via DuckDB's scope-matching secret manager),
// then produces a usable bearer token for whichever provider that secret
// uses:
//
//   PROVIDER config           -- uses ACCESS_TOKEN as stored. With
//                                 REFRESH_TOKEN/CLIENT_ID/CLIENT_SECRET beside
//                                 it, a 401 is answered by the refresh grant;
//                                 without them the 401 stands. With no
//                                 ACCESS_TOKEN, mints from the refresh token.
//   PROVIDER service_account  -- reads KEY_FILE, mints a token via RFC 7523,
//                                 and caches it in memory keyed by a fingerprint
//                                 of the credential material so repeated
//                                 FileSystem calls do not re-mint on every
//                                 request (REQ-NF-02). See FingerprintKey --
//                                 the key is NOT the secret name.
//
// Every provider produces a GDriveTokenSource, not a token: handles keep the
// source, so one that outlives its token (a long scan, an ATTACH) re-mints
// rather than failing with 401 an hour in. See StoredTokenSource below.
//
// REQ-NF-03: no path in this file ever puts a token, a client secret, or key
// material into an exception message.
#include "gdrive_adc.hpp"
#include "gdrive_auth.hpp"
#include "gdrive_credential_file.hpp"
#include "gdrive_identity.hpp"
#include "duckdb/common/string_util.hpp"
#include "gdrive_oauth_params.hpp"
#include "gdrive_repeat.hpp"
#include "gdrive_service_account.hpp"
#include "gdrive_stats.hpp"
#include "gdrive_token_policy.hpp"

// The logins that our extensions share (D-11).
#include "datazoo/oauth2/grants.hpp"
#include "datazoo/oauth2/loopback.hpp"
#include "datazoo/oauth2/oauth2_browser.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <openssl/evp.h>
#include <picojson/picojson.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <sys/stat.h>
#include <vector>
#include "duckdb_compat.hpp"

namespace duckdb {
namespace gdrive {

namespace http = datazoo::http;
namespace oauth2 = datazoo::oauth2;

namespace {

//! How long a failed mint is remembered (and rethrown) before the token
//! endpoint is tried again for that credential. Without it a revoked credential
//! costs one doomed token request per Drive request, on every handle and
//! thread.
constexpr std::chrono::seconds kMintFailureBackoff {30};
//! For one token request, its repeats included.
constexpr std::chrono::seconds kTokenTimeout {30};

// ---------------------------------------------------------------------------
// Cache key. NOT the secret name.
//
// The tokens are kept in one map for the whole PROCESS (GDriveWire), shared by
// every DuckDB instance in it. Keying it by secret name alone meant:
//
//   * database A creates SECRET gdrive for service account A, caches token A;
//   * database B, same process, creates SECRET gdrive for service account B;
//   * B's next request finds "gdrive" in the cache and uses A's token, while
//     applying B's drive_id.
//
// That is one tenant reading another tenant's Drive with the other tenant's
// credential. The path-resolution cache was designed against exactly this
// (see CacheKey in gdrive_filesystem.hpp) and this cache was missed.
//
// So the key is the name PLUS a fingerprint of everything that determines
// which token comes back. The fingerprint is hashed, so no credential
// material sits in a map key (REQ-NF-03), and it is a SHA-256 so distinct
// inputs cannot collide into a shared token.
std::string FingerprintKey(const std::string &secret_name, const std::string &provider,
                            const std::vector<std::string> &material) {
	std::string joined;
	for (const auto &m : material) {
		joined += m;
		joined.push_back('\x1f'); // unit separator: cannot appear in these values
	}
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int digest_len = 0;
	std::string hex;
	if (EVP_Digest(joined.data(), joined.size(), digest, &digest_len, EVP_sha256(), nullptr) == 1) {
		static const char *kHex = "0123456789abcdef";
		hex.reserve(digest_len * 2);
		for (unsigned int i = 0; i < digest_len; i++) {
			hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
			hex.push_back(kHex[digest[i] & 0xF]);
		}
	} else {
		// Hashing must never fail open onto a name-only key -- that is the
		// cross-tenant bug. A key nothing else can equal simply misses the
		// cache, costing a re-mint.
		hex = "unhashable-" + std::to_string(reinterpret_cast<uintptr_t>(joined.data()));
	}
	return provider + "\x1f" + secret_name + "\x1f" + hex;
}

//! Identity of a key file for cache purposes: path plus size plus mtime.
//!
//! Path alone would keep serving a stale token after a key is ROTATED IN
//! PLACE, which is the normal way keys get rotated. Hashing the file's
//! contents would be exact but reintroduces a read on every call, which is
//! what the cache exists to avoid; a stat is cheap.
std::string KeyFileStamp(const std::string &key_file) {
	struct stat st;
	if (stat(key_file.c_str(), &st) != 0) {
		return key_file; // let the later open() produce the real error
	}
	// Path + size + mtime alone can collide (a credential replaced within the
	// same second at the same size); the inode and ctime change on every
	// replacement. This stamp keys the path and block caches, not just tokens.
	return key_file + ":" + std::to_string(static_cast<long long>(st.st_size)) + ":" +
	       std::to_string(static_cast<long long>(st.st_mtime)) + ":" +
	       std::to_string(static_cast<long long>(st.st_ctime)) + ":" +
	       std::to_string(static_cast<unsigned long long>(st.st_ino));
}

int64_t NowUnix() {
	return static_cast<int64_t>(
	    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

//! Asks an endpoint for a token. Throws oauth2::LoginError with the text for
//! the user, which names the secret and never contains a token, a client secret
//! or key material (REQ-NF-03).
//! The first argument is the login the token is for (GDriveTokenSource::Identity).
using MintFn = std::function<oauth2::TokenAnswer(const std::string &, const http::Canceller &)>;

// ---------------------------------------------------------------------------
// Token sources (GDriveTokenSource, gdrive_auth.hpp).
// ---------------------------------------------------------------------------

//! What the store calls for the next token of a login.
class MintGrant : public oauth2::Grant {
public:
	MintGrant(std::string login_p, MintFn mint_p, std::string pasted_p)
	    : login(std::move(login_p)), mint(std::move(mint_p)), pasted(std::move(pasted_p)) {
	}
	Result Fetch(const std::string &marker, const http::Canceller &canceller) override {
		Result out;
		if (!pasted.empty() && marker.empty()) {
			out.tokens.access_token = pasted; // for as long as Drive takes it
		} else if (!mint) {
			throw oauth2::LoginError(oauth2::LoginProblem::NEEDS_LOGIN, "there is nothing to get an access token with");
		} else {
			IncrementGlobalTokenRequest();
			out.tokens = mint(login, canceller);
		}
		// Kept by the store and handed back next time: a pasted token that has
		// had its turn is not used again.
		out.tokens.refresh_token = "used";
		return out;
	}

private:
	std::string login;
	MintFn mint;
	std::string pasted;
};

//! Every minting provider. The process keeps one token per credential
//! fingerprint, renewed a minute before it ends or after a 401; one request at a
//! time asks for it, and the others wait for that one.
class StoredTokenSource : public GDriveTokenSource {
public:
	//! `pasted`: an ACCESS_TOKEN from the secret, used first and replaced by a
	//! minted one once Drive rejects it.
	StoredTokenSource(std::string key_p, MintFn mint, int64_t max_age_seconds, const std::string &pasted = "")
	    : key(std::move(key_p)), can_mint(static_cast<bool>(mint)), grant(key, std::move(mint), pasted) {
		reuse.failure = kMintFailureBackoff;
		if (max_age_seconds > 0) {
			reuse.age = std::chrono::seconds(max_age_seconds - kTokenRefreshSlackSeconds);
		}
	}

	//! Throws oauth2::LoginError.
	std::string Ask(const std::string &rejected, const http::Canceller &canceller) {
		if (!can_mint && !rejected.empty()) {
			return rejected; // the 401 stands
		}
		return GDriveWire::Get().tokens.AccessToken(key, rejected, canceller, grant, reuse);
	}

	std::string Token(const std::string &rejected, const http::Canceller &canceller) override {
		try {
			return Ask(rejected, canceller);
		} catch (const oauth2::LoginError &e) {
			if (e.problem == oauth2::LoginProblem::CANCELLED) {
				throw InterruptException();
			}
			throw IOException("%s", e.what());
		}
	}

	std::string Identity() const override {
		return key;
	}

private:
	const std::string key;
	const bool can_mint;
	MintGrant grant;
	//! Captured at resolution: a handle has no opener later.
	oauth2::Reuse reuse;
};

//! PROVIDER config with a bare ACCESS_TOKEN: the caller owns its lifetime, and
//! there is nothing to refresh it with. Kept out of the process-wide store.
class StaticTokenSource : public GDriveTokenSource {
public:
	explicit StaticTokenSource(std::string token_p)
	    : token(std::move(token_p)), key(FingerprintKey("", "token", {token})) {
		GDriveWire::Get().redactor.Add(token);
	}
	std::string Token(const std::string &, const http::Canceller &) override {
		return token; // also after a 401, which then stands
	}
	std::string Identity() const override {
		return key;
	}

private:
	const std::string token;
	const std::string key;
};

//! The first token, eagerly: a bad credential fails here, naming the secret,
//! rather than on a later read.
void RequireToken(GDriveTokenSource &tokens, const GDriveQuery &query) {
	try {
		tokens.Token(std::string(), query.Canceller());
	} catch (const InterruptException &) {
		query.Check(); // a query that ran out of time says so
		throw;
	}
}

// ---------------------------------------------------------------------------
// Token requests. datazoo::oauth2 sends them; what is Google's own is here.
// ---------------------------------------------------------------------------

oauth2::TokenAccess AccessTo(const std::string &url, const std::string &login) {
	auto &wire = GDriveWire::Get();
	oauth2::TokenAccess access {wire.PartsFor(http::ParseUrl(url).origin, login), &wire.redactor, kTokenTimeout,
	                            GooglePolicy(), std::string()};
	access.policy.judge = [](const http::Attempt &a) {
		// A 401 is about the credential in the request, so asking again is no use.
		return a.response.status == 401 ? http::Judgement() : JudgeGoogleReply(a.response.status, a.response.body);
	};
	return access;
}

oauth2::Provider GoogleProvider(const std::string &token_url) {
	oauth2::Provider provider;
	provider.name = "Google";
	provider.authorization_url = GOOGLE_AUTH_URL;
	provider.token_url = token_url;
	provider.refresh_tokens_rotate = false;
	provider.default_lifetime = 3600;
	// Besides the registered ones.
	provider.error_codes = {"deleted_client", "disabled_client", "org_internal", "admin_policy_enforced"};
	return provider;
}

//! A failed request as the user reads it. Of an answer only Google's `error`
//! and `error_description` are quoted, never the body (REQ-NF-03).
std::string Describe(const oauth2::LoginError &e, const std::string &endpoint, const std::string &url) {
	if (e.status == 0) {
		return "no response from the " + endpoint + " (" + url + "); check network connectivity. " + e.what();
	}
	if (e.status < 300) {
		if (endpoint == "STS endpoint") {
			return "the STS response contained no access_token";
		}
		// Google answers an assertion whose scope is not a real one ('drive', a
		// typo) with 200 and no access_token -- not with invalid_scope.
		return endpoint + " response did not contain an access_token -- check that DRIVE_SCOPE is a valid OAuth "
		       "scope, e.g. 'https://www.googleapis.com/auth/drive'";
	}
	// BOTH fields when there are both: Google's prose alone is often useless --
	// a malformed refresh token yields the literal description "Bad Request".
	const auto detail = e.error.Text();
	return endpoint + " returned HTTP " + std::to_string(e.status) + (detail.empty() ? "" : ": " + detail);
}

[[noreturn]] void Fail(const std::string &text) {
	throw oauth2::LoginError(oauth2::LoginProblem::REFUSED, text);
}

//! One token request that may be sent again. `prefix`: the secret and what was
//! being done; `hint`: more advice for an answer, or empty.
oauth2::TokenAnswer AskForToken(const std::string &login, const std::string &prefix, const std::string &endpoint,
                                const oauth2::Provider &provider, const oauth2::Client &client,
                                const oauth2::Params &grant, const http::Canceller &canceller,
                                const std::function<std::string(const oauth2::LoginError &)> &hint = nullptr) {
	try {
		return oauth2::RequestToken(AccessTo(provider.token_url, login), provider, client, grant, http::Repeat::SAFE,
		                            canceller);
	} catch (const oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			throw;
		}
		throw oauth2::LoginError(
		    e.problem, prefix + Describe(e, endpoint, provider.token_url) + (hint && e.status >= 300 ? hint(e) : std::string()),
		    e.error, e.status);
	} catch (const std::invalid_argument &e) {
		Fail(prefix + "the address of the " + endpoint + " cannot be used: " + e.what());
	}
}

//! `grant_type=refresh_token`, for every provider holding one: config,
//! authorization_code, and credential_chain with a user's login. Google does
//! not replace the refresh token, so the request may be sent again.
MintFn RefreshGrantMint(const std::string &client_id, const std::string &client_secret, const std::string &refresh_token,
                        const std::string &prefix, const std::string &advice = "") {
	return [=](const std::string &login, const http::Canceller &canceller) {
		oauth2::Client client;
		client.id = client_id;
		client.secret = client_secret;
		return AskForToken(login, prefix, "Google token endpoint", GoogleProvider(GOOGLE_TOKEN_URL), client,
		                   {{"grant_type", "refresh_token"}, {"refresh_token", refresh_token}}, canceller,
		                   [&](const oauth2::LoginError &e) {
			                   // The one every long-lived deployment eventually meets. CLAUDE.md
			                   // calls it expected maintenance rather than a bug, so say what to do.
			                   const std::string revoked =
			                       "\n\nGoogle does not accept this refresh token: it was revoked (access withdrawn, the "
			                       "OAuth client deleted, or ~6 months unused while the project is in \"Testing\" "
			                       "publishing status), or it was never a valid token for this CLIENT_ID. Sign in again -- "
			                       "PROVIDER authorization_code on this machine, or a fresh token for PROVIDER config -- and "
			                       "recreate the secret. A service-account key does not expire this way.";
			                   return (e.error.code == "invalid_grant" ? revoked : std::string()) + advice;
		                   });
	};
}

//! RFC 7523: an assertion signed with the service account's key.
MintFn ServiceAccountMint(const ServiceAccountKey &key, const std::string &scope, const std::string &prefix) {
	return [=](const std::string &login, const http::Canceller &canceller) {
		std::string error;
		const auto assertion = SignedAssertion(key, scope, NowUnix(), error);
		if (assertion.empty()) {
			Fail(prefix + error);
		}
		auto provider = GoogleProvider(key.token_uri.empty() ? std::string(GOOGLE_TOKEN_URL) : key.token_uri);
		provider.client_authentication = oauth2::ClientAuthentication::ABSENT;
		return AskForToken(login, prefix, "Google token endpoint", provider, oauth2::Client(),
		                   {{"grant_type", JWT_BEARER_GRANT}, {"assertion", assertion}}, canceller);
	};
}

//! A bearer token that is used once.
class OnceLogin : public http::Authenticator {
public:
	OnceLogin(http::Origin origin_p, std::string token_p) : origin(std::move(origin_p)), token(std::move(token_p)) {
	}
	const http::Origin &For() const override {
		return origin;
	}
	std::string Authorization(const std::string &, const http::Canceller &) override {
		return "Bearer " + token;
	}
	std::string Identity() const override {
		return FingerprintKey("", "federated", {token});
	}

private:
	http::Origin origin;
	std::string token;
};

//! Exchange a workload-identity subject token for a Drive access token.
//!
//! Two hops, and BOTH are required for Drive. STS federates the platform's
//! subject token into a short-lived federated token, which by itself carries
//! only `cloud-platform`; the impersonation call is what mints a token for a
//! real service account with the Drive scope. Skipping the second hop yields
//! a token Drive rejects with a 403 that reads like a permissions problem.
//!
//! The subject token is read HERE, not at parse time. A projected Kubernetes
//! token is rotated under the process (hourly), so a value captured when the
//! secret was created works until it silently does not.
oauth2::TokenAnswer ExchangeExternalAccountToken(const AdcExternalAccount &ext, const std::string &scope,
                                                 const std::string &prefix, const std::string &login,
                                                 const http::Canceller &canceller) {
	// The platform writes this; a missing file means the pod is not configured
	// for federation, which is worth saying plainly rather than as an STS 400.
	std::string subject_token, why;
	if (!ReadCredentialFile(ext.subject_token_path, subject_token, why)) {
		Fail(prefix + "no workload-identity token at '" + ext.subject_token_path + "' (" + why +
		     "). This path is written by the platform (a projected service-account token, on Kubernetes); if it is "
		     "absent the workload is not federated.");
	}
	// A projected token file ends with a newline often enough to matter, and
	// STS rejects the token rather than trimming it.
	while (!subject_token.empty() && (subject_token.back() == '\n' || subject_token.back() == '\r')) {
		subject_token.pop_back();
	}
	if (subject_token.empty()) {
		Fail(prefix + "the workload-identity token at '" + ext.subject_token_path + "' is empty");
	}
	if (ext.service_account_impersonation_url.empty()) {
		Fail(prefix + "these credentials federate an identity but name no service_account_impersonation_url, so no "
		              "token can carry the Drive scope. Add a service account to the credential configuration.");
	}

	// --- hop 1: STS token exchange (RFC 8693) ------------------------------
	auto provider = GoogleProvider(ext.token_url);
	provider.client_authentication = oauth2::ClientAuthentication::ABSENT;
	const auto federated = AskForToken(
	    login, prefix, "STS endpoint", provider, oauth2::Client(),
	    {{"grant_type", "urn:ietf:params:oauth:grant-type:token-exchange"},
	     {"audience", ext.audience},
	     // cloud-platform, NOT the Drive scope: a federated token may only carry
	     // scopes the pool grants, and the Drive scope is applied at impersonation.
	     {"scope", "https://www.googleapis.com/auth/cloud-platform"},
	     {"requested_token_type", "urn:ietf:params:oauth:token-type:access_token"},
	     {"subject_token_type", ext.subject_token_type},
	     {"subject_token", subject_token}},
	    canceller, [](const oauth2::LoginError &) {
		    return std::string("\n\nA rejected subject token usually means the audience does not match the workload "
		                       "identity pool provider this token was minted for.");
	    });

	// --- hop 2: impersonate the service account, WITH the Drive scope. Google's
	// own request, not OAuth: JSON in, JSON out. ---------------------------
	const auto &url = ext.service_account_impersonation_url;
	http::Url target;
	try {
		target = http::ParseUrl(url);
	} catch (const std::invalid_argument &e) {
		Fail(prefix + "the credentials name an unusable service_account_impersonation_url: " + e.what());
	}
	if (!target.origin.Secure()) {
		Fail(prefix + "the credentials name an unusable service_account_impersonation_url: it must start with https://");
	}
	picojson::object body;
	body["scope"] = picojson::value(picojson::array {picojson::value(scope)});
	body["lifetime"] = picojson::value(std::string("3600s"));
	auto request = http::Request::Make("POST", target);
	request.body = picojson::value(body).serialize();
	request.content_type = "application/json";
	request.repeat = http::Repeat::SAFE; // a second token does no harm
	auto sending = canceller;
	sending.deadline = std::min(sending.deadline, std::chrono::steady_clock::now() + kTokenTimeout);
	OnceLogin federated_login(target.origin, federated.access_token);
	const auto access = AccessTo(url, login);
	const auto answer = http::Exchange(access.parts, std::move(request), sending, access.policy, &federated_login).Run().attempt;
	if (answer.failure == http::Failure::CANCELLED) {
		throw oauth2::LoginError(oauth2::LoginProblem::CANCELLED, "cancelled");
	}
	if (!answer.Answered()) {
		throw oauth2::LoginError(oauth2::LoginProblem::UNAVAILABLE,
		                         prefix + "no response from the service-account impersonation endpoint (" + url +
		                             "); check network connectivity (" + answer.error + ")");
	}
	if (answer.response.status != 200) {
		Fail(prefix + "service-account impersonation returned HTTP " + std::to_string(answer.response.status) +
		     "\n\nThe federated principal needs roles/iam.workloadIdentityUser on the service account it impersonates.");
	}

	// A DIFFERENT response shape from the token endpoint: camelCase
	// `accessToken`, and `expireTime` as an RFC 3339 STRING rather than a
	// lifetime in seconds.
	picojson::value root;
	if (!picojson::parse(root, answer.response.body).empty() || !root.is<picojson::object>()) {
		Fail(prefix + "the impersonation response was not valid JSON");
	}
	const auto &token = root.get("accessToken");
	if (!token.is<std::string>()) {
		Fail(prefix + "the impersonation response contained no accessToken");
	}
	oauth2::TokenAnswer out;
	out.access_token = token.get<std::string>();
	GDriveWire::Get().redactor.Add(out.access_token);
	// The lifetime we REQUESTED rather than `expireTime`: that is what was
	// granted, and an RFC 3339 parser here would be a second thing to get wrong.
	out.expires_in = 3600;
	return out;
}

std::string GetOrEmpty(const KeyValueSecret &kv, const char *key) {
	Value v;
	if (kv.TryGetValue(key, v) && !v.IsNull()) {
		return v.ToString();
	}
	return "";
}

// REQ-NF-03 / S-1.8: distinct, actionable message for a missing/unreadable
// key file. Never reads the file's *contents* into this message -- only the
// path, which is not secret material.
std::string ReadFileOrThrow(const std::string &path, const std::string &secret_name) {
	std::string contents, why;
	if (!ReadCredentialFile(path, contents, why)) {
		throw IOException(
		    "gdrive secret '%s': service-account key file " +
		        (why == "not found or not readable" ? why : "cannot be used, " + why) + ": '%s'. "
		    "Check the KEY_FILE path, or recreate the secret, e.g.:\n"
		    "  CREATE SECRET %s (TYPE gdrive, PROVIDER service_account, KEY_FILE '/etc/creds/sa.json');",
		    secret_name.c_str(), path.c_str(), secret_name.c_str());
	}
	return contents;
}

GDriveAuthContext BuildContextFromServiceAccount(const GDriveQuery &query, const KeyValueSecret &kv,
                                                 const std::string &secret_name, int64_t max_age_seconds) {
	const std::string key_file = GetOrEmpty(kv, "key_file");
	if (key_file.empty()) {
		throw InvalidInputException("gdrive secret '%s' (PROVIDER service_account) is missing KEY_FILE.",
		                             secret_name.c_str());
	}
	std::string scope = GetOrEmpty(kv, "drive_scope");
	if (scope.empty()) {
		scope = SCOPE_DRIVE_READONLY; // REQ-NF-04
	}

	// Cache key covers the KEY FILE (path+size+mtime), the scope and the
	// delegated subject -- everything that changes which token Google hands
	// back. See FingerprintKey: a name-only key leaks tokens between
	// same-named secrets in different databases sharing one process.
	const std::string cache_key =
	    FingerprintKey(secret_name, "service_account",
	                   {KeyFileStamp(key_file), scope, GetOrEmpty(kv, "subject")});

	// The key is read and parsed HERE, at resolution, and the source keeps the
	// parsed key -- the same policy as credential_chain's captured ADC
	// document. The cache key and the handle's identity (which keys the path
	// and block caches) are stamped from this file now; a mint that re-read
	// the file an hour later could sign as a DIFFERENT principal replaced on
	// disk meanwhile and file its token, and its bytes, under the old
	// identity. A rotated key is picked up by the next open, whose new stamp
	// is a new identity. The cost: the key stays in memory for as long as a
	// handle holds the source, and every resolution reads the file once (a
	// local read; a cached token still needs no signing and no network call,
	// REQ-NF-02).
	std::string key_json = ReadFileOrThrow(key_file, secret_name);
	ServiceAccountKeyParse parsed = ParseServiceAccountKey(key_json);
	key_json.clear(); // the parsed key is what is kept; the raw text is not

	if (!parsed.ok) {
		// ParseServiceAccountKey guarantees parsed.error never quotes key
		// material (see its own doc comment and S-1.8's Catch2 coverage).
		throw InvalidInputException("gdrive secret '%s': invalid service-account key file '%s': %s",
		                             secret_name.c_str(), key_file.c_str(), parsed.error.c_str());
	}

	GDriveAuthContext ctx;
	ctx.tokens = std::make_shared<StoredTokenSource>(
	    cache_key,
	    ServiceAccountMint(parsed.key, scope,
	                       "gdrive secret '" + secret_name + "': failed to obtain an access token from Google: "),
	    max_age_seconds);
	RequireToken(*ctx.tokens, query);
	ctx.drive_id = GetOrEmpty(kv, "drive_id");
	ctx.root_folder_id = GetOrEmpty(kv, "root_folder_id");
	ctx.scope = scope;
	ctx.secret_name = secret_name;
	return ctx;
}

// ---------------------------------------------------------------------------
// PROVIDER credential_chain -- Application Default Credentials (D-10).
//
// Resolution is deliberately thin: find the ADC document, decide which of the
// two token strategies this extension ALREADY has applies to it, and hand
// off. An `authorized_user` document carries exactly the triple that the
// config provider's refresh path consumes; a `service_account` document is
// exactly what the RFC 7523 minting path consumes. No third strategy exists,
// and none should be added here.
//
// Everything about WHERE to look and WHAT a document means is pure and lives
// in gdrive_adc.cpp; this function only touches the environment, the
// filesystem, and the token cache.
// ---------------------------------------------------------------------------

//! Read an environment variable as a std::string, treating unset and empty
//! the same -- an exported-but-empty GOOGLE_APPLICATION_CREDENTIALS is a
//! shell accident, not a request to open a file called "".
std::string GetEnvOrEmpty(const char *name) {
	const char *value = std::getenv(name);
	return value ? std::string(value) : std::string();
}

//! The ADC file a credential_chain secret authenticates with. The
//! gdrive_adc_file setting outranks the environment: a DuckDB session cannot
//! export a variable to itself, so this is the only way to point one
//! connection at a specific credential. Empty if none is found.
std::string ResolveChainAdcPath(optional_ptr<FileOpener> opener) {
	Value setting;
	if (FileOpener::TryGetCurrentSetting(opener, "gdrive_adc_file", setting) && !setting.IsNull() &&
	    !setting.ToString().empty()) {
		return setting.ToString();
	}
	AdcPathInputs inputs;
	inputs.google_application_credentials = GetEnvOrEmpty("GOOGLE_APPLICATION_CREDENTIALS");
	inputs.cloudsdk_config = GetEnvOrEmpty("CLOUDSDK_CONFIG");
	inputs.home = GetEnvOrEmpty("HOME");
	inputs.appdata = GetEnvOrEmpty("APPDATA");
	return ResolveAdcPath(inputs);
}

GDriveAuthContext BuildContextFromCredentialChain(const GDriveQuery &query, optional_ptr<FileOpener> opener,
                                                  const KeyValueSecret &kv, const std::string &secret_name,
                                                  int64_t max_age_seconds) {
	std::string scope = GetOrEmpty(kv, "drive_scope");
	if (scope.empty()) {
		scope = SCOPE_DRIVE_READONLY; // REQ-NF-04
	}

	const std::string adc_path = ResolveChainAdcPath(opener);

	if (adc_path.empty()) {
		throw IOException("gdrive secret '%s': %s", secret_name.c_str(),
		                   NoCredentialsMessage().c_str());
	}

	std::string adc_json, why;
	if (!ReadCredentialFile(adc_path, adc_json, why)) {
		// The path is not secret, and naming it is what turns "no credentials"
		// from a riddle into a fact the reader can check with `ls`.
		throw IOException("gdrive secret '%s': no usable credentials file at '%s' (%s).\n\n%s",
		                   secret_name.c_str(), adc_path.c_str(), why.c_str(), NoCredentialsMessage().c_str());
	}

	AdcParse parsed = ParseAdcJson(adc_json);
	adc_json.clear(); // never keep credential text around longer than needed
	if (!parsed.ok) {
		// ParseAdcJson guarantees its error quotes no credential material.
		throw InvalidInputException("gdrive secret '%s': credentials file '%s' is unusable: %s",
		                             secret_name.c_str(), adc_path.c_str(), parsed.error.c_str());
	}

	// Checked before a token is minted, not on the first Drive call.
	//
	// Drive refuses a user credential that names no quota project outright,
	// and its message -- "the drive.googleapis.com API requires a quota
	// project, which is not set by default" -- arrives attached to whatever
	// query the user happened to run. It then reads as a problem with that
	// query, or with that file, rather than with a credential a gcloud command
	// wrote days earlier. Refusing here names the file and the fix, and avoids
	// minting a token that could not have worked.
	//
	// AUTHORIZED_USER only: a service account carries its own project
	// association, and sending it an x-goog-user-project it lacks
	// serviceusage permission on turns a working call into a 403.
	if (parsed.kind == AdcKind::AUTHORIZED_USER && parsed.user.quota_project_id.empty()) {
		throw IOException(
		    "gdrive secret '%s': the credentials at '%s' name no quota project, and Drive refuses a "
		    "user credential without one. Set it with:\n"
		    "  gcloud auth application-default set-quota-project <PROJECT_ID>\n"
		    "or use a service-account key, which carries its own project association\n"
		    "  CREATE SECRET (TYPE gdrive, PROVIDER service_account, KEY_FILE '/path/to/key.json');",
		    secret_name.c_str(), adc_path.c_str());
	}

	// The cache key fingerprints the RESOLVED SOURCE, not the provider name.
	// Keying on "credential_chain" alone would hand database A's token to
	// database B in the same process whenever both hold a chain secret and
	// point at different credentials -- the exact cross-tenant bug documented
	// at FingerprintKey above, which this provider would otherwise reintroduce
	// in its most tempting form (there are no user-supplied fields to key on).
	const std::string cache_key =
	    FingerprintKey(secret_name, "credential_chain", {KeyFileStamp(adc_path), scope});

	// The parsed document is captured, so a re-mint an hour into a scan does
	// not depend on the file still being where it was.
	const auto about = "gdrive secret '" + secret_name + "': failed to ";
	MintFn mint;
	switch (parsed.kind) {
	case AdcKind::EXTERNAL_ACCOUNT:
		// Workload identity federation. No key is involved: the platform's
		// subject token is exchanged at STS and then used to impersonate a
		// service account WITH the Drive scope. The subject token is read per
		// exchange, so its hourly rotation is picked up.
		mint = [ext = parsed.external_account, scope,
		        prefix = about + "obtain an access token from the workload-identity credentials at '" + adc_path +
		                 "': "](const std::string &login, const http::Canceller &canceller) {
			return ExchangeExternalAccountToken(ext, scope, prefix, login, canceller);
		};
		break;
	case AdcKind::AUTHORIZED_USER:
		mint = RefreshGrantMint(parsed.user.client_id, parsed.user.client_secret, parsed.user.refresh_token,
		                        about + "refresh an access token from the credentials at '" + adc_path + "': ",
		                        "\n\nIf this credential was revoked, re-run `gcloud auth application-default login`.");
		break;
	default:
		// SERVICE_ACCOUNT. Note this is the arm google-cloud-cpp gets wrong for
		// Drive -- its token generator self-signs a JWT, which Drive rejects
		// with 401. Minting a real access token via RFC 7523 is what works, and
		// this extension already does it.
		mint = ServiceAccountMint(parsed.service_account, scope,
		                          about + "obtain an access token using the service-account credentials at '" +
		                              adc_path + "': ");
	}

	GDriveAuthContext ctx;
	ctx.tokens = std::make_shared<StoredTokenSource>(cache_key, std::move(mint), max_age_seconds);
	RequireToken(*ctx.tokens, query);
	ctx.drive_id = GetOrEmpty(kv, "drive_id");
	ctx.root_folder_id = GetOrEmpty(kv, "root_folder_id");
	ctx.scope = scope;
	ctx.secret_name = secret_name;
	// User credentials only. A service account carries its own project
	// association, and sending it an x-goog-user-project it has no
	// serviceusage permission on turns a working call into a 403.
	if (parsed.kind == AdcKind::AUTHORIZED_USER) {
		ctx.quota_project_id = parsed.user.quota_project_id;
	}
	return ctx;
}

// ---------------------------------------------------------------------------
// PROVIDER authorization_code -- interactive browser consent (C-1..C-4).
//
// Runs at FIRST USE rather than at CREATE SECRET, so a SQL statement never
// blocks on a human clicking a consent screen, and so creating the secret is
// testable without a browser.
//
// After the flow completes the refresh token is written back into the secret,
// which is the difference between OAuth that works once and OAuth that keeps
// working. (The gsheets extension does not do this: it stores only the access
// token, so its browser flow has to be repeated every hour.)
// ---------------------------------------------------------------------------
//! What RefreshGrantMint says first, for the providers whose refresh token is in
//! the secret.
std::string RefreshPrefix(const std::string &secret_name) {
	return "gdrive secret '" + secret_name + "': failed to refresh an access token from Google: ";
}

//! Stores the refresh token in the secret, so that the sign-in happens once.
//!
//! This MUST go through the secret manager. Mutating the KeyValueSecret we were
//! handed does nothing: SecretMatch's constructor copies the SecretEntry, whose
//! copy constructor Clone()s the secret, so a lookup returns a deep copy that is
//! destroyed when the match goes out of scope. Writing to it succeeds, changes
//! nothing, and reports no error -- the flow appears to work and the next expiry
//! silently prompts again.
void KeepInSecret(ClientContext &context, const std::string &secret_name, const oauth2::TokenAnswer &tokens) {
	auto &manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = manager.GetSecretByName(transaction, secret_name);
	const auto *stored = entry ? dynamic_cast<const KeyValueSecret *>(entry->secret.get()) : nullptr;
	if (!stored) {
		return; // dropped meanwhile
	}
	auto updated = make_uniq<KeyValueSecret>(*stored);
	updated->secret_map["access_token"] = Value(tokens.access_token);
	updated->secret_map["refresh_token"] = Value(tokens.refresh_token);
	updated->secret_map["expires_at"] = Value(std::to_string(NowUnix() + tokens.expires_in));
	manager.RegisterSecret(transaction, std::move(updated), OnCreateConflict::REPLACE_ON_CONFLICT, entry->persist_type,
	                       entry->storage_mode);
}

//! Google's consent page in the user's browser, and the redirect back to this
//! computer.
oauth2::TokenAnswer SignIn(const GDriveQuery &query, const std::string &identity, const std::string &secret_name,
                           const std::string &client_id, const std::string &client_secret, const std::string &scope,
                           const std::string &port) {
	const auto google = BuildGoogleOAuthParams(scope);
	auto provider = GoogleProvider(google.token_url);
	provider.authorization_url = google.auth_url;
	// access_type=offline + prompt=consent; without both Google issues no
	// refresh token and the flow silently degrades to one hour of access.
	for (const auto &param : google.extra_auth_params) {
		provider.authorization_params.emplace_back(param.first, param.second);
	}
	oauth2::Client client;
	client.id = client_id;
	client.secret = client_secret;
	client.scope = google.scope;
	const std::string redirect_uri = "http://localhost:" + (port.empty() ? std::string("8020") : port);
	std::string problem;
	try {
		oauth2::LoopbackListener listener(redirect_uri); // before the browser opens
		const auto login = oauth2::StartLogin(provider, client, listener.RedirectUri());
		Printer::Print("gdrive: sign in to Google in the browser window that opens. If none does, open this address on "
		               "this computer:\n  " +
		               login.url);
		try {
			erpl_web::OAuth2Browser::OpenUrl(login.url);
		} catch (const std::exception &) {
			// the address is printed
		}
		auto waiting = query.Canceller();
		waiting.deadline = std::min(waiting.deadline, std::chrono::steady_clock::now() + std::chrono::seconds(60));
		const auto code = listener.Wait(login, provider.name, waiting);
		IncrementGlobalTokenRequest();
		return oauth2::ExchangeCode(AccessTo(provider.token_url, identity), provider, client, login, code,
		                            query.Canceller());
	} catch (const oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			query.Check();
			throw InterruptException();
		}
		problem = e.problem == oauth2::LoginProblem::DEADLINE ? "nobody signed in within 60 seconds" : e.what();
	} catch (const std::exception &e) { // the port is in use
		problem = e.what();
	}
	throw IOException("gdrive secret '%s': the browser consent flow did not complete: %s\n"
	                  "This flow needs a browser on this machine and a free port for the redirect (%s). On a headless "
	                  "host use PROVIDER credential_chain or PROVIDER service_account instead.",
	                  secret_name, problem, redirect_uri);
}

GDriveAuthContext BuildContextFromAuthorizationCode(const GDriveQuery &query, ClientContext &context,
                                                    const KeyValueSecret &kv, const std::string &secret_name,
                                                    int64_t max_age_seconds) {
	std::string scope = GetOrEmpty(kv, "drive_scope");
	if (scope.empty()) {
		scope = SCOPE_DRIVE_READONLY;
	}

	const std::string client_id = GetOrEmpty(kv, "client_id");
	const std::string client_secret = GetOrEmpty(kv, "client_secret");
	if (client_id.empty() || client_secret.empty()) {
		throw InvalidInputException("gdrive secret '%s' (PROVIDER authorization_code) is missing CLIENT_ID or "
		                             "CLIENT_SECRET.",
		                             secret_name.c_str());
	}

	auto make_ctx = [&](std::shared_ptr<GDriveTokenSource> tokens) {
		GDriveAuthContext ctx;
		ctx.tokens = std::move(tokens);
		ctx.drive_id = GetOrEmpty(kv, "drive_id");
		ctx.root_folder_id = GetOrEmpty(kv, "root_folder_id");
		ctx.scope = scope;
		ctx.secret_name = secret_name;
		return ctx;
	};

	// The refresh token names the USER: without it, a same-named secret
	// recreated with another user's refresh token was handed the first
	// user's cached access token for up to an hour.
	const std::string stored_refresh = GetOrEmpty(kv, "refresh_token");
	const std::string cache_key =
	    FingerprintKey(secret_name, "authorization_code", {client_id, client_secret, scope, stored_refresh});

	// A refresh token from an earlier consent means no browser is needed: the
	// normal path after the first use. Without one, a consent earlier in this
	// process may have left an access token; it cannot be renewed, so once it
	// lapses, Drive's 401 stands.
	auto stored = std::make_shared<StoredTokenSource>(
	    cache_key,
	    stored_refresh.empty()
	        ? MintFn()
	        : RefreshGrantMint(client_id, client_secret, stored_refresh, RefreshPrefix(secret_name)),
	    max_age_seconds);
	try {
		stored->Ask(std::string(), query.Canceller());
		return make_ctx(std::move(stored));
	} catch (const oauth2::LoginError &e) {
		// A revoked or expired refresh token is exactly the case where
		// re-consenting is the right answer. Anything else is not: a network
		// failure would open a browser that cannot help.
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			query.Check();
			throw InterruptException();
		}
		if (!e.NeedsLogin()) {
			throw IOException("%s", e.what());
		}
	}

	// Fail fast before anything is launched or bound. The browser
	// launcher's own failure is not seen, so on a headless host the flow blocks
	// until the callback handler times out and then reports a timeout -- which
	// reads as "you were too slow" rather than "this machine has no browser".
	{
		DisplayEnvironment display_env;
#if !defined(_WIN32) && !defined(__APPLE__)
		display_env.is_posix_non_apple = true;
#endif
		display_env.display = GetEnvOrEmpty("DISPLAY");
		display_env.wayland_display = GetEnvOrEmpty("WAYLAND_DISPLAY");
		display_env.ssh_connection = GetEnvOrEmpty("SSH_CONNECTION");
		if (!CanLaunchBrowser(display_env)) {
			throw IOException("gdrive secret '%s': %s", secret_name.c_str(), NoBrowserMessage().c_str());
		}
	}

	const auto tokens =
	    SignIn(query, cache_key, secret_name, client_id, client_secret, scope, GetOrEmpty(kv, "redirect_port"));
	if (!tokens.refresh_token.empty()) {
		KeepInSecret(context, secret_name, tokens);
	}

	// Cache under the key the NEXT resolution will compute: it reads the
	// refresh token just persisted into the secret, not the one (absent or
	// revoked) this resolution started from. Keyed on the old one, the next
	// open missed this token and minted again, and the two keys split one
	// credential into two mint groups.
	const std::string flow_key =
	    tokens.refresh_token.empty()
	        ? cache_key
	        : FingerprintKey(secret_name, "authorization_code", {client_id, client_secret, scope, tokens.refresh_token});
	GDriveWire::Get().tokens.Seed(flow_key, tokens);

	// Later expiry or a 401 refreshes with the token the flow just returned;
	// without one (Google withheld it) there is nothing to refresh with.
	MintFn mint;
	if (!tokens.refresh_token.empty()) {
		mint = RefreshGrantMint(client_id, client_secret, tokens.refresh_token, RefreshPrefix(secret_name));
	}
	return make_ctx(std::make_shared<StoredTokenSource>(flow_key, std::move(mint), max_age_seconds));
}

GDriveAuthContext BuildContextFromConfig(const GDriveQuery &query, const KeyValueSecret &kv,
                                         const std::string &secret_name, int64_t max_age_seconds) {
	std::string scope = GetOrEmpty(kv, "drive_scope");
	if (scope.empty()) {
		scope = SCOPE_DRIVE_READONLY;
	}

	auto make_ctx = [&](std::shared_ptr<GDriveTokenSource> tokens) {
		GDriveAuthContext ctx;
		ctx.tokens = std::move(tokens);
		RequireToken(*ctx.tokens, query);
		ctx.drive_id = GetOrEmpty(kv, "drive_id");
		ctx.root_folder_id = GetOrEmpty(kv, "root_folder_id");
		ctx.scope = scope;
		ctx.secret_name = secret_name;
		return ctx;
	};

	const std::string access_token = GetOrEmpty(kv, "access_token");
	const std::string refresh_token = GetOrEmpty(kv, "refresh_token");
	const std::string client_id = GetOrEmpty(kv, "client_id");
	const std::string client_secret = GetOrEmpty(kv, "client_secret");
	const bool can_refresh = !refresh_token.empty() && !client_id.empty() && !client_secret.empty();

	// An explicit ACCESS_TOKEN is used as-is: "I already have a token, use
	// it." With nothing else, the caller owns its lifetime and a 401 stands.
	// With REFRESH_TOKEN/CLIENT_ID/CLIENT_SECRET beside it, the pasted token is
	// still what is sent first -- but when Drive rejects it (expired, revoked)
	// the refresh grant takes over instead of failing an hour into a scan.
	if (!access_token.empty()) {
		if (!http::IsHeaderValue(access_token)) {
			throw InvalidInputException("gdrive secret '%s': the ACCESS_TOKEN contains a line break or another control "
			                            "character. It was probably copied together with its line end; recreate the "
			                            "secret without it.",
			                            secret_name);
		}
		if (!can_refresh) {
			return make_ctx(std::make_shared<StaticTokenSource>(access_token));
		}
		// The pasted token is part of the key: it is what this slot starts
		// from, and a refresh-only secret over the same credential must not be
		// handed it.
		const std::string cache_key =
		    FingerprintKey(secret_name, "config", {client_id, client_secret, refresh_token, access_token});
		return make_ctx(std::make_shared<StoredTokenSource>(
		    cache_key, RefreshGrantMint(client_id, client_secret, refresh_token, RefreshPrefix(secret_name)),
		    max_age_seconds, access_token));
	}

	// No ACCESS_TOKEN: mint from REFRESH_TOKEN + CLIENT_ID + CLIENT_SECRET via
	// `grant_type=refresh_token` against Google's token endpoint. This is the
	// delegated-user path a service account needs to write outside a Shared
	// Drive (it has no storage quota of its own -- see CLAUDE.md's
	// live-test-credentials note).
	if (refresh_token.empty() || client_id.empty() || client_secret.empty()) {
		throw InvalidInputException(
		    "gdrive secret '%s' (PROVIDER config) has no usable ACCESS_TOKEN, and refreshing needs all three of "
		    "REFRESH_TOKEN, CLIENT_ID and CLIENT_SECRET (at least one is missing). Recreate it with either a fresh "
		    "token:\n"
		    "  CREATE SECRET %s (TYPE gdrive, PROVIDER config, ACCESS_TOKEN '...');\n"
		    "or a refreshable one:\n"
		    "  CREATE SECRET %s (TYPE gdrive, PROVIDER config, CLIENT_ID '...', CLIENT_SECRET '...', "
		    "REFRESH_TOKEN '...');",
		    secret_name.c_str(), secret_name.c_str(), secret_name.c_str());
	}

	// Keyed by the credential material, not the secret name -- see
	// FingerprintKey. Two databases in one process may both hold a secret
	// called "gdrive" pointing at different Google accounts.
	const std::string cache_key = FingerprintKey(secret_name, "config", {client_id, client_secret, refresh_token});
	return make_ctx(std::make_shared<StoredTokenSource>(
	    cache_key, RefreshGrantMint(client_id, client_secret, refresh_token, RefreshPrefix(secret_name)), max_age_seconds));
}

} // namespace

GDriveAuthContext GetAuthContext(optional_ptr<FileOpener> opener, const std::string &path) {
	return GetAuthContext(opener, path, GDriveQuery(opener));
}

GDriveAuthContext GetAuthContext(optional_ptr<FileOpener> opener, const std::string &path, const GDriveQuery &query) {
	// Through the opener, not a ClientContext: DuckDB 1.5 opens an ATTACHed
	// database file with a database-level opener that has no client
	// connection, and secrets and settings are still reachable through it.
	auto secret_manager = FileOpener::TryGetSecretManager(opener);
	auto transaction = FileOpener::TryGetCatalogTransaction(opener);
	if (!secret_manager || !transaction) {
		throw IOException("gdrive: '%s' was opened without a database context, so no secret can be looked up", path);
	}
	auto match = secret_manager->LookupSecret(*transaction, path, "gdrive");

	if (!match.HasMatch()) {
		// A gdrive secret may EXIST and still not match: DuckDB's SCOPE clause
		// restricts which paths a secret applies to, and `SCOPE` is easy to
		// reach for when you meant `DRIVE_SCOPE`, the OAuth scope. Writing
		// SCOPE 'https://www.googleapis.com/auth/drive' scopes the secret to
		// paths beginning with that URL -- which no gdrive:// path does -- and
		// the secret then matches nothing. Telling that user "no secret
		// configured" sends them off to create a second one, which will not
		// match either. Say what actually happened.
		if (HasAnyGDriveSecret(opener)) {
			throw IOException(
			    "gdrive: a gdrive secret exists, but none of them apply to '%s'.\n"
			    "A secret's SCOPE clause limits which paths it covers. If you meant to set the "
			    "OAuth scope, the parameter is DRIVE_SCOPE -- SCOPE is DuckDB's path filter:\n"
			    "  CREATE SECRET g (TYPE gdrive, PROVIDER config, ACCESS_TOKEN '...',\n"
			    "                   DRIVE_SCOPE 'https://www.googleapis.com/auth/drive');\n"
			    "Check what is registered with: SELECT name, scope FROM duckdb_secrets();",
			    path);
		}
		// REQ from this slice: name the path and show a CREATE SECRET example
		// rather than letting an opaque 401 come back from Google.
		// The same advice every entry point gives (kNoSecretAdvice), leading
		// with the argument-less default (D-10).
		throw IOException("gdrive: no gdrive secret configured for '%s' -- %s", path.c_str(), kNoSecretAdvice);
	}

	const BaseSecret &base = match.GetSecret();
	const auto *kv = dynamic_cast<const KeyValueSecret *>(&base);
	if (!kv) {
		throw InvalidInputException("gdrive secret '%s' is not a key-value secret", base.GetName().c_str());
	}

	// BaseSecret::GetName() returns `const string &` on 1.5 and
	// `const Identifier &` on 2.0; duckdb_compat::Str reads either. (Calling
	// the 2.0 API directly once compiled locally only because the submodule
	// had drifted past its pin, and broke every release build -- hence the
	// shim, which CI builds against every line.)
	const std::string secret_name = duckdb_compat::Str(base.GetName());

	// Cache identity: the secret's fields plus the credential actually used
	// (see gdrive_identity.hpp for the rules, which are unit-tested).
	std::vector<std::pair<std::string, std::string>> fields;
	for (const auto &entry : kv->secret_map) {
		fields.emplace_back(entry.first, entry.second.ToString());
	}
	std::string identity_source;
	if (base.GetProvider() == "service_account") {
		identity_source = KeyFileStamp(GetOrEmpty(*kv, "key_file"));
	} else if (base.GetProvider() == "credential_chain") {
		identity_source = KeyFileStamp(ResolveChainAdcPath(opener));
	}
	const std::string identity =
	    FingerprintKey(secret_name, duckdb_compat::Str(base.GetProvider()), IdentityMaterial(duckdb_compat::Str(base.GetProvider()), fields, identity_source));
	// Testing aid (gdrive_debug_token_max_age_seconds): trust a token for at
	// most this long, so expiry under a live handle is exercisable in seconds.
	// Validated here, where it is used: below 0 is an error, 1..60 is clamped
	// to 61 (any smaller cap makes every token stale on arrival -- one token
	// request per Drive request). See NormalizeMaxAgeSeconds.
	int64_t max_age_seconds = 0;
	Value max_age;
	if (FileOpener::TryGetCurrentSetting(opener, "gdrive_debug_token_max_age_seconds", max_age) &&
	    !max_age.IsNull() && !NormalizeMaxAgeSeconds(max_age.GetValue<int64_t>(), max_age_seconds)) {
		throw InvalidInputException("gdrive: gdrive_debug_token_max_age_seconds must be 0 (no cap) or positive, "
		                             "got %lld",
		                             static_cast<long long>(max_age.GetValue<int64_t>()));
	}
	auto with_identity = [&identity, &query](GDriveAuthContext ctx) {
		ctx.identity = identity;
		ctx.query = query;
		return ctx;
	};

	if (base.GetProvider() == "service_account") {
		return with_identity(BuildContextFromServiceAccount(query, *kv, secret_name, max_age_seconds));
	}
	if (base.GetProvider() == "config") {
		return with_identity(BuildContextFromConfig(query, *kv, secret_name, max_age_seconds));
	}
	if (base.GetProvider() == "credential_chain") {
		return with_identity(BuildContextFromCredentialChain(query, opener, *kv, secret_name, max_age_seconds));
	}
	if (base.GetProvider() == "authorization_code") {
		// The one provider that needs a client connection: it writes refreshed
		// tokens back into the secret.
		auto client_context = FileOpener::TryGetClientContext(opener);
		if (!client_context) {
			throw IOException("gdrive secret '%s' (PROVIDER authorization_code) needs a client connection to "
			                  "refresh its tokens, and '%s' was opened without one (e.g. by ATTACH). Use a "
			                  "service_account, config or credential_chain secret for it.",
			                  secret_name.c_str(), path.c_str());
		}
		return with_identity(BuildContextFromAuthorizationCode(query, *client_context, *kv, secret_name, max_age_seconds));
	}

	throw InvalidInputException("gdrive secret '%s' has unsupported provider '%s'; expected 'service_account', "
	                             "'config', 'credential_chain' or 'authorization_code'.",
	                             secret_name.c_str(), base.GetProvider().c_str());
}

bool HasAnyGDriveSecret(optional_ptr<FileOpener> opener) {
	auto secret_manager = FileOpener::TryGetSecretManager(opener);
	auto transaction = FileOpener::TryGetCatalogTransaction(opener);
	if (!secret_manager || !transaction) {
		return false;
	}
	auto secrets = secret_manager->AllSecrets(*transaction);
	for (const auto &entry : secrets) {
		if (entry.secret && entry.secret->GetType() == "gdrive") {
			return true;
		}
	}
	return false;
}

} // namespace gdrive
} // namespace duckdb
