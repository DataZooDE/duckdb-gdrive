// The cap of the test setting gdrive_debug_token_max_age_seconds. Freshness, the
// 401 and "many threads, one token request" are datazoo::oauth2::TokenStore's
// and are tested there; test/sql/gdrive_token_refresh.test.template proves them
// against Google.
#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include "gdrive_token_policy.hpp"

using duckdb::gdrive::kTokenRefreshSlackSeconds;
using duckdb::gdrive::NormalizeMaxAgeSeconds;

TEST_CASE("token policy: the debug cap is validated -- negative rejected, too-small clamped", "[token]") {
	int64_t effective = -7;
	// 0 = no cap; a real cap above the slack passes through unchanged.
	REQUIRE(NormalizeMaxAgeSeconds(0, effective));
	REQUIRE(effective == 0);
	REQUIRE(NormalizeMaxAgeSeconds(3600, effective));
	REQUIRE(effective == 3600);
	// Negative is a mistake, not "no cap".
	REQUIRE_FALSE(NormalizeMaxAgeSeconds(-1, effective));
	// 1..60 would make every token stale the moment it is minted -- one token
	// request per Drive request. Clamped to the smallest cap that leaves a
	// minted token usable at all.
	for (int64_t cap : {int64_t(1), int64_t(30), kTokenRefreshSlackSeconds}) {
		REQUIRE(NormalizeMaxAgeSeconds(cap, effective));
		REQUIRE(effective == kTokenRefreshSlackSeconds + 1);
	}
	REQUIRE(NormalizeMaxAgeSeconds(kTokenRefreshSlackSeconds + 1, effective));
	REQUIRE(effective == kTokenRefreshSlackSeconds + 1);
}
