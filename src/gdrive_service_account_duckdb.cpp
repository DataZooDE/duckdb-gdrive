// S-1.7 -- the signing half of the service-account JWT flow (RFC 7523):
// RS256-sign the assertion built by BuildAssertionParts (pure,
// gdrive_service_account_pure.cpp). It needs OpenSSL, so it is apart from the
// pure half; gdrive_auth.cpp sends the assertion to Google's token endpoint.
#include "gdrive_service_account.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <cstdint>
#include <memory>
#include <string>

namespace duckdb {
namespace gdrive {

namespace {

// ---- OpenSSL RAII helpers, matching ../quack-oauth/src/jwt_verify.cpp -----

struct EvpPkeyDelete {
	void operator()(EVP_PKEY *p) const noexcept {
		EVP_PKEY_free(p);
	}
};
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDelete>;

struct EvpMdCtxDelete {
	void operator()(EVP_MD_CTX *p) const noexcept {
		EVP_MD_CTX_free(p);
	}
};
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDelete>;

struct BioDelete {
	void operator()(BIO *p) const noexcept {
		BIO_free(p);
	}
};
using BioPtr = std::unique_ptr<BIO, BioDelete>;

// Drains and discards OpenSSL's error queue. Deliberately does NOT forward
// OpenSSL's own error strings into any error text --
// on a key-shape mismatch those strings can echo fragments of DER/PEM
// structure, which is closer to key material than any error message should
// get (REQ-NF-03). Callers get a fixed, generic message instead.
void DrainOpenSslErrors() {
	while (ERR_get_error() != 0) {
	}
}

// RS256-sign `signing_input` with the service account's PEM private key.
// Returns the raw (binary) signature bytes, or std::string() on failure.
std::string SignRs256(const std::string &signing_input, const std::string &private_key_pem) {
	BioPtr key_bio(BIO_new_mem_buf(private_key_pem.data(), static_cast<int>(private_key_pem.size())));
	if (!key_bio) {
		DrainOpenSslErrors();
		return {};
	}
	EvpPkeyPtr pkey(PEM_read_bio_PrivateKey(key_bio.get(), nullptr, nullptr, nullptr));
	if (!pkey) {
		DrainOpenSslErrors();
		return {};
	}

	EvpMdCtxPtr md_ctx(EVP_MD_CTX_new());
	if (!md_ctx) {
		DrainOpenSslErrors();
		return {};
	}
	if (EVP_DigestSignInit(md_ctx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) != 1) {
		DrainOpenSslErrors();
		return {};
	}
	if (EVP_DigestSignUpdate(md_ctx.get(), signing_input.data(), signing_input.size()) != 1) {
		DrainOpenSslErrors();
		return {};
	}

	size_t sig_len = 0;
	if (EVP_DigestSignFinal(md_ctx.get(), nullptr, &sig_len) != 1) {
		DrainOpenSslErrors();
		return {};
	}
	std::string signature(sig_len, '\0');
	if (EVP_DigestSignFinal(md_ctx.get(), reinterpret_cast<unsigned char *>(&signature[0]), &sig_len) != 1) {
		DrainOpenSslErrors();
		return {};
	}
	signature.resize(sig_len);
	return signature;
}

} // namespace

std::string SignedAssertion(const ServiceAccountKey &key, const std::string &scope, int64_t now_unix,
                            std::string &error) {
	const auto parts = BuildAssertionParts(key, scope, now_unix);
	if (!parts.ok) {
		error = parts.error;
		return std::string();
	}
	const auto signature = SignRs256(parts.signing_input, key.private_key);
	if (signature.empty()) {
		error = "failed to RS256-sign the service-account assertion (check the private_key is a valid PEM RSA key)";
		return std::string();
	}
	return parts.signing_input + "." + Base64UrlEncode(signature);
}

} // namespace gdrive
} // namespace duckdb
