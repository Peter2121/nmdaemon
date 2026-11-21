#ifndef NMCLIENT_H
#define NMCLIENT_H

// Thin socket client for nmdaemon's own UNIX-domain command protocol: one
// request, one fixed NM_MAXBUF-sized zero-padded response, with the same
// connection reused across many requests (see nmdaemon.cpp's sock_receiver
// loop). Not nmtest-specific - usable by any tool that needs to talk to a
// running nmdaemon, which is why this lives in its own file rather than
// inside nmtest.cpp.

#include "json.hpp"
#include "sockpp/unix_connector.h"

#include <csignal>
#include <optional>
#include <string>

// Matches NmDaemon::NM_MAXBUF (nmdaemon.h) - the fixed size of every command
// response and one-shot notification delivery on this wire protocol.
inline constexpr size_t NM_MAXBUF = 8192;

// Reads exactly one fixed NM_MAXBUF-sized, zero-padded message off a
// connected stream socket. A single read() is not guaranteed to return the
// whole message at once on a UNIX domain stream socket, so this keeps
// reading until the full NM_MAXBUF has been consumed - deliberately NOT
// stopping early at the first NUL byte: a short read can land exactly on a
// NUL inside the padding, and stopping there leaves the rest of that same
// message's padding bytes sitting unread in the kernel buffer, which the
// *next* call would then read first and misinterpret as an (empty) message
// - desyncing every response after that one. Shared by NmClient and
// NotificationListener, since both read this same wire shape.
std::optional<nlohmann::json> readOneMessage(sockpp::stream_socket& sock);

class NmClient
{
public:
    // retries/retryDelaySec: how many times to retry connecting, and how
    // long to sleep between attempts - nmdaemon is expected to be started
    // separately, so the caller typically polls for a few seconds/minutes
    // until it comes up. interruptFlag, if non-null, is checked between
    // attempts so a caller handling SIGINT/SIGTERM via a signal handler
    // setting that flag can abort the retry loop early instead of waiting
    // out every remaining attempt.
    bool connectTo(const std::string& sockPath, int retries, int retryDelaySec,
                   const volatile sig_atomic_t* interruptFlag = nullptr);

    void disconnect();
    bool isConnected() const;

    // One request, one response.
    std::optional<nlohmann::json> send(const nlohmann::json& request);

private:
    sockpp::unix_connector conn_;
};

#endif // NMCLIENT_H
