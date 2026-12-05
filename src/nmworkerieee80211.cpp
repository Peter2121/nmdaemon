#include "nmworkerieee80211.h"

namespace
{
    std::string macToString(const uint8_t mac[6])
    {
        char buf[18];
        snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return buf;
    }

    std::string cacEventName(uint8_t type)
    {
        switch(type)
        {
            case 0:  return JSON_DATA_CAC_START;
            case 1:  return JSON_DATA_CAC_STOP;
            case 2:  return JSON_DATA_CAC_RADAR;
            case 3:  return JSON_DATA_CAC_EXPIRE;
            default: return "UNKNOWN(" + std::to_string(type) + ")";
        }
    }
}

NmWorkerIeee80211::NmWorkerIeee80211() :
    routeMonitor("WIFI", [this](const char* buf, size_t n)
    {
        // Serializes against NmDaemon::dispatcher()'s own worker->execCmd()
        // call - see g_dispatch_mutex's comment in nmworkerbase.h.
        std::lock_guard<std::mutex> lk(g_dispatch_mutex);
        if(!hasSubscribers())
            return;
        NmCmd cmd;
        json data;
        if(decodeIeee80211Event(buf, n, cmd, data))
            publishEvent(cmd, data);
    })
{
    ChanInfo = nullptr;
    HtConf = 0;
}

NmWorkerIeee80211::~NmWorkerIeee80211()
{
    if(ChanInfo != nullptr)
        free(ChanInfo);
}

NmScope NmWorkerIeee80211::getScope()
{
    return NmScope::WIFI;
}

json NmWorkerIeee80211::execCmd(NmCommandData* pcmd)
{
    switch (pcmd->getCommand().cmd)
    {
        case NmCmd::WIFI_SCAN :
            return execCmdScan(pcmd);
        case NmCmd::WIFI_SCAN_RESULTS :
            return execCmdScanResults(pcmd);
        case NmCmd::WIFI_STATUS :
            return execCmdStatus(pcmd);
        case NmCmd::SUBSCRIBE :
            return execCmdSubscribe(pcmd);
        case NmCmd::UNSUBSCRIBE :
            return execCmdUnsubscribe(pcmd);
        default :
            return { { JSON_PARAM_RESULT, JSON_PARAM_ERR }, {JSON_PARAM_ERR, JSON_DATA_ERR_INVALID_COMMAND} };
    }
}

bool NmWorkerIeee80211::decodeIeee80211Event(const char* buf, size_t n, NmCmd& outCmd, json& outData)
{
    if(n < sizeof(struct if_announcemsghdr))
        return false;

    const auto* ifan = reinterpret_cast<const struct if_announcemsghdr*>(buf);
    if(ifan->ifan_type != RTM_IEEE80211)
        return false;

    NmCmd cmd;
    switch(ifan->ifan_what)
    {
        case RTM_IEEE80211_ASSOC:    cmd = NmCmd::WIFI_STA_ASSOC; break;
        case RTM_IEEE80211_REASSOC:  cmd = NmCmd::WIFI_STA_REASSOC; break;
        case RTM_IEEE80211_DISASSOC: cmd = NmCmd::WIFI_STA_DISASSOC; break;
        case RTM_IEEE80211_JOIN:     cmd = NmCmd::WIFI_STA_JOIN; break;
        case RTM_IEEE80211_REJOIN:   cmd = NmCmd::WIFI_STA_REJOIN; break;
        case RTM_IEEE80211_LEAVE:    cmd = NmCmd::WIFI_STA_LEAVE; break;
        case RTM_IEEE80211_SCAN:     cmd = NmCmd::WIFI_SCAN_DONE; break;
        case RTM_IEEE80211_REPLAY:   cmd = NmCmd::WIFI_REPLAY_FAILURE; break;
        case RTM_IEEE80211_MICHAEL:  cmd = NmCmd::WIFI_MICHAEL_FAILURE; break;
        case RTM_IEEE80211_WDS:      cmd = NmCmd::WIFI_WDS_DISCOVER; break;
        case RTM_IEEE80211_CSA:      cmd = NmCmd::WIFI_CSA; break;
        case RTM_IEEE80211_RADAR:    cmd = NmCmd::WIFI_RADAR; break;
        case RTM_IEEE80211_CAC:      cmd = NmCmd::WIFI_CAC; break;
        case RTM_IEEE80211_DEAUTH:   cmd = NmCmd::WIFI_STA_DEAUTH; break;
        case RTM_IEEE80211_AUTH:     cmd = NmCmd::WIFI_STA_AUTH; break;
        case RTM_IEEE80211_COUNTRY:  cmd = NmCmd::WIFI_COUNTRY; break;
        case RTM_IEEE80211_RADIO:    cmd = NmCmd::WIFI_RADIO; break;
        default:
            return false; // unrecognized sub-event, nothing to publish
    }

    const char* payload = buf + sizeof(struct if_announcemsghdr);
    size_t payloadLen = n - sizeof(struct if_announcemsghdr);

    json data;
    data[JSON_PARAM_IF_NAME] = std::string(ifan->ifan_name);

    switch(ifan->ifan_what)
    {
        case RTM_IEEE80211_ASSOC:
        case RTM_IEEE80211_REASSOC:
        case RTM_IEEE80211_JOIN:
        case RTM_IEEE80211_REJOIN:
        case RTM_IEEE80211_LEAVE:
        case RTM_IEEE80211_WDS:
        case RTM_IEEE80211_DEAUTH:
        case RTM_IEEE80211_AUTH:
        {
            // ieee80211_join_event/leave_event/wds_event/auth_event/
            // deauth_event are all the same {iev_addr[6]} layout -
            // notify_macaddr() in the kernel builds every one of them
            // identically regardless of which named struct is declared.
            if(payloadLen < sizeof(struct ieee80211_join_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_join_event*>(payload);
            data[JSON_PARAM_LINK_ADDR] = macToString(iev->iev_addr);
            break;
        }
        case RTM_IEEE80211_DISASSOC:
        case RTM_IEEE80211_SCAN:
            // No payload for these two.
            break;
        case RTM_IEEE80211_REPLAY:
        {
            if(payloadLen < sizeof(struct ieee80211_replay_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_replay_event*>(payload);
            data[JSON_PARAM_SRC_ADDR] = macToString(iev->iev_src);
            data[JSON_PARAM_DST_ADDR] = macToString(iev->iev_dst);
            data[JSON_PARAM_CIPHER] = iev->iev_cipher;
            data[JSON_PARAM_KEY_INDEX] = iev->iev_keyix;
            data[JSON_PARAM_KEY_RSC] = iev->iev_keyrsc;
            data[JSON_PARAM_FRAME_RSC] = iev->iev_rsc;
            break;
        }
        case RTM_IEEE80211_MICHAEL:
        {
            if(payloadLen < sizeof(struct ieee80211_michael_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_michael_event*>(payload);
            data[JSON_PARAM_SRC_ADDR] = macToString(iev->iev_src);
            data[JSON_PARAM_DST_ADDR] = macToString(iev->iev_dst);
            data[JSON_PARAM_CIPHER] = iev->iev_cipher;
            data[JSON_PARAM_KEY_INDEX] = iev->iev_keyix;
            break;
        }
        case RTM_IEEE80211_CSA:
        {
            if(payloadLen < sizeof(struct ieee80211_csa_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_csa_event*>(payload);
            data[JSON_PARAM_CHAN_FLAGS] = iev->iev_flags;
            data[JSON_PARAM_FREQUENCY] = iev->iev_freq;
            data[JSON_PARAM_CHANNEL] = iev->iev_ieee;
            data[JSON_PARAM_MODE] = iev->iev_mode;
            data[JSON_PARAM_COUNT] = iev->iev_count;
            break;
        }
        case RTM_IEEE80211_RADAR:
        {
            if(payloadLen < sizeof(struct ieee80211_radar_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_radar_event*>(payload);
            data[JSON_PARAM_CHAN_FLAGS] = iev->iev_flags;
            data[JSON_PARAM_FREQUENCY] = iev->iev_freq;
            data[JSON_PARAM_CHANNEL] = iev->iev_ieee;
            break;
        }
        case RTM_IEEE80211_CAC:
        {
            if(payloadLen < sizeof(struct ieee80211_cac_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_cac_event*>(payload);
            data[JSON_PARAM_CHAN_FLAGS] = iev->iev_flags;
            data[JSON_PARAM_FREQUENCY] = iev->iev_freq;
            data[JSON_PARAM_CHANNEL] = iev->iev_ieee;
            data[JSON_PARAM_CAC_TYPE] = cacEventName(iev->iev_type);
            break;
        }
        case RTM_IEEE80211_COUNTRY:
        {
            if(payloadLen < sizeof(struct ieee80211_country_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_country_event*>(payload);
            data[JSON_PARAM_LINK_ADDR] = macToString(iev->iev_addr);
            data[JSON_PARAM_COUNTRY_CODE] = std::string(reinterpret_cast<const char*>(iev->iev_cc), 2);
            break;
        }
        case RTM_IEEE80211_RADIO:
        {
            if(payloadLen < sizeof(struct ieee80211_radio_event))
                return false;
            const auto* iev = reinterpret_cast<const struct ieee80211_radio_event*>(payload);
            data[JSON_PARAM_RADIO_STATE] = iev->iev_state ? JSON_PARAM_ON : JSON_PARAM_OFF;
            break;
        }
    }

    outCmd = cmd;
    outData = data;
    return true;
}

bool NmWorkerIeee80211::isValidCmd(NmCommandData* pcmd)
{
    if( pcmd->getCommand().scope != getScope() )
        return false;

    for(auto cm : Cmds)
    {
        if ( cm.cmd == pcmd->getCommand().cmd )
            return true;
    }

    return false;
}

// ifconfig code is used here
json NmWorkerIeee80211::execCmdScan(NmCommandData* pcmd)
{
    struct ieee80211_scan_req sr;
    struct ieee80211req ireq;
    int i=0;
    const int IMAX=200;
//    int sroute;
    std::string ifname;
    json cmd_json = {};
    const short BUFSIZE = 2048;
//    char buf[2048];
    struct if_announcemsghdr *ifan;
    struct rt_msghdr *rtm;
    struct timeval tv;
    tv.tv_sec = READ_TIMEOUT;
    tv.tv_usec = 0;

    try {
        cmd_json = pcmd->getJsonData();
        ifname = cmd_json[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdScan - cannot get ifname";
        return JSON_RESULT_ERR;
    }

    std::unique_ptr<char[]> buf = std::make_unique<char[]>(BUFSIZE);
    sockpp::socket sock = sockpp::socket::create(PF_ROUTE, SOCK_RAW);
    // TODO: use sockpp method of setting the options
    setsockopt(sock.handle(), SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);
    setsockopt(sock.handle(), SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof tv);
//    sroute = socket(PF_ROUTE, SOCK_RAW, 0);
//    if (sroute < 0) {
//        perror("socket(PF_ROUTE,SOCK_RAW)");
//        return;
//    }
    memset(buf.get(), 0, BUFSIZE);
    memset(&ireq, 0, sizeof(ireq));
    strlcpy(ireq.i_name, ifname.c_str(), sizeof(ireq.i_name));
    ireq.i_type = IEEE80211_IOC_SCAN_REQ;

    memset(&sr, 0, sizeof(sr));
    sr.sr_flags = IEEE80211_IOC_SCAN_ACTIVE
    //        | IEEE80211_IOC_SCAN_BGSCAN
            | IEEE80211_IOC_SCAN_NOPICK
            | IEEE80211_IOC_SCAN_ONCE;
    sr.sr_duration = IEEE80211_IOC_SCAN_FOREVER;
    sr.sr_nssid = 0;

    ireq.i_data = &sr;
    ireq.i_len = sizeof(sr);

    if (ioctl(sock.handle(), SIOCS80211, &ireq) == 0)
    {
        do {
            if (read(sock.handle(), buf.get(), BUFSIZE) < 0)
            {
                // D2 fix: a read failure here is most commonly the 5s
                // SO_RCVTIMEO (READ_TIMEOUT) firing because no scan-done
                // message arrived in time - the documented "scan request
                // failed" case, so fall back to the previous scan results
                // like the ioctl-refused branch below does, instead of
                // JSON_RESULT_ERR.
                LOG_S(ERROR) << "Error in execCmdScan - cannot read from PF_ROUTE socket";
                LOG_S(WARNING) << "SCAN_RESULTS will be returned";
                sock.close();
                return execCmdScanResults(pcmd);
            }
            rtm = (struct rt_msghdr *) buf.get();
            if (rtm->rtm_version != RTM_VERSION)
            {
                LOG_S(ERROR) << "Error in execCmdScan: RTM version mismatch, expected " << RTM_VERSION << " got " << rtm->rtm_version;
                sock.close();
                return JSON_RESULT_ERR;
            }
            ifan = (struct if_announcemsghdr *) rtm;
            i++;
        } while ((rtm->rtm_type != RTM_IEEE80211 || ifan->ifan_what != RTM_IEEE80211_SCAN || ifname != ifan->ifan_name) && i<=IMAX);
        if(i>IMAX)
        {
            LOG_S(ERROR) << "Timeout waiting for response from PF_ROUTE socket";
            LOG_S(WARNING) << "SCAN_RESULTS will be returned";
        }
    }
    else
    {
        LOG_S(ERROR) << "ioctl error in execCmdScan - scan request refused";
        LOG_S(WARNING) << "SCAN_RESULTS will be returned";
        sock.close();
        return execCmdScanResults(pcmd);
    }
    sock.close();
    return execCmdScanResults(pcmd);
}

// ifconfig code is used here
json NmWorkerIeee80211::execCmdScanResults(NmCommandData* pcmd)
{
    constexpr int BUFSIZE = 24*1024;
    std::string ifname;
    char ssid[IEEE80211_NWID_LEN+1];
    const uint8_t *cp;
    int len;
    int idlen;
    json cmd_json = {};
    json ret_list = {};
    json ret_data = {};
    json net = {};
    std::vector<json> vect_nets;

    std::unique_ptr<uint8_t[]> buf = std::make_unique<uint8_t[]>(BUFSIZE);

    try {
        cmd_json = pcmd->getJsonData();
        ifname = cmd_json[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdScanResults - cannot get ifname";
        return JSON_RESULT_ERR;
    }

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);

    // The kernel can post the scan-complete event slightly before the driver has
    // finished committing results into the queryable cache.
    // We need to retry a few times before giving up.
    short retry = 0;
    for(;;)
    {
        if (lib80211_get80211len(sock.handle(), ifname.c_str(), IEEE80211_IOC_SCAN_RESULTS, (void*)&buf[0], sizeof(uint8_t[BUFSIZE]), &len) < 0)
        {
            LOG_S(ERROR) << "Error in execCmdScanResults: unable to get network scan results";
            sock.close();
            return JSON_RESULT_ERR;
        }
        if (len >= (int)sizeof(struct ieee80211req_scan_result))
            break;
        if (retry >= SCAN_RESULTS_MAX_RETRIES)
        {
            LOG_S(ERROR) << "Error in execCmdScanResults: incorrect data received from lib80211 for interface " << ifname;
            LOG_S(ERROR) << "Read by lib80211_get80211len: " << len << " bytes, expected: " << (int)sizeof(struct ieee80211req_scan_result) << " bytes";
            LOG_S(ERROR) << "Too many retries (" << retry << ") to get scan results in execCmdScanResults";
            sock.close();
            return JSON_RESULT_ERR;
        }
        retry++;
        LOG_S(WARNING) << "execCmdScanResults: got " << len << " bytes (attempt " << retry << "/" << SCAN_RESULTS_MAX_RETRIES << ") for interface " << ifname << ", retrying";
        std::this_thread::sleep_for(SCAN_RESULTS_RETRY_DELAY);
    }

    if(!getChanInfo(sock.handle(), ifname))
    {
        LOG_S(ERROR) << "Error in execCmdScanResults: unable to get channels information";
    }

    IfMr = Tool::getMediaState(ifname);
    if(IfMr==nullptr)
    {
        LOG_S(ERROR) << "Error in execCmdScanResults: cannot get media state";
    }

    if (lib80211_get80211val(sock.handle(), ifname.c_str(), IEEE80211_IOC_HTCONF, &HtConf) < 0)
    {
        LOG_S(ERROR) << "Error in execCmdScanResults: unable to get HtConf";
    }

    cp = (uint8_t*)&buf[0];
    do {
        const struct ieee80211req_scan_result *sr;
        const uint8_t *vp, *idp;
        int len_ssid;

        sr = (const struct ieee80211req_scan_result *) cp;
        vp = cp + sr->isr_ie_off;
        if (sr->isr_meshid_len) {
            idp = vp + sr->isr_ssid_len;
            idlen = sr->isr_meshid_len;
        } else {
            idp = vp;
            idlen = sr->isr_ssid_len;
        }
/*
        printf("%-*.*s  %s  %3d  %3dM %4d:%-4d %4d %-4.4s"
            , IEEE80211_NWID_LEN
              , len_ssid
              , ssid
            , ether_ntoa((const struct ether_addr *) sr->isr_bssid)
            , ieee80211_mhz2ieee(sr->isr_freq, sr->isr_flags)
            , getmaxrate(sr->isr_rates, sr->isr_nrates)
            , (sr->isr_rssi/2)+sr->isr_noise, sr->isr_noise
            , sr->isr_intval
            , getcaps(sr->isr_capinfo)
        );
        printies(vp + sr->isr_ssid_len + sr->isr_meshid_len, sr->isr_ie_len, 24);
*/
        memset(ssid, 0, sizeof(ssid));
        len_ssid = copyEssid(ssid, IEEE80211_NWID_LEN, idp, idlen);
        if(len_ssid>0)
            net[JSON_PARAM_SSID] = ssid;
        else
            net[JSON_PARAM_SSID] = "";
        net[JSON_PARAM_BSSID] = ether_ntoa((const struct ether_addr *) sr->isr_bssid);
        Chan = std::make_unique<struct ieee80211_channel>();
        if(mapFreq(Chan.get(), sr->isr_freq, sr->isr_flags))
        {
            net[JSON_PARAM_CHANNEL] = Chan->ic_ieee;
        }
        net[JSON_PARAM_MAX_RATE] = getMaxRate(sr->isr_rates, sr->isr_nrates);
        net[JSON_PARAM_SIGNAL] = (sr->isr_rssi/2)+sr->isr_noise;
        net[JSON_PARAM_NOISE] = sr->isr_noise;
        net[JSON_PARAM_CAPS] = getCaps(sr->isr_capinfo);
        net[JSON_PARAM_IES] =  getIEs(vp + sr->isr_ssid_len + sr->isr_meshid_len, sr->isr_ie_len);
        cp += sr->isr_len;
        len -= sr->isr_len;
        vect_nets.push_back(net);
    } while (len >= (int)sizeof(struct ieee80211req_scan_result));

    sock.close();
    ret_data[JSON_PARAM_NETWORKS] = vect_nets;
    ret_list[JSON_PARAM_DATA] = ret_data;
    ret_list[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
    return ret_list;;
}

// ifconfig code is used here
int NmWorkerIeee80211::copyEssid(char ssbuf[], size_t bufsize, const u_int8_t *essid, size_t essid_len)
{
    const u_int8_t *p;
    size_t maxlen;
    u_int i;

    if (essid_len > bufsize)
        maxlen = bufsize;
    else
        maxlen = essid_len;
    /* determine printable or not */
    for (i = 0, p = essid; i < maxlen; i++, p++) {
        if (*p < ' ' || *p > 0x7e)
            break;
    }
    if (i != maxlen) {		/* not printable, print as hex */
        if (bufsize < 3)
            return 0;
        strlcpy(ssbuf, "0x", bufsize);
        bufsize -= 2;
        p = essid;
        for (i = 0; i < maxlen && bufsize >= 2; i++) {
            sprintf(&ssbuf[2+2*i], "%02x", p[i]);
            bufsize -= 2;
        }
        if (i != essid_len)
            memcpy(&ssbuf[2+2*i-3], "...", 3);
    } else {			/* printable, truncate as needed */
        memcpy(ssbuf, essid, maxlen);
        if (maxlen != essid_len)
            memcpy(&ssbuf[maxlen-3], "...", 3);
    }
    return maxlen;
}

// ifconfig code is used here
bool NmWorkerIeee80211::mapFreq(struct ieee80211_channel *chan, int freq, unsigned int flags)
{
    u_int i;
    for (i = 0; i < ChanInfo->ic_nchans; i++) {
        const struct ieee80211_channel *c = &ChanInfo->ic_chans[i];

        if (c->ic_freq == freq && (c->ic_flags & flags) == flags) {
            if (flags == 0) {
                /* when ambiguous promote to ``best'' */
                c = &ChanInfo->ic_chans[promoteChan(i)];
            }
            *chan = *c;
            return true;
        }
    }
    return false;
}

// ifconfig code is used here
int NmWorkerIeee80211::promoteChan(unsigned int i)
{
    /*
     * Query the current mode of the interface in case it's
     * constrained (e.g. to 11a).  We must do this carefully
     * as there may be a pending ifmedia request in which case
     * asking the kernel will give us the wrong answer.  This
     * is an unfortunate side-effect of the way ifconfig is
     * structure for modularity (yech).
     *
     * NB: ifmr is actually setup in getchaninfo (above); we
     *     assume it's called coincident with to this call so
     *     we have a ``current setting''; otherwise we must pass
     *     the socket descriptor down to here so we can make
     *     the ifmedia_getstate call ourselves.
     */
    int chanmode = IfMr.get() != nullptr ? IFM_MODE(IfMr->ifm_current) : IFM_AUTO;

    /* when ambiguous promote to ``best'' */
    /* NB: we abitrarily pick HT40+ over HT40- */
    if (chanmode != IFM_IEEE80211_11B)
        i = canPromote(i, IEEE80211_CHAN_B, IEEE80211_CHAN_G);
    if (chanmode != IFM_IEEE80211_11G && (HtConf & 1)) {
        i = canPromote(i, IEEE80211_CHAN_G,
            IEEE80211_CHAN_G | IEEE80211_CHAN_HT20);
        if (HtConf & 2) {
            i = canPromote(i, IEEE80211_CHAN_G,
                IEEE80211_CHAN_G | IEEE80211_CHAN_HT40D);
            i = canPromote(i, IEEE80211_CHAN_G,
                IEEE80211_CHAN_G | IEEE80211_CHAN_HT40U);
        }
    }
    if (chanmode != IFM_IEEE80211_11A && (HtConf & 1)) {
        i = canPromote(i, IEEE80211_CHAN_A,
            IEEE80211_CHAN_A | IEEE80211_CHAN_HT20);
        if (HtConf & 2) {
            i = canPromote(i, IEEE80211_CHAN_A,
                IEEE80211_CHAN_A | IEEE80211_CHAN_HT40D);
            i = canPromote(i, IEEE80211_CHAN_A,
                IEEE80211_CHAN_A | IEEE80211_CHAN_HT40U);
        }
    }
    return i;
}

// ifconfig code is used here
int NmWorkerIeee80211::canPromote(unsigned int i, unsigned int from, unsigned int to)
{
    const struct ieee80211_channel *fc = &ChanInfo->ic_chans[i];
    u_int j;

    if ((fc->ic_flags & from) != from)
        return i;
    /* NB: quick check exploiting ordering of chans w/ same frequency */
    if (i+1 < ChanInfo->ic_nchans &&
        ChanInfo->ic_chans[i+1].ic_freq == fc->ic_freq &&
        (ChanInfo->ic_chans[i+1].ic_flags & to) == to)
        return i+1;
    /* brute force search in case channel list is not ordered */
    for (j = 0; j < ChanInfo->ic_nchans; j++) {
        const struct ieee80211_channel *tc = &ChanInfo->ic_chans[j];
        if (j != i &&
            tc->ic_freq == fc->ic_freq && (tc->ic_flags & to) == to)
        return j;
    }
    return i;
}

// ifconfig code is used here
bool NmWorkerIeee80211::getChanInfo(int s, std::string ifname)
{
    if (ChanInfo != nullptr)
    {
        free(ChanInfo);
    }
    ChanInfo = (struct ieee80211req_chaninfo *)malloc(IEEE80211_CHANINFO_SIZE(MAXCHAN));
    if (ChanInfo == nullptr)
    {
        LOG_S(ERROR) << "Error in getChanInfo: cannot allocate memory";
        return false;
    }
    if (lib80211_get80211(s, ifname.c_str(), IEEE80211_IOC_CHANINFO, ChanInfo, IEEE80211_CHANINFO_SIZE(MAXCHAN)) < 0)
    {
        LOG_S(ERROR) << "Error in getChanInfo: error calling lib80211_get80211 function";
        return false;
    }
//    gethtconf(s);
//    getvhtconf(s);
    return true;
}

// ifconfig code is used here
int NmWorkerIeee80211::getMaxRate(const uint8_t rates[15], uint8_t nrates)
{
    int i, maxrate = -1;

    for (i = 0; i < nrates; i++) {
        int rate = rates[i] & IEEE80211_RATE_VAL;
        if (rate > maxrate)
            maxrate = rate;
    }
    return maxrate / 2;
}

// ifconfig code is used here (ieee80211_status)
json NmWorkerIeee80211::execCmdStatus(NmCommandData* pcmd)
{
    uint8_t zerobssid[IEEE80211_ADDR_LEN];
    struct ieee80211req ireq;
    std::string ifname;
    std::string str_op_mode;
    json cmd_json = {};
    json data_json = {};
    json ret_json = {};
    std::vector<std::string> vect_ssids;
    int len = 0;
    int len_ssid = 0;
    int n_ssid = 0;
    short constexpr DATA_LEN = 32;
    uint8_t data[DATA_LEN];
    char ssid[IEEE80211_NWID_LEN+1];

    try {
        cmd_json = pcmd->getJsonData();
        ifname = cmd_json[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIfStatus - cannot get ifname";
        return JSON_RESULT_ERR;
    }

    memset(zerobssid, 0, sizeof(zerobssid));

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);

    memset(&ireq, 0, sizeof(ireq));
    strlcpy(ireq.i_name, ifname.c_str(), sizeof(ireq.i_name));
    memset(data, 0, sizeof(data));

    ireq.i_type = IEEE80211_IOC_SSID;
    ireq.i_val = -1;
    ireq.i_data = data;
    ireq.i_len = sizeof(data);

    if (ioctl(sock.handle(), SIOCG80211, &ireq) < 0)
    {
        LOG_S(ERROR) << "Error in execCmdIfStatus: cannot get 80211 ssid of interface " << ifname;
        sock.close();
        return JSON_RESULT_ERR;
    }
    len = ireq.i_len;

    IfMr = Tool::getMediaState(ifname);
    if(IfMr==nullptr)
    {
        LOG_S(ERROR) << "Error in execCmdIfStatus: cannot get media state";
        sock.close();
        return JSON_RESULT_ERR;
    }

    memset(&ireq, 0, sizeof(ireq));
    strlcpy(ireq.i_name, ifname.c_str(), sizeof(ireq.i_name));

    if(IfMr->ifm_current & IFM_IEEE80211_MBSS)
    {
        memset(data, 0, sizeof(data));
        str_op_mode = JSON_PARAM_MESHID;
        ireq.i_type = IEEE80211_IOC_MESH_ID;
        ireq.i_val = 0;
        ireq.i_data = data;
        ireq.i_len = sizeof(data);
        if (ioctl(sock.handle(), SIOCG80211, &ireq) < 0)
        {
            LOG_S(ERROR) << "Error in execCmdIfStatus: cannot get 80211 mesh ssid";
            sock.close();
            return JSON_RESULT_ERR;
        }
        len = ireq.i_len;
    }
    else
    {
        str_op_mode = JSON_PARAM_SSID;
        if (lib80211_get80211val(sock.handle(), ifname.c_str(), IEEE80211_IOC_NUMSSIDS, &n_ssid) < 0)
            n_ssid = 0;
//      I don't know why ifconfig supports such strange configuration, but I implement it too
        if(n_ssid>1)
        {
            for (int i = 0; i < n_ssid; i++)
            {
                memset(data, 0, sizeof(data));
                ireq.i_type = IEEE80211_IOC_SSID;
                ireq.i_val = i;
                ireq.i_data = data;
                ireq.i_len = sizeof(data);
                if ( (ioctl(sock.handle(), SIOCG80211, &ireq) >= 0) && (ireq.i_len > 0) )
                {
                    memset(ssid, 0, sizeof(ssid));
                    len_ssid = copyEssid(ssid, IEEE80211_NWID_LEN, data, ireq.i_len);
                    if(len_ssid>0)
                        vect_ssids.push_back(std::string(ssid));
                    else
                        vect_ssids.push_back("");
                }
            }
        }
    }

    if(vect_ssids.empty())
    {
        memset(ssid, 0, sizeof(ssid));
        len_ssid = copyEssid(ssid, IEEE80211_NWID_LEN, data, len);
        if(len_ssid>0)
            data_json[str_op_mode] = std::string(ssid);
        else
            data_json[str_op_mode] = "";
    }
    else
    {
        data_json[str_op_mode] = vect_ssids;
    }

    memset(data, 0, sizeof(data));
    if( ( lib80211_get80211(sock.handle(), ifname.c_str(), IEEE80211_IOC_BSSID, data, IEEE80211_ADDR_LEN) < 0 ) ||
        (memcmp(data, zerobssid, sizeof(zerobssid)) == 0) )
    {
        LOG_S(INFO) << "execCmdIfStatus: cannot get bssid for interface " << ifname << " - disconnected?";
        data_json[JSON_PARAM_BSSID] = "";
    }
    else
    {
        data_json[JSON_PARAM_BSSID] = ether_ntoa((struct ether_addr *)data);
    }

    ret_json[JSON_PARAM_DATA] = data_json;
    ret_json[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;

    return ret_json;
}

// ifconfig code is used here (ifieee80211.c)
std::string NmWorkerIeee80211::getCaps(int capinfo)
{
    std::string caps = "";

    if (capinfo & IEEE80211_CAPINFO_ESS)
        caps += "E";
    if (capinfo & IEEE80211_CAPINFO_IBSS)
        caps += "I";
    if (capinfo & IEEE80211_CAPINFO_CF_POLLABLE)
        caps += "c";
    if (capinfo & IEEE80211_CAPINFO_CF_POLLREQ)
        caps += "C";
    if (capinfo & IEEE80211_CAPINFO_PRIVACY)
        caps += "P";
    if (capinfo & IEEE80211_CAPINFO_SHORT_PREAMBLE)
        caps += "S";
    if (capinfo & IEEE80211_CAPINFO_PBCC)
        caps += "B";
    if (capinfo & IEEE80211_CAPINFO_CHNL_AGILITY)
        caps += "A";
    if (capinfo & IEEE80211_CAPINFO_SHORT_SLOTTIME)
        caps += "s";
    if (capinfo & IEEE80211_CAPINFO_RSN)
        caps += "R";
    if (capinfo & IEEE80211_CAPINFO_DSSSOFDM)
        caps += "D";
    return caps;
}

std::string NmWorkerIeee80211::getIEs(const u_int8_t *vp, int ielen)
{
    std::string ies = "";
    while (ielen > 0) {
        switch (vp[0]) {
            case IEEE80211_ELEMID_VENDOR:
                if (iswpaoui(vp))
                    ies += "WPA ";
                else if ( iswmeinfo(vp) || iswmeparam(vp) )
                    ies += "WME ";
                else if (isatherosoui(vp))
                    ies += "ATH ";
                else if (iswpsoui(vp))
                    ies += "WPS ";
                else if (istdmaoui(vp))
                    ies += "TDMA ";
                break;
            case IEEE80211_ELEMID_RSN:
                ies += "RSN ";
                break;
            case IEEE80211_ELEMID_HTCAP:
                ies += "HTCAP ";
                break;
            case IEEE80211_ELEMID_MESHCONF:
                ies += "MESHCONF ";
                break;
            case IEEE80211_ELEMID_VHT_CAP:
                ies += "VHTCAP ";
                break;
            case IEEE80211_ELEMID_VHT_OPMODE:
                ies += "VHTOPMODE ";
                break;
            case IEEE80211_ELEMID_VHT_PWR_ENV:
                ies += "VHTPWRENV ";
                break;
            case IEEE80211_ELEMID_BSSLOAD:
                ies += "BSSLOAD ";
                break;
            case IEEE80211_ELEMID_APCHANREP:
                ies += "APCHANREP ";
                break;
            default:
                break;
        }
        ielen -= 2+vp[1];
        vp += 2+vp[1];
    }
    ies.erase(ies.find_last_not_of(" ") + 1);
    return ies;
}
