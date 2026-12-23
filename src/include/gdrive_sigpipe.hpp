// A connection that broke must not end the process. OpenSSL writes without MSG_NOSIGNAL (the request, close_notify),
// so a write to a connection that is gone raises SIGPIPE, which ends every program that does not ignore it: the DuckDB
// CLI, for one. No process-wide handler is installed: the process is the user's.
//
// Include after "httplib.hpp".
#pragma once

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <pthread.h>
#include <sys/socket.h>
#endif

namespace duckdb {
namespace gdrive {

//! Holds SIGPIPE back in this thread. Declare it before the client, so that it is still there when the client's
//! destructor writes. A signal that was already waiting stays. macOS sends the signal to the whole process, whatever a
//! thread blocks: there NoSigpipeSocket tells the sockets to raise none. Windows has no SIGPIPE.
class HoldSigpipe {
public:
#ifdef _WIN32
	HoldSigpipe() = default;
#else
	HoldSigpipe() {
		sigset_t waiting;
		sigemptyset(&waiting);
		sigpending(&waiting);
		was_waiting = sigismember(&waiting, SIGPIPE) == 1;
		sigemptyset(&sigpipe);
		sigaddset(&sigpipe, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &sigpipe, &before);
	}
	~HoldSigpipe() {
		const auto saved_errno = errno;
		sigset_t waiting;
		sigemptyset(&waiting);
		sigpending(&waiting);
		if (!was_waiting && sigismember(&waiting, SIGPIPE) == 1) {
			int which;
			sigwait(&sigpipe, &which); // ours: taken out before the mask is as it was
		}
		pthread_sigmask(SIG_SETMASK, &before, nullptr);
		errno = saved_errno;
	}

private:
	sigset_t sigpipe, before;
	bool was_waiting;
#endif
	HoldSigpipe(const HoldSigpipe &) = delete;
	HoldSigpipe &operator=(const HoldSigpipe &) = delete;
};

//! For every client, before its first request.
template <class CLIENT>
void NoSigpipeSocket(CLIENT &client) {
#ifdef SO_NOSIGPIPE
	client.set_socket_options([](int sock) {
		int on = 1;
		::setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
	});
#else
	(void)client;
#endif
}

//! Deleter for a connection that is kept. It may be broken by the time it is closed (thread or process exit), and
//! httplib ends a TLS session by writing and then waiting for the peer: with the read side shut, there is nothing to
//! wait for.
struct CloseConnection {
	template <class CLIENT>
	void operator()(CLIENT *client) const {
		HoldSigpipe hold;
		if (client->is_socket_open()) {
#ifdef _WIN32
			::shutdown(client->socket(), SD_RECEIVE);
#else
			::shutdown(client->socket(), SHUT_RD);
#endif
		}
		delete client;
	}
};

} // namespace gdrive
} // namespace duckdb
