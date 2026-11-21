#include "nmclient.h"

#include <array>
#include <thread>
#include <chrono>

using json = nlohmann::json;

std::optional<json> readOneMessage(sockpp::stream_socket& sock)
{
    std::array<char, NM_MAXBUF> buf;
    buf.fill(0);
    // Best-effort read of the full fixed size - returns less than buf.size()
    // on error/EOF partway through, which the caller below still attempts
    // to parse (the daemon's own writes are always a full NM_MAXBUF, so a
    // short result here only happens on a genuinely broken connection).
    ssize_t n = sock.read_n(buf.data(), buf.size());
    if(n <= 0)
        return std::nullopt; // timeout, error, or peer closed before any byte arrived
    try
    {
        return json::parse(std::string(buf.data()));
    }
    catch(std::exception&)
    {
        return std::nullopt;
    }
}

bool NmClient::connectTo(const std::string& sockPath, int retries, int retryDelaySec,
                          const volatile sig_atomic_t* interruptFlag)
{
    for(int attempt = 0; attempt <= retries; attempt++)
    {
        if(interruptFlag != nullptr && *interruptFlag)
            return false;
        if(conn_.connect(sockpp::unix_address(sockPath)))
        {
            // Generous: the daemon's own dispatch loop polls every ~0.5-1s.
            conn_.read_timeout(std::chrono::seconds(5));
            return true;
        }
        std::this_thread::sleep_for(std::chrono::seconds(retryDelaySec));
    }
    return false;
}

void NmClient::disconnect()
{
    if(conn_.is_open())
        conn_.close();
}

bool NmClient::isConnected() const
{
    return conn_.is_open();
}

std::optional<json> NmClient::send(const json& request)
{
    if(!conn_.is_open())
        return std::nullopt;
    std::string req = request.dump();
    if(conn_.write_n(req.c_str(), req.size()) < 0)
        return std::nullopt;
    return readOneMessage(conn_);
}
