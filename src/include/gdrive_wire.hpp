#pragma once

#include "datazoo/http/exchange.hpp"
#include "datazoo/http/governor.hpp"
#include "datazoo/http/redactor.hpp"
#include "datazoo/oauth2/token_store.hpp"

#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr.hpp"

#include <chrono>
#include <memory>
#include <string>

namespace duckdb {

class ClientContext;
class DatabaseInstance;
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

	//! `login`: whose requests they are, also those for its tokens. A quota is
	//! the user's, so one login being told to slow down does not hold back
	//! another.
	datazoo::http::ExchangeParts PartsFor(const datazoo::http::Origin &origin, const std::string &login);

	datazoo::oauth2::TokenStore tokens;
	datazoo::http::Redactor redactor;

private:
	GDriveWire();

	std::unique_ptr<datazoo::http::Transport> transport;
	datazoo::http::ConnectionPool pool;
	datazoo::http::Governors governors;
};

//! The query a request is made for: what stops it, and whose log it goes to.
//! Holds both weakly, because file handles keep one.
class GDriveQuery {
public:
	//! The statement that runs now.
	explicit GDriveQuery(optional_ptr<FileOpener> opener = nullptr);
	//! For a file handle that is opened. The file of an attached database belongs
	//! to no query: other connections read it, long after the ATTACH. Nothing
	//! stops it, and the database logs its requests.
	GDriveQuery(optional_ptr<FileOpener> opener, FileOpenFlags flags);

	//! For what must be finished once it has begun, or tidied up after a failure:
	//! DuckDB marks a query as interrupted by Ctrl-C and also by any error. The
	//! requests go on until Google has said nothing for 30 seconds since then,
	//! counted for the whole query, so that a hundred files do not take a hundred
	//! times as long.
	GDriveQuery ToTheEnd() const;

	//! A file is about to appear in Drive under this path.
	void Publishes(const std::string &path) const;
	//! Did this query publish the path, or may it have?
	bool Published(const std::string &path) const;

	//! For the cancel of an upload: a file handle sends it while the query that
	//! wrote is already marked as interrupted. It must go out all the same, but
	//! end after `time`.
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
	weak_ptr<DatabaseInstance> db;
	bool stoppable = true;
	bool to_the_end = false;
	datazoo::http::TimePoint deadline = datazoo::http::TimePoint::max();
};

} // namespace gdrive
} // namespace duckdb
