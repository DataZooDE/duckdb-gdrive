#pragma once

#include <cstdint>

namespace duckdb {
namespace gdrive {

//! A token is renewed when fewer than this many seconds remain, not exactly at
//! expiry: a request that starts just before expiry must not race a token that
//! dies mid-flight. The rule is datazoo::oauth2::TokenStore's.
constexpr int64_t kTokenRefreshSlackSeconds = 60;

//! Validate the gdrive_debug_token_max_age_seconds setting. False for a
//! negative value (the caller rejects it). 0 (no cap) and caps above the
//! refresh slack pass through; 1..kTokenRefreshSlackSeconds are clamped to
//! kTokenRefreshSlackSeconds + 1, because any smaller cap makes a token stale
//! the moment it is minted -- one token request per Drive request.
bool NormalizeMaxAgeSeconds(int64_t requested, int64_t &effective);

} // namespace gdrive
} // namespace duckdb
