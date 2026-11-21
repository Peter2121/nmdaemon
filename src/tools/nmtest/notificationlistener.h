#ifndef NOTIFICATIONLISTENER_H
#define NOTIFICATIONLISTENER_H

// One-shot subscription notification listener: mirrors nmdaemon's own
// async-delivery model (nmdaemon connects to this socket, writes one fixed
// NM_MAXBUF-sized message, and closes - see nmworkerbase.cpp's
// sendAsyncNotification) - so this just needs to accept once, with a
// bounded overall wait across however many stray connections land first,
// and read what arrives. Not nmtest-specific - usable by any tool that
// needs to receive a SUBSCRIBE notification from a running nmdaemon.

#include "json.hpp"
#include "sockpp/unix_acceptor.h"

#include <optional>
#include <string>

class NotificationListener
{
public:
    bool listenOn(const std::string& path);

    // nmdaemon's own execCmdSubscribe does a synchronous test-connect
    // (connect-then-close, no data) to this socket *before* it even
    // replies to SUBSCRIBE, to validate it's reachable - that connection
    // lands in the accept backlog immediately, well before the real
    // notification does. A single accept()+read() would pick up that
    // empty connection and mistake it for "no notification arrived"
    // instead of waiting for the real one, so this loops: any connection
    // that reads 0 bytes is silently skipped, and the overall wait is
    // bounded by one deadline across every accept() attempt, not restarted
    // per attempt.
    std::optional<nlohmann::json> waitForOne(int timeoutSec);

    ~NotificationListener();

private:
    sockpp::unix_acceptor acc_;
    std::string path_;
};

#endif // NOTIFICATIONLISTENER_H
