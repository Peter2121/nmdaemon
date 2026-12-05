#include "nmdaemon.h"

std::mutex NmDaemon::work_access;

NmDaemon::NmDaemon(std::vector<NmWorkerBase*> wrks) : req_access(), requests()
{
    running_sock_receiver = false;
    running_dispatcher = false;
    stop_dispatcher = false;
    stop_receiver = false;
    workers = wrks;
}

void NmDaemon::shutdown()
{
    stop_receiver = true;
    stop_dispatcher = true;
    // D8 fix: wake a dispatcher that is waiting on req_cv immediately,
    // instead of it only noticing on its next bounded wait_for timeout.
    req_cv.notify_all();
}

void NmDaemon::sock_receiver(sockpp::unix_socket sockin)
{
    ssize_t nread=0;
    ssize_t nwrite=0;
    char buf[NM_MAXBUF];
    std::string strBuf;
    bool res;

    if(running_sock_receiver == true)
    {
        LOG_S(ERROR) << "Socket receiver is already running";
        return;
    }
    running_sock_receiver = true;
    logPeerCredentials(sockin);

    std::thread dispatch_thread(&NmDaemon::dispatcher, this, sockin.clone());

    while (true)
    {
        memset(buf, 0, sizeof(buf));
        nread = sockin.read(buf, sizeof(buf)-1);
        if(nread <= 0)
            break;
        strBuf = std::string(buf);

        // Strip trailing delimiter/whitespace bytes a client may send
        // as separate framing after the real payload
        static const std::regex trailingWs(R"(\s+$)");
        strBuf = std::regex_replace(strBuf, trailingWs, "");

        if(!strBuf.empty())
        {
            auto replyInvalid = [&](const std::string& logged)
            {
                LOG_S(INFO) << "Received invalid request: " << Tool::hideSecrets(logged);
                json jsResult = { { JSON_PARAM_RESULT, JSON_PARAM_ERR }, { JSON_PARAM_ERR, JSON_DATA_ERR_INVALID_REQUEST } };
                std::string strResult = jsResult.dump();
                strlcpy(buf, strResult.c_str(), sizeof(buf));
                std::lock_guard<std::mutex> lk(sock_access_write);
                LOG_S(INFO) << "Writing to socket: " << (char*)buf;
                nwrite = sockin.write_n(buf, sizeof(buf));
                if(nwrite != (ssize_t)sizeof(buf))
                    LOG_S(WARNING) << "Error writing to socket: wrote " << nwrite << " bytes, expected " << sizeof(buf) << "bytes";
            };

            // D1 fix ("Problem 1"): a client that writes two or more
            // complete, unpadded JSON requests back-to-back with no read in
            // between can have them all land in the same read() call,
            // concatenated with nothing between them. json's own
            // non-strict stream extraction (operator>>) parses exactly one
            // complete top-level value at a time and leaves the stream
            // positioned right after it - no delimiter needed - so loop it
            // instead of treating the whole buffer as a single value.
            std::istringstream iss(strBuf);
            json jreq;
            bool any_extracted = false;
            while(true)
            {
                // nlohmann's own operator>> throws "unexpected end of
                // input" rather than cleanly failing when the stream has
                // nothing left at all (as opposed to some leftover bytes
                // that don't form a complete value) - check for that first
                // so a fully-consumed buffer doesn't get misreported below.
                iss >> std::ws;
                if(iss.eof())
                    break;
                try
                {
                    if(!(iss >> jreq))
                        break;
                }
                catch(std::exception&)
                {
                    // "Problem 2" (deliberately NOT fixed here - see
                    // PROBLEMS.md): this remaining chunk isn't a complete
                    // JSON value. It may be genuinely malformed, or it may
                    // be the start of a request whose rest hasn't arrived
                    // in a later read() yet - nothing here can tell the two
                    // apart without a persistent, variable-length
                    // accumulator buffer carried across reads. Dropped
                    // rather than guessed at.
                    if(any_extracted)
                        LOG_S(WARNING) << "Discarding unparsable trailing bytes after a valid request in the same read()";
                    break;
                }
                any_extracted = true;

                std::string oneReq = jreq.dump();
                NmCommandData* request = nullptr;
                res = false;
                try
                {
                    request = new NmCommandData(oneReq);
                    if(request->isValid())
                    {
                        for(auto worker : workers)
                        {
                            res = worker->isValidCmd(request);
                            if(res) break;
                        }
                    }
                }
                catch(std::exception& e)
                {
                    LOG_S(WARNING) << "Exception parsing request '" << Tool::hideSecrets(oneReq) << "': " << e.what();
                    res = false;
                }

                if(res)
                {
                    LOG_S(INFO) << "Received valid request: " << Tool::hideSecrets(oneReq);
                    {
                        std::lock_guard<std::mutex> lk(req_access);
                        requests.emplace(request);
                    }
                    // D8 fix: wake the dispatcher immediately instead of
                    // leaving it to notice on its next poll.
                    req_cv.notify_one();
                }
                else
                {
                    delete request;
                    replyInvalid(oneReq);
                }
            }

            if(!any_extracted)
                replyInvalid(strBuf);
        }
        // D8 fix: sockin.read() above already blocks until the next
        // request or EOF, so this sleep only added latency, not throttling.
        if(stop_receiver)
            break;
    }
    sockin.close();
    LOG_S(INFO) << "Connection closed";
    stop_dispatcher = true;
    req_cv.notify_all();
    if(dispatch_thread.joinable())
        dispatch_thread.join();
    LOG_S(INFO) << "Receiver stopped";
}

void NmDaemon::dispatcher(sockpp::unix_socket sockout)
{
    json jsonRes;
    std::string strResult;
    char buf[NM_MAXBUF];
    const json jsonInternalErr = { { JSON_PARAM_RESULT, JSON_PARAM_ERR }, { JSON_PARAM_ERR, JSON_DATA_ERR_INTERNAL_ERROR } };

    if(running_dispatcher == true)
    {
        LOG_S(ERROR) << "Dispatcher is already running";
        return;
    }
    running_dispatcher = true;

    while(true)
    {
        NmCommandData* request = nullptr;
        {
            std::unique_lock<std::mutex> lk(req_access);
            // D8 fix: wait for sock_receiver's notify instead of polling
            // every 500ms - the bounded wait_for is just a safety net in
            // case a notify is ever missed, not the normal wakeup path.
            req_cv.wait_for(lk, std::chrono::milliseconds(1000), [this]{ return !requests.empty() || stop_dispatcher.load(); });
            if(!requests.empty())
            {
                request = requests.front();
                requests.pop();
            }
        }
        if(request != nullptr)
        {
            jsonRes = jsonInternalErr;
            try {
                for(auto worker : workers)
                {
                    if(worker->getScope() == request->getCommand().scope)
                    {
                        std::lock_guard<std::mutex> lk(work_access);
                        // Also held by every worker's PfRouteMonitor callback -
                        // without this, a kernel-sourced notification's
                        // background thread can run concurrently with this
                        // very call and race on shared, non-reentrant code
                        // (see g_dispatch_mutex's own comment in nmworkerbase.h).
                        std::lock_guard<std::mutex> lk2(g_dispatch_mutex);
                        LOG_S(INFO) << "Worker choosen: " << magic_enum::enum_name(worker->getScope());
                        jsonRes = worker->execCmd(request);
                        break;
                    }
                }
            }
            catch(std::exception& e)
            {
                LOG_S(ERROR) << "Exception in worker: " << e.what();
                jsonRes = jsonInternalErr;
            }
            delete request;
            strResult = jsonRes.dump();
            LOG_S(INFO) << "Got result from worker: " <<  Tool::hideSecrets(strResult);
            if(strResult.length() >= NM_MAXBUF)
            {
                LOG_S(ERROR) << "No place for result, rebuild with increased NM_MAXBUF value";
                jsonRes = jsonInternalErr;
                strResult = jsonRes.dump();
            }
            memset(&buf, 0, NM_MAXBUF*sizeof(char));
            strlcpy(buf, strResult.c_str(), NM_MAXBUF);
            {
                std::lock_guard<std::mutex> lk(sock_access_write);
                LOG_S(INFO) << "Writing to socket: " << (char*)buf;
                sockout.write_n(buf, NM_MAXBUF*sizeof(char));
            }
        }
        if(stop_dispatcher)
            break;
    }
    LOG_S(INFO) << "Dispatcher stopped";
}

void NmDaemon::logPeerCredentials(const sockpp::unix_socket& sock)
{
    struct xucred xuc;
    socklen_t len = sizeof(xuc);
    memset(&xuc, 0, sizeof(xuc));
    if(getsockopt(sock.handle(), SOL_LOCAL, LOCAL_PEERCRED, &xuc, &len) == 0 && xuc.cr_version == XUCRED_VERSION)
    {
        LOG_S(INFO) << "Connection from uid " << xuc.cr_uid << " gid " << (xuc.cr_ngroups > 0 ? (long)xuc.cr_groups[0] : -1L);
    }
    else
    {
        LOG_S(WARNING) << "Cannot get connected peer credentials: " << strerror(errno);
    }
}