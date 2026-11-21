#include "notificationlistener.h"
#include "nmclient.h" // readOneMessage() - shared wire-format helper

#include <chrono>
#include <cstring>

#include <sys/select.h>
#include <unistd.h>

using json = nlohmann::json;

bool NotificationListener::listenOn(const std::string& path)
{
    path_ = path;
    unlink(path.c_str());
    // 4: room for nmdaemon's own SUBSCRIBE-time test-connect plus the real
    // notification.
    return acc_.open(sockpp::unix_address(path), 4);
}

std::optional<json> NotificationListener::waitForOne(int timeoutSec)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
    while(true)
    {
        auto remaining = deadline - std::chrono::steady_clock::now();
        if(remaining <= std::chrono::milliseconds(0))
            return std::nullopt;

        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(acc_.handle(), &fds);
        auto remainingUs = std::chrono::duration_cast<std::chrono::microseconds>(remaining).count();
        struct timeval tv { static_cast<time_t>(remainingUs / 1000000), static_cast<suseconds_t>(remainingUs % 1000000) };
        if(select(acc_.handle() + 1, &fds, nullptr, nullptr, &tv) <= 0)
            return std::nullopt;

        auto conn = acc_.accept();
        if(!conn.is_open())
            continue; // spurious wakeup - retry within whatever budget remains

        conn.read_timeout(std::chrono::seconds(2)); // data, if any, should already be in flight once accepted
        auto msg = readOneMessage(conn);
        conn.close();
        if(msg)
            return msg;
        // Empty/unparseable connection (nmdaemon's own SUBSCRIBE validation
        // test-connect, most likely) - keep waiting.
    }
}

NotificationListener::~NotificationListener()
{
    acc_.close();
    if(!path_.empty())
        unlink(path_.c_str());
}
