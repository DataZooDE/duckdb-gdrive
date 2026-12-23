// See gdrive_repeat.hpp. PURE.
#include "gdrive_repeat.hpp"

#include "gdrive_errors.hpp"

namespace duckdb {
namespace gdrive {

namespace http = datazoo::http;

http::Judgement JudgeGoogleReply(int status, const std::string &body) {
	if (status < 300) {
		return {http::Verdict::FINAL, false};
	}
	if (status == 401) {
		return {http::Verdict::REFUSED, false};
	}
	switch (ClassifyDriveError(status, body).kind) {
	case GDriveErrorKind::RATE_LIMIT:
		return {http::Verdict::REFUSED, true};
	case GDriveErrorKind::TRANSIENT:
		return {http::Verdict::FAILED, status == 503};
	default:
		return {http::Verdict::FINAL, false};
	}
}

http::Policy GooglePolicy() {
	http::Policy policy;
	policy.max_retries = 4;
	policy.first_delay = std::chrono::milliseconds(500);
	policy.longest_delay = std::chrono::seconds(20);
	policy.longest_retry_after = std::chrono::seconds(60);
	policy.retry_after_only_lengthens = true;
	policy.jitter = 0.25; // callers that failed together do not return together
	policy.judge = [](const http::Attempt &a) { return JudgeGoogleReply(a.response.status, a.response.body); };
	return policy;
}

bool AttemptLog::Add(const http::Attempt &a) {
	const bool repeat = any && last_status != 401;
	earlier = earlier || last;
	last = a.Answered() ? JudgeGoogleReply(a.response.status, a.response.body).verdict == http::Verdict::FAILED
	                    : a.sent != http::Sent::NO;
	last_status = a.Answered() ? a.response.status : 0;
	any = true;
	return repeat;
}

} // namespace gdrive
} // namespace duckdb
