#pragma once

#include "datazoo/http/exchange.hpp"

#include <string>

namespace duckdb {
namespace gdrive {

// ---------------------------------------------------------------------------
// What an answer of a Google API says about sending the request again. PURE:
// no duckdb.hpp, no I/O. datazoo::http does the sending, waiting and
// repeating; these are the rules it is given.
// ---------------------------------------------------------------------------

//! 429 and Google's 403 for a rate limit: refused before anything was done, and every request to the host slows down.
//! Any 5xx: it may or may not have been done. 401: refused. The rest is final.
datazoo::http::Judgement JudgeGoogleReply(int status, const std::string &body);

//! Attempts, pauses and Retry-After, the same for every request of this extension.
datazoo::http::Policy GooglePolicy();

//! All attempts of one call, to tell "it may have been done" from "it was not".
class AttemptLog {
public:
	//! In the order they were made. True if this one repeats a failed one (the request after a new token does not).
	bool Add(const datazoo::http::Attempt &attempt);
	//! An attempt BEFORE the last one may have been done without us learning of it. What makes a later 409 fileIdInUse
	//! "ours" (InterpretCreateReply).
	bool EarlierMayHaveLanded() const {
		return earlier;
	}
	//! Any attempt, the last one included.
	bool MayHaveLanded() const {
		return earlier || last;
	}

private:
	bool earlier = false;
	bool last = false;
	bool any = false;
	int last_status = 0;
};

} // namespace gdrive
} // namespace duckdb
