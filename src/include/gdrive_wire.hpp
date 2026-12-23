#pragma once

#include "datazoo/http/exchange.hpp"
#include "datazoo/http/redactor.hpp"
#include "datazoo/oauth2/token_store.hpp"

#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace duckdb {

class ClientContext;
class FileOpener;

namespace gdrive {

// ---------------------------------------------------------------------------
// Between datazoo::http, which sends every request of this extension, and
// DuckDB: what the requests of the process share, and the query a request is
// made for.
// ---------------------------------------------------------------------------

//! Open connections, access tokens, the pace of each host. One per process; a
//! forked child gets an empty one.
class GDriveWire {
public:
	static GDriveWire &Get();

	//! `login`: whose requests they are, empty for none. A quota is the user's,
	//! so one login being told to slow down does not hold back another.
	datazoo::http::ExchangeParts PartsFor(const datazoo::http::Origin &origin, const std::string &login);

	datazoo::oauth2::TokenStore tokens;
	datazoo::http::Redactor redactor;

private:
	GDriveWire();

	std::unique_ptr<datazoo::http::Transport> transport;
	datazoo::http::ConnectionPool pool;
	std::mutex lock;
	//! Kept: a pause that a host asked for outlives the query that ran into it.
	std::map<std::string, std::unique_ptr<datazoo::http::SharedGovernor>> governors;
};

//! The query a request is made for: what stops it, and whose log it goes to.
//! Holds the connection weakly, because file handles keep one.
class GDriveQuery {
public:
	//! None: a database file opened by ATTACH, for example. Nothing stops it.
	GDriveQuery() = default;
	explicit GDriveQuery(optional_ptr<FileOpener> opener);

	//! For requests that clean up after a query: DuckDB removes the output of an
	//! interrupted COPY while the query is still marked as interrupted. They must
	//! go out all the same, but end after `time`.
	GDriveQuery ForCleanup(std::chrono::seconds time) const;

	bool Stopped() const;
	//! Throws DuckDB's own error (Interrupted, query time-out) if stopped.
	void Check() const;
	datazoo::http::Canceller Canceller() const;
	//! Sleeps; throws like Check().
	void Wait(std::chrono::milliseconds time) const;
	//! One entry in DuckDB's HTTP log.
	void Log(const datazoo::http::Request &request, const datazoo::http::Attempt &attempt) const;

private:
	weak_ptr<ClientContext> context;
	bool stoppable = true;
	datazoo::http::TimePoint deadline = datazoo::http::TimePoint::max();
};

} // namespace gdrive
} // namespace duckdb
