// When a request to Google is sent again, and what is known about it afterwards.
#include <catch2/catch_test_macros.hpp>

#include "gdrive_repeat.hpp"

using namespace duckdb::gdrive;
namespace http = datazoo::http;
using http::Verdict;

namespace {
std::string Reason(const std::string &reason) {
	return R"({"error":{"code":403,"message":"m","errors":[{"reason":")" + reason + R"("}]}})";
}
http::Attempt Answer(int status, const std::string &body = "") {
	http::Attempt a;
	a.response.status = status;
	a.response.body = body;
	a.sent = http::Sent::YES;
	return a;
}
http::Attempt Broken(http::Sent sent) {
	http::Attempt a;
	a.failure = sent == http::Sent::NO ? http::Failure::CONNECT : http::Failure::RECEIVE;
	a.sent = sent;
	return a;
}
} // namespace

TEST_CASE("what an answer of Google says about a repeat", "[repeat]") {
	struct {
		int status;
		std::string body;
		Verdict verdict;
		bool throttled;
	} cases[] = {
	    {200, "", Verdict::FINAL, false},
	    {308, "", Verdict::FINAL, false}, // of a resumable upload: go on
	    {400, "", Verdict::FINAL, false},
	    {401, "", Verdict::REFUSED, false},
	    {403, Reason("insufficientPermissions"), Verdict::FINAL, false},
	    {403, Reason("rateLimitExceeded"), Verdict::REFUSED, true},
	    {403, Reason("userRateLimitExceeded"), Verdict::REFUSED, true},
	    {403, Reason("storageQuotaExceeded"), Verdict::FINAL, false},
	    {404, "", Verdict::FINAL, false},
	    {429, "<html>", Verdict::REFUSED, true},
	    {500, "", Verdict::FAILED, false},
	    {502, "", Verdict::FAILED, false},
	    {503, "", Verdict::FAILED, true},
	    {504, "", Verdict::FAILED, false},
	};
	for (auto &c : cases) {
		INFO(c.status << " " << c.body);
		const auto judged = JudgeGoogleReply(c.status, c.body);
		CHECK(judged.verdict == c.verdict);
		CHECK(judged.throttled == c.throttled);
	}
}

TEST_CASE("an attempt that may have been done is remembered", "[repeat]") {
	struct {
		http::Attempt first;
		bool landed;
	} cases[] = {
	    {Broken(http::Sent::MAYBE), true}, {Broken(http::Sent::YES), true}, {Answer(500), true},
	    {Answer(503), true},               {Broken(http::Sent::NO), false}, {Answer(429), false},
	    {Answer(401), false},
	};
	for (auto &c : cases) {
		INFO(c.first.response.status << " " << static_cast<int>(c.first.sent));
		AttemptLog log;
		CHECK_FALSE(log.Add(c.first));
		CHECK_FALSE(log.EarlierMayHaveLanded()); // the last one is not an earlier one
		CHECK(log.MayHaveLanded() == c.landed);
		CHECK(log.Add(Answer(409)) == (c.first.response.status != 401)); // after a new token it is no retry
		CHECK(log.EarlierMayHaveLanded() == c.landed);
		log.Add(Answer(429));
		CHECK(log.EarlierMayHaveLanded() == c.landed);
	}
}
