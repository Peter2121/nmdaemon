#include "nmworkerif.h"
#include <spawn.h>
#include <sys/wait.h>
#include <stdexcept>
#include <algorithm>
#include <cerrno>
#include <net/if_lagg.h>

extern char **environ;

NmWorkerIf::NmWorkerIf() :
    routeMonitor("INTERFACE", [this](const char* buf, size_t n)
    {
        // Serializes against NmDaemon::dispatcher()'s own worker->execCmd()
        // call - see g_dispatch_mutex's comment in nmworkerbase.h.
        std::lock_guard<std::mutex> lk(g_dispatch_mutex);
        if(!hasSubscribers())
            return;
        NmCmd cmd;
        json data;
        if(decodeInterfaceEvent(buf, n, cmd, data))
            publishEvent(cmd, data);
    })
{
}

NmWorkerIf::~NmWorkerIf()
{
}

bool NmWorkerIf::decodeInterfaceEvent(const char* buf, size_t n, NmCmd& outCmd, json& outData)
{
    if(n < 4)
        return false;

    u_char type = buf[3]; // common header layout: msglen(2) + version(1) + type(1), shared by every routing-socket message family

    switch(type)
    {
        case RTM_IFINFO:
        {
            if(n < sizeof(struct if_msghdr))
                return false;
            const auto* ifm = reinterpret_cast<const struct if_msghdr*>(buf);
            char ifname[IFNAMSIZ] = {0};
            if(ifm->ifm_index == 0 || if_indextoname(ifm->ifm_index, ifname) == nullptr)
                return false;
            // Which field (if any) actually changed is not knowable from
            // this message alone (SIOCSIFMTU, an IFF_UP toggle, and a
            // driver-level link-state bounce all produce the exact same
            // RTM_IFINFO shape) - publish the interface's current full
            // state and let the subscriber diff it against what it already
            // knew, same as every ambiguous case already documented.
            std::vector<json> ifJson = Tool::getIfInfoJson(ifname);
            if(ifJson.empty())
                return false;
            outCmd = NmCmd::IF_INFO_CHANGED;
            outData = ifJson[0];
            return true;
        }
        case RTM_NEWADDR:
        case RTM_DELADDR:
        {
            if(n < sizeof(struct ifa_msghdr))
                return false;
            const auto* ifam = reinterpret_cast<const struct ifa_msghdr*>(buf);
            char ifname[IFNAMSIZ] = {0};
            if(ifam->ifam_index == 0 || if_indextoname(ifam->ifam_index, ifname) == nullptr)
                return false;
            // The interface itself still exists either way (only one of
            // its addresses was added/removed), so this is always a fresh
            // re-fetch - same convention as the command-triggered events.
            std::vector<json> ifJson = Tool::getIfInfoJson(ifname);
            if(ifJson.empty())
                return false;
            outCmd = (type == RTM_NEWADDR) ? NmCmd::IF_ADDR_ADDED : NmCmd::IF_ADDR_REMOVED;
            outData = ifJson[0];
            return true;
        }
        case RTM_IFANNOUNCE:
        {
            if(n < sizeof(struct if_announcemsghdr))
                return false;
            const auto* ifan = reinterpret_cast<const struct if_announcemsghdr*>(buf);
            std::string name(ifan->ifan_name);
            if(ifan->ifan_what == IFAN_ARRIVAL)
            {
                // The interface exists now - full snapshot, same as above.
                std::vector<json> ifJson = Tool::getIfInfoJson(name);
                outCmd = NmCmd::IF_ARRIVED;
                outData = ifJson.empty() ? json{ { JSON_PARAM_IF_NAME, name } } : ifJson[0];
                return true;
            }
            if(ifan->ifan_what == IFAN_DEPARTURE)
            {
                // Nothing left to fetch - echo its identity, same "echo
                // instead of re-query on removal" pattern RT_DEL/WPA_REMOVE
                // already use.
                outCmd = NmCmd::IF_DEPARTED;
                outData = { { JSON_PARAM_IF_NAME, name } };
                return true;
            }
            return false;
        }
        default:
            return false; // route-table, multicast, IEEE80211, etc. - not this worker's concern
    }
}

NmScope NmWorkerIf::getScope()
{
    return NmScope::INTERFACE;
}

json NmWorkerIf::execCmd(NmCommandData* pcmd)
{
    switch (pcmd->getCommand().cmd)
    {
        case NmCmd::IF_EDIT :
            return execCmdIfEdit(pcmd);
        case NmCmd::IF_GET :
            return execCmdIfGet(pcmd);
        case NmCmd::IF_RENAME :
            return execCmdIfRename(pcmd);
        case NmCmd::IP_ADDR_SET :
            return execCmdIpAddrSet(pcmd);
        case NmCmd::IP4_ADDR_GET :
            return execCmdIp4AddrGet(pcmd);
        case NmCmd::IP6_ADDR_GET :
            return execCmdIp6AddrGet(pcmd);
        case NmCmd::MAC_ADDR_GET :
            return execCmdMacAddrGet(pcmd);
        case NmCmd::MAC_ADDR_SET :
            return execCmdMacAddrSet(pcmd);
        case NmCmd::IP_ADDR_ADD :
            return execCmdIpAddrAdd(pcmd);
        case NmCmd::IP_ADDR_REMOVE :
            return execCmdIpAddrRemove(pcmd);
        case NmCmd::MTU_GET :
            return execCmdMtuGet(pcmd);
        case NmCmd::MTU_SET :
            return execCmdMtuSet(pcmd);
        case NmCmd::IP4_DHCP_ENABLE :
            return execCmdDHCPEnable(pcmd);
        case NmCmd::IP4_DHCP_DISABLE :
            return execCmdDHCPDisable(pcmd);
        case NmCmd::IP4_GET_DHCP_STATUS :
            return execCmdDHCPGetStatus(pcmd);
        case NmCmd::IP6_DHCP_ENABLE :
        case NmCmd::IP6_DHCP_DISABLE :
        case NmCmd::IP6_GET_DHCP_STATUS :
            return { { JSON_PARAM_RESULT, JSON_PARAM_ERR }, {JSON_PARAM_ERR, JSON_DATA_ERR_NOT_IMPLEMENTED} };
        case NmCmd::SUBSCRIBE :
            return execCmdSubscribe(pcmd);
        case NmCmd::UNSUBSCRIBE :
            return execCmdUnsubscribe(pcmd);
        default :
            return { { JSON_PARAM_RESULT, JSON_PARAM_ERR }, {JSON_PARAM_ERR, JSON_DATA_ERR_INVALID_COMMAND} };
    }
}

bool NmWorkerIf::isValidCmd(NmCommandData* pcmd)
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

/*
static bool set_address_and_mask(struct in_aliasreq *ifra, host_t *addr, u_int8_t netmask)
{
    host_t *mask;
    memcpy(&ifra->ifra_addr, addr->get_sockaddr(addr), *addr->get_sockaddr_len(addr));
    // set the same address as destination address
    memcpy(&ifra->ifra_dstaddr, addr->get_sockaddr(addr), *addr->get_sockaddr_len(addr));
    mask = host_create_netmask(addr->get_family(addr), netmask);
    if (!mask)
    {
        DBG1(DBG_LIB, "invalid netmask: %d", netmask);
        return FALSE;
    }
    memcpy(&ifra->ifra_mask, mask->get_sockaddr(mask), *mask->get_sockaddr_len(mask));
    mask->destroy(mask);
    return TRUE;
}

//  Set the address using the more flexible SIOCAIFADDR/SIOCDIFADDR commands on FreeBSD 10 an newer.
static bool set_address_impl(private_tun_device_t *this, host_t *addr, u_int8_t netmask)
{
    struct in_aliasreq ifra;
    memset(&ifra, 0, sizeof(ifra));
    strncpy(ifra.ifra_name, this->if_name, IFNAMSIZ);
    if (this->address)
    {	// remove the existing address first
        if (!set_address_and_mask(&ifra, this->address, this->netmask))
        {
            return FALSE;
        }
        if (ioctl(this->sock, SIOCDIFADDR, &ifra) < 0)
        {
            DBG1(DBG_LIB, "failed to remove existing address on %s: %s",
                 this->if_name, strerror(errno));
            return FALSE;
        }
    }
    if (!set_address_and_mask(&ifra, addr, netmask))
    {
        return FALSE;
    }
    if (ioctl(this->sock, SIOCAIFADDR, &ifra) < 0)
    {
        DBG1(DBG_LIB, "failed to add address on %s: %s",
             this->if_name, strerror(errno));
        return FALSE;
    }
    return TRUE;
}

struct ifaliasreq {
    char    ifra_name[IFNAMSIZ];   // if name,	e.g. "en0"
    struct  sockaddr	ifra_addr;
    struct  sockaddr	ifra_broadaddr;
    struct  sockaddr	ifra_mask;
}


    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.ifr_name, ifname);
    ifr.ifr_addr.sa_family = AF_INET;
    s = socket(AF_INET, SOCK_DGRAM, 0);
    if(s < 0)
    {
        perror ("socket error");
        exit(1);
    }
    result = ioctl(s, SIOCGIFADDR, &ifr);
    if(result < 0)
    {
        perror("ioctl ifr error");
        exit(1);
    }

*/

std::shared_ptr<AddressBase> NmWorkerIf::getMainIfAddr(short family) // family: AF_INET / AF_INET6
{
    struct ifreq ifr;
    std::unique_ptr<AddressBase> spaddr=nullptr;

    if( (family!=AF_INET) && (family!=AF_INET6) )
    {
        LOG_S(ERROR) << "Call of getMainIfAddr with invalid family value";
        return nullptr;
    }

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifName.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_addr.sa_family = family;

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFADDR, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot get current interface " << ifName << " address";
        sock.close();
        return nullptr;
    }
    sock.close();

    try {
        switch(family)
        {
            case AF_INET:
                spaddr = std::make_unique<AddressIp4>((sockaddr_in*)&ifr.ifr_addr);
                break;
            case AF_INET6:
                spaddr = std::make_unique<AddressIp6>((sockaddr_in6*)&ifr.ifr_addr);
                break;
        }
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Cannot get current interface " << ifName << "address";
        return nullptr;
    }

    LOG_S(INFO) << "Got current IP address: " + spaddr->getStrAddr() + " for interface " << ifName;
    return spaddr;
}

bool NmWorkerIf::removeIfAddr(std::shared_ptr<AddressBase> spaddrb)
{
    struct ifaliasreq ifra;
    memset(&ifra, 0, sizeof(struct ifaliasreq));

    strlcpy(ifra.ifra_name, ifName.c_str(), sizeof(ifra.ifra_name));
    memcpy(&ifra.ifra_addr, spaddrb->getSockAddr(), sizeof(struct sockaddr));

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCDIFADDR, (caddr_t)&ifra) < 0)
    {
        LOG_S(ERROR) << "Cannot remove address " << spaddrb->getStrAddr() << " from interface " << ifName;
        sock.close();
        return false;
    }

    sock.close();
    return true;
}

bool NmWorkerIf::addIfAddr(std::shared_ptr<AddressGroup> paddr)
{
    struct ifaliasreq ifra;
    memset(&ifra, 0, sizeof(struct ifaliasreq));
    const AddressBase* ab = nullptr;
    const struct sockaddr* sa = nullptr;

    strlcpy(ifra.ifra_name, ifName.c_str(), sizeof(ifra.ifra_name));

//  Set new address
    ab = paddr->getAddrAB();
    sa = (struct sockaddr*)ab->getSockAddr();
    memcpy(&ifra.ifra_addr, sa, sizeof(struct sockaddr));

//  Set new mask
    ab = paddr->getMaskAB();
    sa = (struct sockaddr*)ab->getSockAddr();
    memcpy(&ifra.ifra_mask, sa, sizeof(struct sockaddr));

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCAIFADDR, &ifra) < 0)
    {
        LOG_S(ERROR) << "Cannot add address:\n" << paddr->getAddrString() << "to interface " << ifName;
        sock.close();
        return false;
    }

    sock.close();
    return true;
}

// The return value must be deallocated in calling function
// TODO: make netmask optional
/********* MOVED TO tool::getAddrFromJson ************
addr* if_worker::getAddrFromJson(json cmd)
{
    json cmd_json_data = {};
    std::string str_ifaddr = "";
    std::string str_ifmask = "";
    short ip_family = 0;
    address_base* ifaddr = nullptr;
    address_base* ifmask = nullptr;
    addr* if_addr = nullptr;

    try {
        cmd_json_data = cmd[JSON_PARAM_DATA];

        if(cmd_json_data.contains(JSON_PARAM_IPV4_ADDR)) {
            str_ifaddr = cmd[JSON_PARAM_DATA][JSON_PARAM_IPV4_ADDR];
            str_ifmask = cmd[JSON_PARAM_DATA][JSON_PARAM_IPV4_MASK];
            ip_family = AF_INET;
        }
        else if(cmd_json_data.contains(JSON_PARAM_IPV6_ADDR))
        {
            str_ifaddr = cmd[JSON_PARAM_DATA][JSON_PARAM_IPV6_ADDR];
            str_ifmask = cmd[JSON_PARAM_DATA][JSON_PARAM_IPV6_MASK];
            ip_family = AF_INET6;
        }
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in getAddrFromJson - cannot get IP address/mask";
        return if_addr;
    }

    if(str_ifaddr.empty() || str_ifmask.empty()) {
        LOG_S(ERROR) << "Cannot get IP address/mask from JSON";
        return if_addr;
    }

    switch(ip_family) {
        case AF_INET:
            try {
                ifaddr = new address_ip4(str_ifaddr);
                ifmask = new address_ip4(str_ifmask);
            } catch (std::exception& e) {
                LOG_S(ERROR) << "Cannot create ip4 address from JSON parameters";
                return if_addr;
            }
            break;
        case AF_INET6:
            try {
                ifaddr = new address_ip6(str_ifaddr);
                ifmask = new address_ip6(str_ifmask);
            } catch (std::exception& e) {
                LOG_S(ERROR) << "Cannot create ip6 address from JSON parameters";
                return if_addr;
            }
            break;
        default:
            LOG_S(ERROR) << "Cannot get address type from JSON";
            return if_addr;
    }
    try {
        if_addr = new addr(ifaddr, ifmask, nullptr, ipaddr_type::BCAST, false, true);
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Cannot create if_addr from JSON parameters";
        return nullptr;
    }
    return if_addr;
}
*/
json NmWorkerIf::execCmdIfEdit(NmCommandData* pcmd)
{
    json cmd = {};
    json cmd_data = {};
    bool configChanged = false;

    try {
        cmd = pcmd->getJsonData();
        cmd_data = cmd[JSON_PARAM_DATA];
        ifName = cmd_data[JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIfEdit - cannot get interface name: " << e.what();
        return JSON_RESULT_ERR;
    }

    if(cmd_data.contains(JSON_PARAM_NAME))
    {
        std::string newIfName;
        try {
            newIfName = cmd_data[JSON_PARAM_NAME];
            if(!Tool::isValidIfName(newIfName))
                throw std::invalid_argument("invalid new interface name");
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_NAME << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!setIfName(ifName, newIfName))
            return JSON_RESULT_ERR;
        ifName = newIfName;
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_MTU))
    {
        int mtu = 0;
        try {
            mtu = cmd_data[JSON_PARAM_MTU];
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid MTU value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!setMtu(ifName, mtu))
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    bool laggProtoSetToRoundRobin = false;

    if(cmd_data.contains(JSON_PARAM_LAGG_PROTO))
    {
        if(!ifName.starts_with(Tool::LAGG_IF_PREFIX))
        {
            LOG_S(ERROR) << "execCmdIfEdit: " << JSON_PARAM_LAGG_PROTO << " is only valid for LAGG interfaces";
            return JSON_RESULT_ERR;
        }
        std::string laggProtoStr;
        int laggProtoVal = 0;
        try {
            laggProtoStr = cmd_data[JSON_PARAM_LAGG_PROTO];
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_LAGG_PROTO << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!Tool::laggProtoFromName(laggProtoStr, laggProtoVal))
        {
            LOG_S(ERROR) << "execCmdIfEdit: unsupported " << JSON_PARAM_LAGG_PROTO << " value " << laggProtoStr;
            return JSON_RESULT_ERR;
        }
        if(!Tool::laggSetProto(ifName, laggProtoVal))
            return JSON_RESULT_ERR;
        laggProtoSetToRoundRobin = (laggProtoVal == (int)LAGG_PROTO_ROUNDROBIN);
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_LAGG_ROUNDROBIN_LIMIT))
    {
        if(!ifName.starts_with(Tool::LAGG_IF_PREFIX))
        {
            LOG_S(ERROR) << "execCmdIfEdit: " << JSON_PARAM_LAGG_ROUNDROBIN_LIMIT << " is only valid for LAGG interfaces";
            return JSON_RESULT_ERR;
        }
        if(!laggProtoSetToRoundRobin)
        {
            int curProto = 0;
            if(!Tool::laggGetProto(ifName, curProto) || curProto != (int)LAGG_PROTO_ROUNDROBIN)
            {
                LOG_S(ERROR) << "execCmdIfEdit: " << JSON_PARAM_LAGG_ROUNDROBIN_LIMIT << " is only valid with "
                             << JSON_PARAM_LAGG_PROTO << "=" << JSON_PARAM_LAGG_PROTO_ROUNDROBIN;
                return JSON_RESULT_ERR;
            }
        }
        int rrLimit = 0;
        try {
            rrLimit = cmd_data[JSON_PARAM_LAGG_ROUNDROBIN_LIMIT];
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_LAGG_ROUNDROBIN_LIMIT << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!Tool::laggSetRRLimit(ifName, rrLimit))
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_MEMBERS))
    {
        std::vector<std::string> members;
        try {
            members = cmd_data[JSON_PARAM_MEMBERS].get<std::vector<std::string>>();
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_MEMBERS << " list: " << e.what();
            return JSON_RESULT_ERR;
        }
        for(const auto& member : members)
        {
            if(!Tool::isValidIfName(member))
            {
                LOG_S(ERROR) << "execCmdIfEdit: invalid member interface name " << member;
                return JSON_RESULT_ERR;
            }
        }
        bool membersOk = ifName.starts_with(Tool::LAGG_IF_PREFIX) ? setLaggMembers(ifName, members) : setBridgeMembers(ifName, members);
        if(!membersOk)
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_DESCRIPTION))
    {
        std::string description;
        try {
            description = cmd_data[JSON_PARAM_DESCRIPTION];
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_DESCRIPTION << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!setDescription(ifName, description))
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_LINK_ADDR))
    {
        std::string macAddr;
        try {
            macAddr = cmd_data[JSON_PARAM_LINK_ADDR];
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_LINK_ADDR << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!Tool::setIfMacAddr(ifName, macAddr))
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_TXCSUM_IPV4))
    {
        std::string onoff;
        try {
            onoff = cmd_data[JSON_PARAM_TXCSUM_IPV4];
            if(onoff != JSON_PARAM_ON && onoff != JSON_PARAM_OFF)
                throw std::invalid_argument("must be " + JSON_PARAM_ON + " or " + JSON_PARAM_OFF);
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_TXCSUM_IPV4 << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!Tool::setIfCap(ifName, IFCAP_TXCSUM, onoff == JSON_PARAM_ON))
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    if(cmd_data.contains(JSON_PARAM_TXCSUM_IPV6))
    {
        std::string onoff;
        try {
            onoff = cmd_data[JSON_PARAM_TXCSUM_IPV6];
            if(onoff != JSON_PARAM_ON && onoff != JSON_PARAM_OFF)
                throw std::invalid_argument("must be " + JSON_PARAM_ON + " or " + JSON_PARAM_OFF);
        } catch (std::exception& e) {
            LOG_S(ERROR) << "Exception in execCmdIfEdit - invalid " << JSON_PARAM_TXCSUM_IPV6 << " value: " << e.what();
            return JSON_RESULT_ERR;
        }
        if(!Tool::setIfCap(ifName, IFCAP_TXCSUM_IPV6, onoff == JSON_PARAM_ON))
            return JSON_RESULT_ERR;
        configChanged = true;
    }

    if(configChanged)
    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::IF_EDIT, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdIfGet(NmCommandData* pcmd)
{
    json cmd = {};
    json res = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIfGet - cannot get interface name: " << e.what();
        return JSON_RESULT_ERR;
    }

    std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
    if(ifJson.empty())
    {
        LOG_S(ERROR) << "execCmdIfGet: interface " << ifName << " not found";
        return JSON_RESULT_NOTFOUND;
    }

    res[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
    res[JSON_PARAM_DATA] = ifJson[0];
    return res;
}

json NmWorkerIf::execCmdIfRename(NmCommandData* pcmd)
{
    std::string newIfName{};
    json cmd = {};
    json cmd_data = {};

    try
    {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
        cmd_data = cmd[JSON_PARAM_DATA];
        newIfName = cmd_data[JSON_PARAM_NAME];
        if(!Tool::isValidIfName(newIfName))
            throw std::invalid_argument("invalid new interface name");
    } catch (std::exception& e)
    {
        LOG_S(ERROR) << "Exception in execCmdIfRename - cannot get command data: " << e.what();
        return JSON_RESULT_ERR;
    }

    if(!setIfName(ifName, newIfName))
        return JSON_RESULT_ERR;

    ifName = newIfName;

    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::IF_RENAME, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdIpAddrSet(NmCommandData* pcmd)
{
    std::string str_ifaddr{};
    std::string str_ifmask{};
    std::shared_ptr<AddressBase> spcuraddr=nullptr;
    json cmd = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIpAddrSet - cannot get interface parameters: " << e.what();
        return JSON_RESULT_ERR;
    }

    auto if_addr = Tool::getAddrFromJson(cmd);
    if(if_addr==nullptr)
    {
        LOG_S(ERROR) << "Cannot decode JSON data";
        return JSON_RESULT_ERR;
    }

    spcuraddr = getMainIfAddr(if_addr->getAddrAB()->getFamily());
    if(spcuraddr==nullptr)
    {
        LOG_S(INFO) << "Cannot get current IP address of interface " << ifName;
    }
    else
    {
        LOG_S(INFO) << "Got current primary IP address " << spcuraddr->getStrAddr() << " from interface " << ifName;
        if(isDHCPEnabled())
        {
            if(!termDHCPClient())
            {
                LOG_S(ERROR) << "Cannot stop DHCP client";
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if(isDHCPEnabled())
        {
            if(!killDHCPClient())
            {
                LOG_S(ERROR) << "Cannot kill DHCP client";
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if(isDHCPEnabled())
        {
            LOG_S(ERROR) << "DHCP client still running for interface " << ifName;
            LOG_S(ERROR) << "Continue anyway...";
        }
        if(!removeIfAddr(spcuraddr)) {
            LOG_S(ERROR) << "Cannot remove current IP address from interface " << ifName;
            return JSON_RESULT_ERR;
        }
        LOG_S(INFO) << "Primary IP address deleted from interface " << ifName;
    }
    if(!addIfAddr(if_addr)) {
        LOG_S(ERROR) << "Cannot add new IP address to interface " << ifName;
        return JSON_RESULT_ERR;
    }
    LOG_S(INFO) << "New IP address set to interface " << ifName;

    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::IP_ADDR_SET, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdIpAddrAdd(NmCommandData* pcmd)
{
    std::string str_ifaddr{};
    std::string str_ifmask{};
    json cmd = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIpAddrAdd - cannot get interface parameters: " << e.what();
        return JSON_RESULT_ERR;
    }

    auto if_addr = Tool::getAddrFromJson(cmd);
    if(if_addr==nullptr)
    {
        LOG_S(ERROR) << "Cannot decode JSON data";
        return JSON_RESULT_ERR;
    }

    if(!addIfAddr(if_addr)) {
        LOG_S(ERROR) << "Cannot add IP address to interface " << ifName;
        return JSON_RESULT_ERR;
    }
    LOG_S(INFO) << "New IP address added to interface " << ifName;

    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::IP_ADDR_ADD, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdIpAddrRemove(NmCommandData* pcmd)
{
    std::string str_ifaddr{};
    std::string str_ifmask{};
    json cmd = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIpAddrRemove - cannot get interface parameters: " << e.what();
        return JSON_RESULT_ERR;
    }

    std::shared_ptr<AddressGroup> if_addr = Tool::getAddrFromJson(cmd);
    if(if_addr==nullptr)
    {
        LOG_S(ERROR) << "Cannot decode JSON data";
        return JSON_RESULT_ERR;
    }

    if(!removeIfAddr(if_addr->getAddr())) {
        LOG_S(ERROR) << "Cannot remove IP address from interface " << ifName;
        return JSON_RESULT_ERR;
    }
    LOG_S(INFO) << "IP address removed from interface " << ifName;

    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::IP_ADDR_REMOVE, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdMtuGet(NmCommandData* pcmd)
{
    struct ifreq ifr;
    json cmd = {};
    json res = {};
    json res_data = {};

    memset(&ifr, 0, sizeof(struct ifreq));

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdMtuGet - cannot get interface name: " << e.what();
        return JSON_RESULT_ERR;
    }

    strlcpy(ifr.ifr_name, ifName.c_str(), sizeof(ifr.ifr_name));

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFMTU, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot get current interface " << ifName << " MTU";
        sock.close();
        return JSON_RESULT_ERR;
    }

    sock.close();
    res_data[JSON_PARAM_MTU] = ifr.ifr_mtu;
    res[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
    res[JSON_PARAM_DATA] = res_data;
    return res;
}

bool NmWorkerIf::setMtu(const std::string& ifname, int mtu)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(struct ifreq));

    if( (mtu<=0) || (mtu>MTU_MAX) )
    {
        LOG_S(ERROR) << "setMtu error - incorrect MTU value: " << mtu;
        return false;
    }

    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_mtu = mtu;

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSIFMTU, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot set current interface " << ifname << " MTU to " << mtu;
        sock.close();
        return false;
    }

    sock.close();
    return true;
}

bool NmWorkerIf::setBridgeMembers(const std::string& ifname, const std::vector<std::string>& members)
{
    std::vector<std::string> current;

    if(!Tool::bridgeGetMembers(ifname, current))
    {
        LOG_S(ERROR) << "setBridgeMembers: cannot get current members of bridge " << ifname;
        return false;
    }

    for(const auto& cur : current)
    {
        if(std::find(members.begin(), members.end(), cur) == members.end())
        {
            if(!Tool::bridgeRemoveMember(ifname, cur))
            {
                LOG_S(ERROR) << "setBridgeMembers: cannot remove member " << cur << " from bridge " << ifname;
                return false;
            }
        }
    }

    for(const auto& member : members)
    {
        if(std::find(current.begin(), current.end(), member) == current.end())
        {
            if(if_nametoindex(member.c_str()) == 0)
            {
                LOG_S(ERROR) << "setBridgeMembers: member interface " << member << " does not exist";
                return false;
            }
            if(!Tool::clonedIfAddMember(ifname, member))
            {
                LOG_S(ERROR) << "setBridgeMembers: cannot add member " << member << " to bridge " << ifname;
                return false;
            }
        }
    }

    return true;
}

bool NmWorkerIf::setLaggMembers(const std::string& ifname, const std::vector<std::string>& members)
{
    std::vector<std::string> current;

    if(!Tool::laggGetPorts(ifname, current))
    {
        LOG_S(ERROR) << "setLaggMembers: cannot get current ports of lagg " << ifname;
        return false;
    }

    for(const auto& cur : current)
    {
        if(std::find(members.begin(), members.end(), cur) == members.end())
        {
            if(!Tool::laggRemovePort(ifname, cur))
            {
                LOG_S(ERROR) << "setLaggMembers: cannot remove port " << cur << " from lagg " << ifname;
                return false;
            }
        }
    }

    for(const auto& member : members)
    {
        if(std::find(current.begin(), current.end(), member) == current.end())
        {
            if(if_nametoindex(member.c_str()) == 0)
            {
                LOG_S(ERROR) << "setLaggMembers: member interface " << member << " does not exist";
                return false;
            }
            if(!Tool::laggAddPort(ifname, member))
            {
                LOG_S(ERROR) << "setLaggMembers: cannot add port " << member << " to lagg " << ifname;
                return false;
            }
        }
    }

    return true;
}

bool NmWorkerIf::setIfName(const std::string& ifname, const std::string& newname)
{
    struct ifreq ifr;
    char newname_buf[IFNAMSIZ];

    if(newname.empty() || newname.size() >= IFNAMSIZ)
    {
        LOG_S(ERROR) << "setIfName error - incorrect new interface name: " << newname;
        return false;
    }

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    strlcpy(newname_buf, newname.c_str(), sizeof(newname_buf));
    ifr.ifr_data = newname_buf;

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSIFNAME, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot rename interface " << ifname << " to " << newname;
        sock.close();
        return false;
    }

    sock.close();
    return true;
}

bool NmWorkerIf::setDescription(const std::string& ifname, const std::string& description)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_buffer.buffer = const_cast<char*>(description.c_str());
    ifr.ifr_buffer.length = description.size() + 1;

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSIFDESCR, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot set description for interface " << ifname;
        sock.close();
        return false;
    }

    sock.close();
    return true;
}

json NmWorkerIf::execCmdMtuSet(NmCommandData* pcmd)
{
    int mtu = 0;
    json cmd = {};
    json cmd_data = {};

    try
    {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
        cmd_data = cmd[JSON_PARAM_DATA];
        mtu = cmd_data[JSON_PARAM_MTU];
    } catch (std::exception& e)
    {
        LOG_S(ERROR) << "Exception in execCmdMtuSet - cannot get command data: " << e.what();
        return JSON_RESULT_ERR;
    }

    if(!setMtu(ifName, mtu))
        return JSON_RESULT_ERR;

    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::MTU_SET, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdIp4AddrGet(NmCommandData *pcmd)
{
    json cmd = {};
    json res = {};
    json res_data = {};
    std::string str_addr;

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIpAddrGet - cannot get interface name: " << e.what();
        return JSON_RESULT_ERR;
    }
    str_addr = Tool::getIfPrimaryAddr4(ifName);
    if(!str_addr.empty())
    {
        res_data[JSON_PARAM_IPV4_ADDR] = str_addr;
        res[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
        res[JSON_PARAM_DATA] = res_data;
    }
    else
    {
        res = JSON_RESULT_ERR;
    }
    return res;
}

json NmWorkerIf::execCmdIp6AddrGet(NmCommandData *pcmd)
{
    json cmd = {};
    json res = {};
    json res_data = {};
    std::string str_addr;

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdIpAddrGet - cannot get interface name: " << e.what();
        return JSON_RESULT_ERR;
    }
    str_addr = Tool::getIfPrimaryAddr6(ifName);
    if(!str_addr.empty())
    {
        res_data[JSON_PARAM_IPV6_ADDR] = str_addr;
        res[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
        res[JSON_PARAM_DATA] = res_data;
    }
    else
    {
        res = JSON_RESULT_ERR;
    }
    return res;
}

json NmWorkerIf::execCmdMacAddrGet(NmCommandData *pcmd)
{
    json cmd = {};
    json res = {};
    json res_data = {};
    std::string str_addr;

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdMacAddrGet - cannot get interface name: " << e.what();
        return JSON_RESULT_ERR;
    }
    str_addr = Tool::getIfMacAddr(ifName);
    if(!str_addr.empty())
    {
        res_data[JSON_PARAM_LINK_ADDR] = str_addr;
        res[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
        res[JSON_PARAM_DATA] = res_data;
    }
    else
    {
        res = JSON_RESULT_ERR;
    }
    return res;
}

json NmWorkerIf::execCmdMacAddrSet(NmCommandData* pcmd)
{
    json cmd = {};
    std::string macAddr;

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
        macAddr = cmd[JSON_PARAM_DATA][JSON_PARAM_LINK_ADDR];
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdMacAddrSet - cannot get command data: " << e.what();
        return JSON_RESULT_ERR;
    }

    if(!Tool::setIfMacAddr(ifName, macAddr))
        return JSON_RESULT_ERR;

    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::MAC_ADDR_SET, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

bool NmWorkerIf::isDHCPEnabled()
{
    return Tool::isDHCPEnabled(ifName);
}

bool NmWorkerIf::termDHCPClient()
{
    return Tool::termDHCPClient(ifName);
}

bool NmWorkerIf::killDHCPClient()
{
    return Tool::termDHCPClient(ifName, SIGKILL);
}

json NmWorkerIf::execCmdDHCPEnable(NmCommandData* pcmd)
{
    json cmd = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdDHCPEnable - cannot get interface parameters: " << e.what();
        return JSON_RESULT_ERR;
    }

    bool wasEnabled = isDHCPEnabled();

    std::shared_ptr<AddressBase> sp_cur_addr = getMainIfAddr(AF_INET);
    if(sp_cur_addr == nullptr)
    {
        LOG_S(INFO) << "No current IPv4 address on interface " << ifName;
    }
    else if(!removeIfAddr(sp_cur_addr))
    {
        LOG_S(ERROR) << "Cannot remove current address " << sp_cur_addr->getStrAddr() << " from interface " << ifName;
        LOG_S(ERROR) << "Enabling DHCP on this interface anyway...";
    }

    if(!enableDHCP())
        return JSON_RESULT_ERR;

    if(!wasEnabled)
    {
        std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
        if(!ifJson.empty())
            publishEvent(NmCmd::IP4_DHCP_ENABLE, ifJson[0]);
    }

    return JSON_RESULT_SUCCESS;
}

bool NmWorkerIf::enableDHCP()
{
    if(isDHCPEnabled())
        return true;

    //std::string cmd_dhcp_client = DHCP_CLIENT_EXEC + " " + ifName;
    //LOG_S(INFO) << "Starting DHCP client as: " << cmd_dhcp_client;
    //int retval = system(cmd_dhcp_client.c_str());
    //LOG_S(INFO) << "DHCP client returned: " << retval;

    // Wait for media status changed to "connected"
    short retry = 0;
    for(;;)
    {
        auto if_status = Tool::getMediaState(ifName);
        if((if_status->ifm_status & IFM_AVALID) && (if_status->ifm_status & IFM_ACTIVE)) {
            break;
        }
        if (!(if_status->ifm_status & IFM_AVALID)) {
            LOG_S(WARNING) << "Interface " << ifName << " status information is unavailable";
            break;
        }
        if(retry >= MEDIA_STATUS_MAX_RETRIES) {
            LOG_S(WARNING) << "Too many retries (" << retry << ") to get interface " << ifName << " status in enableDHCP";
            break;
        }
        retry++;
        LOG_S(INFO) << "Retrying " << retry << "/" << MEDIA_STATUS_MAX_RETRIES << " to get interface " << ifName << " active";
        std::this_thread::sleep_for(MEDIA_STATUS_RETRY_DELAY);
    }

    pid_t pid = 0;
    int status = 0;

    char* const dhcp_argv[] = { (char*)DHCP_CLIENT_EXEC.c_str(), (char*)ifName.c_str(), nullptr };
    LOG_S(INFO) << "Starting DHCP client as: " << DHCP_CLIENT_EXEC << " " << ifName;

    int retval = posix_spawn(&pid, DHCP_CLIENT_EXEC.c_str(), nullptr, nullptr, dhcp_argv, environ);
    if(retval != 0)
    {
        LOG_S(ERROR) << "Cannot start DHCP client: " << strerror(retval);
        return false;
    }
    if(waitpid(pid, &status, 0) < 0)
        LOG_S(WARNING) << "waitpid failed for DHCP client: " << strerror(errno);
    else
        LOG_S(INFO) << "DHCP client returned: " << status;

    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    if(isDHCPEnabled())
        return true;
    else
        return false;
}

json NmWorkerIf::execCmdDHCPDisable(NmCommandData* pcmd)
{
    json cmd = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdDHCPDisable - cannot get interface parameters: " << e.what();
        return JSON_RESULT_ERR;
    }

    if(!isDHCPEnabled())
        return JSON_RESULT_SUCCESS;

    bool disabled = false;

    termDHCPClient();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    disabled = !isDHCPEnabled();

    if(!disabled)
    {
        killDHCPClient();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        disabled = !isDHCPEnabled();
    }

    if(!disabled)
        return JSON_RESULT_ERR;

    std::vector<json> ifJson = Tool::getIfInfoJson(ifName);
    if(!ifJson.empty())
        publishEvent(NmCmd::IP4_DHCP_DISABLE, ifJson[0]);

    return JSON_RESULT_SUCCESS;
}

json NmWorkerIf::execCmdDHCPGetStatus(NmCommandData* pcmd)
{
    json cmd = {};
    json res = {};
    json res_data = {};

    try {
        cmd = pcmd->getJsonData();
        ifName = cmd[JSON_PARAM_DATA][JSON_PARAM_IF_NAME];
        if(!Tool::isValidIfName(ifName))
            throw std::invalid_argument("invalid interface name");
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Exception in execCmdDHCPGetStatus - cannot get interface parameters: " << e.what();
        return JSON_RESULT_ERR;
    }

    if(isDHCPEnabled())
        res_data[JSON_DATA_DHCP_STATUS] = JSON_DATA_ENABLED;
    else
        res_data[JSON_DATA_DHCP_STATUS] = JSON_DATA_DISABLED;

    res[JSON_PARAM_RESULT] = JSON_PARAM_SUCC;
    res[JSON_PARAM_DATA] = res_data;
    return res;
}
