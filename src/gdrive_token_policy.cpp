// See gdrive_token_policy.hpp. PURE.
#include "gdrive_token_policy.hpp"

#include <cstdint>

namespace duckdb {
namespace gdrive {

bool NormalizeMaxAgeSeconds(int64_t requested, int64_t &effective) {
	if (requested < 0) {
		return false;
	}
	effective = (requested > 0 && requested <= kTokenRefreshSlackSeconds) ? kTokenRefreshSlackSeconds + 1 : requested;
	return true;
}

} // namespace gdrive
} // namespace duckdb
