// See gdrive_wire.hpp.
#include "gdrive_wire.hpp"

#include "gdrive_version.hpp"

#include "datazoo/http/httplib_transport.hpp"
#include "datazoo/http_duckdb/query.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <thread>
#ifndef _WIN32
#include <pthread.h>
#endif

namespace duckdb {
namespace gdrive {

namespace http = datazoo::http;

namespace {

//! No limit of our own on requests at a time: DuckDB's threads are the limit,
//! until a host asks to slow down.
constexpr uint32_t kRequestsAtATime = 1000;

http::TransportConfig Config() {
	http::TransportConfig config;
	config.connect_timeout = std::chrono::seconds(10);
	config.read_timeout = std::chrono::seconds(60);
	config.user_agent = "duckdb-gdrive/" + GdriveVersion();
	return config;
}

http::ConnectionPool::Limits PoolLimits() {
	http::ConnectionPool::Limits limits;
	limits.idle_connections = 128;
	limits.idle_time = std::chrono::minutes(3); // a query that follows soon pays for no new connection
	return limits;
}

//! How long a stopped query goes on for what must be finished.
constexpr int64_t kGraceMs = 30000;

int64_t NowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

//! What this extension remembers about the query that a connection runs.
struct QueryState : public ClientContextState {
	//! Since when the stopped query waits for a sign of life from Google; 0: not
	//! stopped, as far as anyone noticed.
	std::atomic<int64_t> silent_since {0};
	std::mutex lock;
	std::set<std::string> published;

	void QueryBegin(ClientContext &) override {
		silent_since = 0;
		std::lock_guard<std::mutex> guard(lock);
		published.clear();
	}
	static shared_ptr<QueryState> Of(ClientContext &context) {
		return context.registered_state->GetOrCreate<QueryState>("gdrive_query");
	}
};

} // namespace

GDriveWire::GDriveWire()
    : transport(new http::HttplibTransport(Config())), pool(PoolLimits()), governors(kRequestsAtATime) {
}

GDriveWire &GDriveWire::Get() {
	// Never destroyed: OpenSSL may be gone before static destructors run. The
	// child of a fork starts anew, because it must neither use the parent's
	// connections nor wait for a lock another thread held at that moment.
	static std::atomic<GDriveWire *> wire {nullptr};
	static std::once_flag once;
	std::call_once(once, [] {
		wire = new GDriveWire();
#ifndef _WIN32
		pthread_atfork(nullptr, nullptr, [] { wire = new GDriveWire(); });
#endif
	});
	return *wire.load();
}

http::ExchangeParts GDriveWire::PartsFor(const http::Origin &origin, const std::string &login) {
	return {*transport, pool, governors.Of(origin, login), http::Clock::System()};
}

GDriveQuery::GDriveQuery(optional_ptr<FileOpener> opener) : GDriveQuery(opener, FileOpenFlags()) {
}

GDriveQuery::GDriveQuery(optional_ptr<FileOpener> opener, FileOpenFlags flags)
    : context(http::OwningQuery(opener, flags)) {
	auto database = FileOpener::TryGetDatabase(opener);
	if (database) {
		db = database->shared_from_this();
	}
}

GDriveQuery GDriveQuery::ToTheEnd() const {
	auto out = *this;
	out.to_the_end = true;
	return out;
}

void GDriveQuery::Publishes(const std::string &path) const {
	auto client = context.lock();
	if (client) {
		auto state = QueryState::Of(*client);
		std::lock_guard<std::mutex> guard(state->lock);
		state->published.insert(path);
	}
}

bool GDriveQuery::Published(const std::string &path) const {
	auto client = context.lock();
	if (!client) {
		return false;
	}
	auto state = QueryState::Of(*client);
	std::lock_guard<std::mutex> guard(state->lock);
	return state->published.count(path) > 0;
}

GDriveQuery GDriveQuery::ForCleanup(std::chrono::seconds time) const {
	auto out = *this;
	out.stoppable = false;
	out.deadline = std::chrono::steady_clock::now() + time;
	return out;
}

bool GDriveQuery::Stopped() const {
	auto client = stoppable ? context.lock() : nullptr;
	if (!client || !http::QueryCanceller(*client).Stopped()) {
		return false;
	}
	if (!to_the_end) {
		return true;
	}
	auto state = QueryState::Of(*client);
	const auto now = NowMs();
	int64_t since = 0;
	return !state->silent_since.compare_exchange_strong(since, now) && now - since > kGraceMs;
}

void GDriveQuery::Check() const {
	auto client = context.lock();
	if (client && Stopped()) {
		http::QueryCanceller(*client).Check();
	}
}

http::Canceller GDriveQuery::Canceller() const {
	http::Canceller canceller;
	if (stoppable) {
		auto self = *this;
		canceller.stopped = [self] { return self.Stopped(); };
	}
	canceller.deadline = deadline;
	return canceller;
}

void GDriveQuery::Wait(std::chrono::milliseconds time) const {
	const auto end = std::chrono::steady_clock::now() + time;
	for (;;) {
		Check();
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
		if (left.count() <= 0) {
			return;
		}
		std::this_thread::sleep_for(std::min(left, std::chrono::milliseconds(10)));
	}
}

void GDriveQuery::Log(const http::Request &request, const http::Attempt &attempt) const {
	auto client = context.lock();
	if (client) {
		auto state = QueryState::Of(*client);
		if (attempt.Answered() && state->silent_since) {
			state->silent_since = NowMs();
		}
		http::LogAttempt(Logger::Get(*client), &GDriveWire::Get().redactor, request, attempt);
		return;
	}
	auto database = db.lock();
	if (database) {
		http::LogAttempt(Logger::Get(*database), &GDriveWire::Get().redactor, request, attempt);
	}
}

} // namespace gdrive
} // namespace duckdb
