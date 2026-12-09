#include <chrono>
#include <net/if_bridgevar.h>
#include <net/if_lagg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/route.h>
#include <net80211/ieee80211_ioctl.h>
#include <net80211/ieee80211_freebsd.h>
#include "tool.h"
#include "addressgroup.h"
#include "mediadesc.h"
#include "interface.h"

std::shared_ptr<AddressGroup> Tool::getAddrFromJson(json cmd)
{
    json cmd_json_data = {};
    std::string str_ifaddr = "";
    std::string str_ifmask = "";
    std::string str_ifgw = "";
    std::string str_ifbcast = "";
    short ip_family = 0;
    std::shared_ptr<AddressBase> sp_ifaddr = nullptr;
    std::shared_ptr<AddressBase> sp_ifmask = nullptr;
    std::shared_ptr<AddressBase> sp_ifdata = nullptr;
    AddressGroupType ip_type = AddressGroupType::UNKNOWN;
    std::shared_ptr<AddressGroup> sp_addr = nullptr;

    if(!cmd.contains(JSON_PARAM_DATA))
    {
        LOG_S(ERROR) << "getAddrFromJson - JSON does not contain data section";
        return sp_addr;
    }

    cmd_json_data = cmd[JSON_PARAM_DATA];

    if( cmd_json_data.contains(JSON_PARAM_IPV4_ADDR) ||
        cmd_json_data.contains(JSON_PARAM_IPV4_MASK) ||
        cmd_json_data.contains(JSON_PARAM_IPV4_BCAST) ||
        cmd_json_data.contains(JSON_PARAM_IPV4_GW) )
    {
        ip_family = AF_INET;
    }
    else if( cmd_json_data.contains(JSON_PARAM_IPV6_ADDR) ||
             cmd_json_data.contains(JSON_PARAM_IPV6_MASK) ||
             cmd_json_data.contains(JSON_PARAM_IPV6_BCAST) ||
             cmd_json_data.contains(JSON_PARAM_IPV6_GW) )
    {
        ip_family = AF_INET6;
    }
    else
    {
        LOG_S(ERROR) << "getAddrFromJson - cannot determine IP address family";
        return sp_addr;
    }

    try
    {
        switch(ip_family)
        {
            case AF_INET:
                if(cmd_json_data.contains(JSON_PARAM_IPV4_ADDR))
                    str_ifaddr = cmd_json_data[JSON_PARAM_IPV4_ADDR];
                if(cmd_json_data.contains(JSON_PARAM_IPV4_MASK))
                    str_ifmask = cmd_json_data[JSON_PARAM_IPV4_MASK];
                if(cmd_json_data.contains(JSON_PARAM_IPV6_BCAST))
                {
                    str_ifbcast = cmd_json_data[JSON_PARAM_IPV6_BCAST];
                    ip_type = AddressGroupType::BCAST;
                }
                else if(cmd_json_data.contains(JSON_PARAM_IPV4_GW))
                {
                    str_ifgw = cmd_json_data[JSON_PARAM_IPV4_GW];
                    ip_type = AddressGroupType::PPP;
                }
                break;
            case AF_INET6:
                if(cmd_json_data.contains(JSON_PARAM_IPV6_ADDR))
                    str_ifaddr = cmd_json_data[JSON_PARAM_IPV6_ADDR];
                if(cmd_json_data.contains(JSON_PARAM_IPV6_MASK))
                    str_ifmask = cmd_json_data[JSON_PARAM_IPV6_MASK];
                if(cmd_json_data.contains(JSON_PARAM_IPV6_BCAST))
                {
                    str_ifbcast = cmd_json_data[JSON_PARAM_IPV6_BCAST];
                    ip_type = AddressGroupType::BCAST;
                }
                else if(cmd_json_data.contains(JSON_PARAM_IPV6_GW))
                {
                    str_ifgw = cmd_json_data[JSON_PARAM_IPV6_GW];
                    ip_type = AddressGroupType::PPP;
                }
                break;
        }
    }
    catch (std::exception& e)
    {
        LOG_S(ERROR) << "getAddrFromJson - invalid address parameters in JSON " << cmd_json_data.dump() << " : " << e.what();
        return sp_addr;
    }

    if( str_ifaddr.empty() && str_ifmask.empty() && str_ifgw.empty() && str_ifbcast.empty() )
    {
        LOG_S(ERROR) << "getAddrFromJson - cannot get IP address from JSON " << cmd_json_data.dump();
        return sp_addr;
    }

    switch(ip_family)
    {
        case AF_INET:
            try
            {
                if(!str_ifaddr.empty())
                    sp_ifaddr = std::make_shared<AddressIp4>(str_ifaddr);
                if(!str_ifmask.empty())
                    sp_ifmask = std::make_shared<AddressIp4>(str_ifmask);
                if( ip_type==AddressGroupType::BCAST && !str_ifbcast.empty() )
                    sp_ifdata=std::make_shared<AddressIp4>(str_ifbcast);
                else if( ((ip_type==AddressGroupType::PPP)||(ip_type==AddressGroupType::ROUTE)) && (!str_ifgw.empty()) )
                    sp_ifdata=std::make_shared<AddressIp4>(str_ifgw);
            }
            catch (std::exception& e)
            {
                LOG_S(ERROR) << "Cannot create ip4 address from JSON parameters";
                return sp_addr;
            }
            break;
        case AF_INET6:
            try
            {
                if(!str_ifaddr.empty())
                    sp_ifaddr = std::make_shared<AddressIp6>(str_ifaddr);
                if(!str_ifmask.empty())
                    sp_ifmask = std::make_shared<AddressIp6>(str_ifmask);
                if( ip_type==AddressGroupType::BCAST && !str_ifbcast.empty() )
                    sp_ifdata=std::make_shared<AddressIp6>(str_ifbcast);
                else if( ((ip_type==AddressGroupType::PPP)||(ip_type==AddressGroupType::ROUTE)) && (!str_ifgw.empty()) )
                    sp_ifdata=std::make_shared<AddressIp6>(str_ifgw);
            }
            catch (std::exception& e)
            {
                LOG_S(ERROR) << "Cannot create ip6 address from JSON parameters";
                return sp_addr;
            }
            break;
    }

    try {
        sp_addr = std::make_shared<AddressGroup>(sp_ifaddr, sp_ifmask, sp_ifdata, ip_type, false);
    } catch (std::exception& e) {
        LOG_S(ERROR) << "Cannot create if_addr from JSON parameters";
        return nullptr;
    }
    return sp_addr;
}

int Tool::getIfFlags(std::string ifname)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFFLAGS, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot get interface " << ifname << " flags";
        sock.close();
        return 0;
    }
    sock.close();
    return ((ifr.ifr_flags & 0xffff) | (ifr.ifr_flagshigh << 16));
}

bool Tool::setIfFlags(std::string ifname, int setflags)
{
    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_flags = setflags & 0xffff;
    ifr.ifr_flagshigh = setflags >> 16;
    if (ioctl(sock.handle(), SIOCSIFFLAGS, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot set interface " << ifname << " flags";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::setIfCap(const std::string& ifname, int capbit, bool enable)
{
    struct ifreq ifr;
    int supported;
    int newcap;

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFCAP, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot get capabilities for interface " << ifname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }

    // After SIOCGIFCAP, ifr_curcap is the currently enabled set and ifr_reqcap
    // is the set of capabilities the driver supports (the same field is reused
    // as "the requested set" when writing back via SIOCSIFCAP below).
    supported = ifr.ifr_reqcap;
    if(!(supported & capbit))
    {
        LOG_S(ERROR) << "Interface " << ifname << " does not support the requested capability";
        sock.close();
        return false;
    }

    newcap = enable ? (ifr.ifr_curcap | capbit) : (ifr.ifr_curcap & ~capbit);
    ifr.ifr_reqcap = newcap & supported;

    if (ioctl(sock.handle(), SIOCSIFCAP, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot set capability for interface " << ifname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::getIfCaps(const std::string& ifname, int& curcap, int& reqcap)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFCAP, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot get capabilities for interface " << ifname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();

    curcap = ifr.ifr_curcap;
    reqcap = ifr.ifr_reqcap;
    return true;
}

std::string Tool::classifyIfType(const std::string& ifname)
{
    static const std::vector<std::pair<std::string, std::string>> TYPE_PREFIXES =
    {
        { "epair", JSON_PARAM_IF_TYPE_EPAIR },
        { BRIDGE_IF_PREFIX, JSON_PARAM_IF_TYPE_BRIDGE },
        { LAGG_IF_PREFIX, JSON_PARAM_IF_TYPE_LAGG },
        { "tap", JSON_PARAM_IF_TYPE_TAP },
        { "tun", JSON_PARAM_IF_TYPE_TUN }
    };

    for(const auto& [prefix, type] : TYPE_PREFIXES)
    {
        if(ifname.starts_with(prefix))
            return type;
    }
    return std::string();
}

bool Tool::clonedIfAddMember(const std::string& brname, const std::string& memberName)
{
    struct ifbreq req;
    struct ifdrv ifd;

    memset(&req, 0, sizeof(req));
    memset(&ifd, 0, sizeof(ifd));
    strlcpy(req.ifbr_ifsname, memberName.c_str(), sizeof(req.ifbr_ifsname));
    strlcpy(ifd.ifd_name, brname.c_str(), sizeof(ifd.ifd_name));
    ifd.ifd_cmd = BRDGADD;
    ifd.ifd_len = sizeof(req);
    ifd.ifd_data = &req;

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSDRVSPEC, (caddr_t)&ifd) < 0)
    {
        LOG_S(ERROR) << "Cannot add " << memberName << " as member of bridge " << brname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::loadIfKldModule(const std::string& prefix)
{
    std::string modname = "if_" + prefix;

    if(kldfind(modname.c_str()) >= 0)
        return true;

    if(kldload(modname.c_str()) < 0)
    {
        LOG_S(WARNING) << "Cannot load kernel module " << modname << " (" << strerror(errno) << ")";
        return false;
    }

    LOG_S(INFO) << "Loaded kernel module " << modname;
    return true;
}

bool Tool::bridgeRemoveMember(const std::string& brname, const std::string& memberName)
{
    struct ifbreq req;
    struct ifdrv ifd;

    memset(&req, 0, sizeof(req));
    memset(&ifd, 0, sizeof(ifd));
    strlcpy(req.ifbr_ifsname, memberName.c_str(), sizeof(req.ifbr_ifsname));
    strlcpy(ifd.ifd_name, brname.c_str(), sizeof(ifd.ifd_name));
    ifd.ifd_cmd = BRDGDEL;
    ifd.ifd_len = sizeof(req);
    ifd.ifd_data = &req;

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSDRVSPEC, (caddr_t)&ifd) < 0)
    {
        LOG_S(ERROR) << "Cannot remove " << memberName << " as member of bridge " << brname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::bridgeGetMembers(const std::string& brname, std::vector<std::string>& members)
{
    struct ifbifconf bifc;
    struct ifdrv ifd;
    std::vector<char> buf(8192);

    members.clear();

    memset(&bifc, 0, sizeof(bifc));
    bifc.ifbic_len = buf.size();
    bifc.ifbic_buf = buf.data();

    memset(&ifd, 0, sizeof(ifd));
    strlcpy(ifd.ifd_name, brname.c_str(), sizeof(ifd.ifd_name));
    ifd.ifd_cmd = BRDGGIFS;
    ifd.ifd_len = sizeof(bifc);
    ifd.ifd_data = &bifc;

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGDRVSPEC, (caddr_t)&ifd) < 0)
    {
        LOG_S(ERROR) << "Cannot get member list of bridge " << brname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();

    const struct ifbreq* req = bifc.ifbic_req;
    size_t count = bifc.ifbic_len / sizeof(struct ifbreq);
    for(size_t i = 0; i < count; i++)
        members.emplace_back(req[i].ifbr_ifsname);

    return true;
}

bool Tool::clonedIfDestroy(const std::string& ifname)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCIFDESTROY, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot destroy interface " << ifname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::laggAddPort(const std::string& laggname, const std::string& portname)
{
    struct lagg_reqport rp;

    memset(&rp, 0, sizeof(rp));
    strlcpy(rp.rp_ifname, laggname.c_str(), sizeof(rp.rp_ifname));
    strlcpy(rp.rp_portname, portname.c_str(), sizeof(rp.rp_portname));

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSLAGGPORT, (caddr_t)&rp) < 0)
    {
        LOG_S(ERROR) << "Cannot add " << portname << " as port of lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::laggRemovePort(const std::string& laggname, const std::string& portname)
{
    struct lagg_reqport rp;

    memset(&rp, 0, sizeof(rp));
    strlcpy(rp.rp_ifname, laggname.c_str(), sizeof(rp.rp_ifname));
    strlcpy(rp.rp_portname, portname.c_str(), sizeof(rp.rp_portname));

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSLAGGDELPORT, (caddr_t)&rp) < 0)
    {
        LOG_S(ERROR) << "Cannot remove " << portname << " as port of lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::laggGetPorts(const std::string& laggname, std::vector<std::string>& ports)
{
    struct lagg_reqall ra;
    std::vector<struct lagg_reqport> buf(LAGG_MAX_PORTS);

    ports.clear();
    memset(&ra, 0, sizeof(ra));
    strlcpy(ra.ra_ifname, laggname.c_str(), sizeof(ra.ra_ifname));
    ra.ra_size = buf.size() * sizeof(struct lagg_reqport);
    ra.ra_port = buf.data();

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGLAGG, (caddr_t)&ra) < 0)
    {
        LOG_S(ERROR) << "Cannot get ports of lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();

    int count = std::min(ra.ra_ports, (int)buf.size());
    for(int i = 0; i < count; i++)
        ports.push_back(std::string(buf[i].rp_portname));

    return true;
}

bool Tool::laggGetMaster(const std::string& laggname, std::string& master)
{
    struct lagg_reqall ra;
    std::vector<struct lagg_reqport> buf(LAGG_MAX_PORTS);

    master.clear();
    memset(&ra, 0, sizeof(ra));
    strlcpy(ra.ra_ifname, laggname.c_str(), sizeof(ra.ra_ifname));
    ra.ra_size = buf.size() * sizeof(struct lagg_reqport);
    ra.ra_port = buf.data();

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGLAGG, (caddr_t)&ra) < 0)
    {
        LOG_S(ERROR) << "Cannot get master port of lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();

    int count = std::min(ra.ra_ports, (int)buf.size());
    for(int i = 0; i < count; i++)
    {
        if(buf[i].rp_flags & LAGG_PORT_MASTER)
        {
            master = std::string(buf[i].rp_portname);
            break;
        }
    }

    return true;
}

bool Tool::laggGetProto(const std::string& laggname, int& proto)
{
    struct lagg_reqall ra;
    struct lagg_reqport rp;

    memset(&ra, 0, sizeof(ra));
    memset(&rp, 0, sizeof(rp));
    strlcpy(ra.ra_ifname, laggname.c_str(), sizeof(ra.ra_ifname));
    ra.ra_size = sizeof(rp);
    ra.ra_port = &rp;

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGLAGG, (caddr_t)&ra) < 0)
    {
        LOG_S(ERROR) << "Cannot get protocol of lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();

    proto = (int)ra.ra_proto;
    return true;
}

bool Tool::laggProtoFromName(const std::string& name, int& proto)
{
    static const std::map<std::string, lagg_proto> LAGG_PROTO_NAME_MAP =
    {
        { JSON_PARAM_LAGG_PROTO_NONE, LAGG_PROTO_NONE },
        { JSON_PARAM_LAGG_PROTO_ROUNDROBIN, LAGG_PROTO_ROUNDROBIN },
        { JSON_PARAM_LAGG_PROTO_FAILOVER, LAGG_PROTO_FAILOVER },
        { JSON_PARAM_LAGG_PROTO_LOADBALANCE, LAGG_PROTO_LOADBALANCE },
        { JSON_PARAM_LAGG_PROTO_LACP, LAGG_PROTO_LACP },
        { JSON_PARAM_LAGG_PROTO_BROADCAST, LAGG_PROTO_BROADCAST }
    };

    auto it = LAGG_PROTO_NAME_MAP.find(name);
    if(it == LAGG_PROTO_NAME_MAP.end())
        return false;

    proto = (int)it->second;
    return true;
}

std::string Tool::laggProtoName(int proto)
{
    static const std::map<int, std::string> LAGG_PROTO_VALUE_MAP =
    {
        { (int)LAGG_PROTO_NONE, JSON_PARAM_LAGG_PROTO_NONE },
        { (int)LAGG_PROTO_ROUNDROBIN, JSON_PARAM_LAGG_PROTO_ROUNDROBIN },
        { (int)LAGG_PROTO_FAILOVER, JSON_PARAM_LAGG_PROTO_FAILOVER },
        { (int)LAGG_PROTO_LOADBALANCE, JSON_PARAM_LAGG_PROTO_LOADBALANCE },
        { (int)LAGG_PROTO_LACP, JSON_PARAM_LAGG_PROTO_LACP },
        { (int)LAGG_PROTO_BROADCAST, JSON_PARAM_LAGG_PROTO_BROADCAST }
    };

    auto it = LAGG_PROTO_VALUE_MAP.find(proto);
    if(it == LAGG_PROTO_VALUE_MAP.end())
        return std::string();

    return it->second;
}

bool Tool::laggSetProto(const std::string& laggname, int proto)
{
    struct lagg_reqall ra;

    memset(&ra, 0, sizeof(ra));
    strlcpy(ra.ra_ifname, laggname.c_str(), sizeof(ra.ra_ifname));
    ra.ra_proto = (u_int)proto;

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSLAGG, (caddr_t)&ra) < 0)
    {
        LOG_S(ERROR) << "Cannot set protocol for lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

bool Tool::laggSetRRLimit(const std::string& laggname, int limit)
{
    struct lagg_reqopts ro;

    memset(&ro, 0, sizeof(ro));
    strlcpy(ro.ro_ifname, laggname.c_str(), sizeof(ro.ro_ifname));
    ro.ro_opts = LAGG_OPT_RR_LIMIT;
    ro.ro_bkt = (uint32_t)limit;

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSLAGGOPTS, (caddr_t)&ro) < 0)
    {
        LOG_S(ERROR) << "Cannot set " << JSON_PARAM_LAGG_ROUNDROBIN_LIMIT << " for lagg " << laggname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

std::vector<json> Tool::getIfInfoJson(const std::string& ifname)
{
    // Capability bits reported via IF_GET/IF_LIST, each as "ON"/"OFF" under its
    // JSON key, only when the driver actually supports it. To report another
    // IFCAP_* capability later, add its {bit, JSON key} pair here -- no other
    // code changes needed.
    static const std::vector<std::pair<int, std::string>> CAP_STATUS_FIELDS =
    {
        { IFCAP_TXCSUM, JSON_PARAM_TXCSUM_IPV4 },
        { IFCAP_TXCSUM_IPV6, JSON_PARAM_TXCSUM_IPV6 }
    };
    struct ifaddrs* ifaddrs_ptr;
    std::vector<json> vectIfsJson;
    std::map<std::string, Interface> ifMap;

    if (getifaddrs(&ifaddrs_ptr) == -1) {
        LOG_S(ERROR) << "Error in getifaddrs: " << errno << " (" << strerror(errno) << ")";
        return vectIfsJson;
    }

    for (struct ifaddrs* p = ifaddrs_ptr; p != nullptr; p = p->ifa_next)
    {
        if(!ifname.empty() && ifname != p->ifa_name)
            continue;
        ifMap[p->ifa_name].setName(std::string(p->ifa_name));
        ifMap[p->ifa_name].addAddress(p);
    }

    freeifaddrs(ifaddrs_ptr);

    for (auto& [name, iface] : ifMap)
    {
        iface.setDhcpStatus(Tool::isDHCPEnabled(name));
        iface.setStatus(Tool::getMediaStatus(name));
        iface.setMediaDesc(Tool::getMediaDesc(name));
        iface.setDriverName(Tool::getIfDriverName(name));
        iface.setDescription(Tool::getIfDescription(name));
        iface.setMtu(Tool::getIfMtu(name));
        {
            std::string curMac = Tool::getIfMacAddr(name);
            std::string hwMac = Tool::getIfHwAddr(name);
            if(!hwMac.empty() && hwMac != curMac)
                iface.setHardwareAddress(hwMac);
        }
        {
            int curcap = 0, reqcap = 0;
            if(Tool::getIfCaps(name, curcap, reqcap))
            {
                for(const auto& [capbit, jsonKey] : CAP_STATUS_FIELDS)
                {
                    if(reqcap & capbit)
                        iface.setCapStatus(jsonKey, (curcap & capbit) != 0);
                }
            }
        }
        iface.findPrimaryAndJailAddress();
        if(name.starts_with(BRIDGE_IF_PREFIX))
        {
            std::vector<std::string> members;
            if(Tool::bridgeGetMembers(name, members))
                iface.setBridgeMembers(members);
        }
        if(name.starts_with(LAGG_IF_PREFIX))
        {
            std::vector<std::string> ports;
            if(Tool::laggGetPorts(name, ports))
                iface.setLaggMembers(ports);
            int proto = 0;
            if(Tool::laggGetProto(name, proto))
                iface.setLaggProto(Tool::laggProtoName(proto));
            std::string master;
            if(Tool::laggGetMaster(name, master))
                iface.setLaggMaster(master);
        }
        vectIfsJson.push_back(iface.getIfJson());
    }

    return vectIfsJson;
}

std::string Tool::getIfPrimaryAddr4(std::string ifname)
{
    struct ifreq ifr;
    std::string str_addr4;
    struct sockaddr_in *sa_in;
    char address[INET_ADDRSTRLEN];

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_addr.sa_family = AF_INET;
    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);

    if (ioctl(sock.handle(), SIOCGIFADDR, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot get primary IPv4 address for interface: " << ifname;
        sock.close();
        return str_addr4;
    }
    sock.close();

    sa_in = (struct sockaddr_in *) &ifr.ifr_addr;
    if(sa_in->sin_addr.s_addr!=0) {
        inet_ntop( AF_INET, &(sa_in->sin_addr), address, sizeof(address) );
        str_addr4 = std::string(address);
    }

    return str_addr4;
}

std::string Tool::getIfPrimaryAddr6(std::string ifname)
{
    struct ifreq ifr;
    std::string str_addr6;
    struct sockaddr_in6 *sa_in6;
    char address[INET6_ADDRSTRLEN];

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_addr.sa_family = AF_INET6;
    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);

    if (ioctl(sock.handle(), SIOCGIFADDR, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot get primary IPv6 address for interface: " << ifname;
        sock.close();
        return str_addr6;
    }
    sock.close();

    sa_in6 = (struct sockaddr_in6 *) &ifr.ifr_addr;
    if(!IN6_IS_ADDR_UNSPECIFIED(&sa_in6->sin6_addr)) {
        inet_ntop( AF_INET6, &(sa_in6->sin6_addr), address, sizeof(address) );
        str_addr6 = std::string(address);
    }

    return str_addr6;
}

std::string Tool::getIfMacAddr(std::string ifname)
{
    struct ifaddrs *ifaddrs_ptr;
    struct ifaddrs *ifa;
    struct sockaddr_dl *sdl;
    std::string str_mac;

    if (getifaddrs(&ifaddrs_ptr) == -1)
    {
        LOG_S(ERROR) << "Cannot get interface list to retrieve MAC address for interface: " << ifname;
        return str_mac;
    }

    for (ifa = ifaddrs_ptr; ifa != nullptr; ifa = ifa->ifa_next)
    {
        if( (ifname != ifa->ifa_name) || (ifa->ifa_addr == nullptr) || (ifa->ifa_addr->sa_family != AF_LINK) )
            continue;

        sdl = (struct sockaddr_dl *) ifa->ifa_addr;
        if(sdl->sdl_alen != ETHER_ADDR_LEN)
            continue;

        str_mac = ether_ntoa((const struct ether_addr *) LLADDR(sdl));
        break;
    }

    freeifaddrs(ifaddrs_ptr);

    if(str_mac.empty())
        LOG_S(ERROR) << "Cannot get MAC address for interface: " << ifname;

    return str_mac;
}

bool Tool::setIfMacAddr(const std::string& ifname, const std::string& macaddr)
{
    struct ifreq ifr;
    struct ether_addr eaddr;

    if(ether_aton_r(macaddr.c_str(), &eaddr) == nullptr)
    {
        LOG_S(ERROR) << "setIfMacAddr: invalid MAC address " << macaddr;
        return false;
    }

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_addr.sa_family = AF_LINK;
    ifr.ifr_addr.sa_len = ETHER_ADDR_LEN;
    memcpy(ifr.ifr_addr.sa_data, &eaddr, ETHER_ADDR_LEN);

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCSIFLLADDR, (caddr_t)&ifr) < 0)
    {
        LOG_S(ERROR) << "Cannot set MAC address " << macaddr << " for interface " << ifname << " (" << strerror(errno) << ")";
        sock.close();
        return false;
    }
    sock.close();
    return true;
}

std::string Tool::getIfHwAddr(const std::string& ifname)
{
    struct ifreq ifr;
    char buf[32];
    std::string str_hwaddr;

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));

    sockpp::socket sock = sockpp::socket::create(AF_LOCAL, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGHWADDR, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot get hardware address for interface " << ifname << " (" << strerror(errno) << ")";
        sock.close();
        return str_hwaddr;
    }
    sock.close();

    if(ether_ntoa_r((const struct ether_addr*)ifr.ifr_addr.sa_data, buf) != nullptr)
        str_hwaddr = buf;

    return str_hwaddr;
}

bool Tool::isValidGw4(uint32_t addr, uint32_t mask, uint32_t gw)
{
    if( (addr==0) || (mask==0) || (gw==0) )
        return false;

    uint32_t result1 = (~mask) & addr;
    if(result1==0)   // No valuable bits in addr
        return false;
    uint32_t result2 = (~mask) & gw;
    if(result2==0)   // No valuable bits in gw
        return false;
    if( (result1^result2) == 0 ) // Overlapped addr and gw
        return false;
    if( ((~mask)^result2) ==0 )  // Gw is bcast address
        return false;

    result1 = mask & addr;
    result2 = mask & gw;
    if( (result1^result2) != 0 ) // addr and gw in different networks
        return false;

    return true;
}

bool Tool::isValidBcast4(uint32_t addr, uint32_t mask, uint32_t bcast)
{
    if( (addr==0) || (mask==0) || (bcast==0) )
        return false;

    if( ((~mask)&addr) == 0 )    // No valuable bits in addr
        return false;

    uint32_t result1 = (~mask) & bcast;
    if( ((~mask)^result1) != 0 )   // Overlapped mask and bcast
        return false;

    result1 = mask & addr;
    uint32_t result2 = mask & bcast;
    if( (result1^result2) != 0 ) // addr and bcast in different networks
        return false;

    return true;
}

std::vector<std::tuple<int, std::string, std::string>> Tool::getActiveProcesses()
{
    char errbuf[_POSIX2_LINE_MAX];
    int nentries = 0;
    char **args;
    char **ptr;
    char *buf = nullptr;
    size_t size = 0, pos = 0, len = 0, curlen=0; ;
    std::vector<std::tuple<int, std::string, std::string>> vect_procs;

    kvm_t *kernel = kvm_openfiles(NULL, NULL, NULL, O_RDONLY, errbuf);
    if(kernel == nullptr)
    {
        LOG_S(ERROR) << "Error in getActiveProcesses: kvm_openfiles failed";
        LOG_S(ERROR) << errbuf;
        return vect_procs;
    }
    struct kinfo_proc *kinfo = kvm_getprocs(kernel, KERN_PROC_PROC, 0, &nentries);
    if(kinfo == nullptr)
    {
        LOG_S(ERROR) << "Error in getActiveProcesses: kvm_getprocs returns NULL";
        kvm_close(kernel);
        return vect_procs;
    }

    for (int i = 0; i < nentries; ++i)
    {
// Trying to get arguments of the process
        args = kvm_getargv(kernel, &kinfo[i], 0);
        if( (args != NULL) && (*args != NULL) && (**args != '\0') )
        {
            size = 0;
            for (ptr = args; *ptr; ptr++)
            {
                size += strlen(*ptr)+1;
            }
            size += 2;
            buf = new char[size]{};
            pos = 0;
            for (ptr = args; *ptr; ptr++)
            {
                len = strlen(*ptr)+1;
                curlen = strlen(buf);
                if(curlen>0)
                {
                    buf[curlen] = ' ';
                    buf[curlen+1] = 0;
                }
                memcpy(buf+pos, *ptr, len);
                pos += len;
            }
        }
// Put process info into return vector
        if(buf != nullptr)
        {
            vect_procs.push_back(std::make_tuple(kinfo[i].ki_pid, kinfo[i].ki_comm, buf));
            delete[](buf);
            buf = nullptr;
        }
        else
        {
            vect_procs.push_back(std::make_tuple(kinfo[i].ki_pid, kinfo[i].ki_comm, ""));
        }
    }

    kvm_close(kernel);
    return vect_procs;
}

bool Tool::isDHCPEnabled(std::string ifname)
{
    std::vector<std::tuple<int, std::string, std::string>> procs = getActiveProcesses();
    bool found=false;
    for(auto &p : procs)
    {
        if(get<1>(p) == DHCP_CLIENT_PROCESS)
        {
            if(get<2>(p).find(ifname) != std::string::npos)
            {
                found = true;
                break;
            }
        }
    }
    return found;
}

int Tool::getDHCPClientPid(std::string ifname)
{
    std::vector<std::tuple<int, std::string, std::string>> procs = getActiveProcesses();
    int pid = 0;
    for(auto &p : procs)
    {
        if(get<1>(p) == DHCP_CLIENT_PROCESS)
        {
            if(get<2>(p).find(ifname) != std::string::npos)
            {
                pid = get<0>(p);
                break;
            }
        }
    }
    return pid;
}

bool Tool::termDHCPClient(std::string ifname, short signal) // signal = SIGTERM (default), SIGKILL
{
    int pid = getDHCPClientPid(ifname);
    if(pid>0)
    {
        LOG_S(INFO) << "Sending signal " << signal << " to pid " << pid;
        if(kill(pid, signal) != 0)
        {
            LOG_S(ERROR) << "Error in termDHCPClient: cannot send signal " << signal << " to process " << pid;
            LOG_S(ERROR) << strerror(errno);
            return false;
        }
    }
    else
    {
        LOG_S(ERROR) << "Error in termDHCPClient: cannot find DHCP client running for interface " << ifname;
        return false;
    }
    return true;
}
bool Tool::isMediaStatusSupported(std::string ifname)
{
    for(auto prefix : MEDIA_BL_PREFIXES)
    {
        if(ifname.starts_with(prefix))
            return false;
    }
    return true;
}

std::unique_ptr<struct ifmediareq> Tool::getMediaState(std::string ifname)
{
    bool xmedia = true;
    std::unique_ptr<struct ifmediareq> ifmr = std::make_unique<struct ifmediareq>();
    std::unique_ptr<int[]> media_list;

    if(!isMediaStatusSupported(ifname))
        return ifmr;

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);

    memset(ifmr.get(), 0, sizeof(struct ifmediareq));
    strlcpy(ifmr.get()->ifm_name, ifname.c_str(), sizeof(ifmr.get()->ifm_name));

    if (ioctl(sock.handle(), SIOCGIFXMEDIA, (caddr_t)ifmr.get()) < 0)
        xmedia = false;
    if (!xmedia && ioctl(sock.handle(), SIOCGIFMEDIA, (caddr_t)ifmr.get()) < 0)
    {
        LOG_S(WARNING) << "Warning: Interface " << ifname << " doesn't support SIOCGIF(X)MEDIA";
        sock.close();
        return ifmr;
    }

    if (ifmr->ifm_count != 0)
    {
        media_list = std::make_unique<int[]>(ifmr->ifm_count);
        ifmr->ifm_ulist = &media_list[0];

        if (xmedia)
        {
            if (ioctl(sock.handle(), SIOCGIFXMEDIA, (caddr_t)ifmr.get()) < 0)
            {
                LOG_S(ERROR) << "Error in getMediaState: SIOCGIFXMEDIA ioctl failed for interface " << ifname;
            }
        }
        else
        {
            if (ioctl(sock.handle(), SIOCGIFMEDIA, (caddr_t)ifmr.get()) < 0)
            {
                LOG_S(ERROR) << "Error in getMediaState: SIOCGIFMEDIA ioctl failed for interface " << ifname;
            }
        }
    }
    sock.close();
    return ifmr;
}

MediaStatus Tool::getMediaStatus(std::string ifname)
{
    MediaStatus status = MediaStatus::UNKNOWN;
    std::unique_ptr<struct ifmediareq> ifmr = Tool::getMediaState(ifname);
    if(ifmr==nullptr)
        return status;

    if (ifmr->ifm_status & IFM_AVALID)
    {
        switch (IFM_TYPE(ifmr->ifm_active))
        {
            case IFM_ETHER:
            case IFM_ATM:
                if (ifmr->ifm_status & IFM_ACTIVE)
                    status = MediaStatus::ACTIVE;
                else
                    status = MediaStatus::NO_CARRIER;
                break;
            case IFM_IEEE80211:
                if (ifmr->ifm_status & IFM_ACTIVE)
                {
                    /* NB: only sta mode associates */
                    if (IFM_OPMODE(ifmr->ifm_active) == IFM_IEEE80211_STA)
                        status = MediaStatus::ASSOCIATED;
                    else
                        status = MediaStatus::RUNNING;
                }
                else
                    status = MediaStatus::NO_CARRIER;
                break;
        }
    }
    return status;
}

// D10/D9: moved out of NmWorkerIeee80211::execCmdScan() so it can also be
// called from NmWorkerWpa::wpaConnectCmd() before DISCONNECT/REASSOCIATE, to
// guarantee the kernel scan cache wpa_supplicant's own re-scan logic falls
// back to (via driver_bsd's SCAN_CHECK) is actually fresh, not up to 60s old.
// flush (D17 recovery): adds IEEE80211_IOC_SCAN_FLUSH. A scan requested while
// the vap is in INIT (e.g. right after a deauth) is only stored, and the
// INIT -> SCAN transition always runs it through ieee80211_check_scan()
// (sys/net80211/ieee80211_sta.c, IEEE80211_FEXT_SCANREQ). If the last scan
// ended less than iv_scanvalid (60 s) ago, the cache counts as "hot" and with
// NOPICK the scan ends at once without scanning - even though entering INIT
// has just emptied the cache. The hot-cache shortcut is skipped with
// IEEE80211_SCAN_FLUSH (ieee80211_scan_sw.c, ieee80211_swscan_check_scan()),
// so the scan is real. Only for callers that know the cache is empty anyway:
// flushing a filled cache would drop entries wpa_supplicant may be using.
ActiveScanResult Tool::runActiveScanAndWait(const std::string& ifname, bool flush)
{
    const auto scan_start = std::chrono::steady_clock::now();
    struct ieee80211_scan_req sr;
    struct ieee80211req ireq;
    int i=0;
    const int IMAX=200;
    const short READ_TIMEOUT=5;
    const short BUFSIZE = 2048;
    struct if_announcemsghdr *ifan;
    struct rt_msghdr *rtm;
    struct timeval tv;
    tv.tv_sec = READ_TIMEOUT;
    tv.tv_usec = 0;

    std::unique_ptr<char[]> buf = std::make_unique<char[]>(BUFSIZE);
    sockpp::socket sock = sockpp::socket::create(PF_ROUTE, SOCK_RAW);
    // TODO: use sockpp method of setting the options
    setsockopt(sock.handle(), SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);
    setsockopt(sock.handle(), SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof tv);

    memset(buf.get(), 0, BUFSIZE);
    memset(&ireq, 0, sizeof(ireq));
    strlcpy(ireq.i_name, ifname.c_str(), sizeof(ireq.i_name));
    ireq.i_type = IEEE80211_IOC_SCAN_REQ;

    memset(&sr, 0, sizeof(sr));
    sr.sr_flags = IEEE80211_IOC_SCAN_ACTIVE
            | IEEE80211_IOC_SCAN_NOPICK
            | IEEE80211_IOC_SCAN_ONCE;
    if(flush)
        sr.sr_flags |= IEEE80211_IOC_SCAN_FLUSH;
    sr.sr_duration = IEEE80211_IOC_SCAN_FOREVER;
    // D14 fix: with a scan-offload driver (iwlwifi via LinuxKPI), n_ssids==0
    // is treated as cfg80211's "forced passive" convention, not "broadcast
    // probe every SSID" the way native net80211 drivers treat it - a passive
    // scan only finds an AP if it happens to beacon while the radio is
    // listening on its channel, missing it a meaningful fraction of the
    // time. One zero-length (wildcard) SSID requests an active broadcast
    // probe instead, same as wpa_supplicant's own scans already do.
    sr.sr_nssid = 1;
    sr.sr_ssid[0].len = 0;

    ireq.i_data = &sr;
    ireq.i_len = sizeof(sr);

    // D15: wpa_supplicant's driver_bsd writes the media word back on every scan
    // and association; while associated, net80211 reports the active media
    // (e.g. "MCS mode 11ng") as the current one, so the desired mode gets fixed
    // to the current band and net80211 scans only that band. Resetting it to
    // autoselect only changes vap->iv_des_mode (no reassociation). Best-effort
    // and silent: this only matters for native net80211 drivers (iwx, iwm,
    // ...) - scan-offload drivers like iwlwifi via LinuxKPI ignore the
    // kernel's channel list entirely, so this is a harmless no-op there.
    {
        struct ifmediareq ifmr;
        memset(&ifmr, 0, sizeof(ifmr));
        strlcpy(ifmr.ifm_name, ifname.c_str(), sizeof(ifmr.ifm_name));
        if (ioctl(sock.handle(), SIOCGIFMEDIA, &ifmr) == 0
            && IFM_TYPE(ifmr.ifm_current) == IFM_IEEE80211
            && (ifmr.ifm_current & IFM_OMASK) == 0                 // station mode only
            && (IFM_SUBTYPE(ifmr.ifm_current) != IFM_AUTO || IFM_MODE(ifmr.ifm_current) != IFM_AUTO))
        {
            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
            ifr.ifr_media = IFM_IEEE80211 | IFM_AUTO;              // = "ifconfig wlan0 media autoselect"
            if (ioctl(sock.handle(), SIOCSIFMEDIA, &ifr) != 0)
                LOG_S(WARNING) << "runActiveScanAndWait: cannot reset media to autoselect on " << ifname << ": " << strerror(errno);
        }
    }

    if (ioctl(sock.handle(), SIOCS80211, &ireq) != 0)
    {
        LOG_S(ERROR) << "ioctl error in runActiveScanAndWait - scan request refused for " << ifname;
        sock.close();
        return ActiveScanResult::FAILED;
    }

    do {
        if (read(sock.handle(), buf.get(), BUFSIZE) < 0)
        {
            // Most commonly the 5s SO_RCVTIMEO (READ_TIMEOUT) firing because
            // no scan-done message arrived in time.
            LOG_S(ERROR) << "Error in runActiveScanAndWait - cannot read from PF_ROUTE socket";
            sock.close();
            return ActiveScanResult::FAILED;
        }
        rtm = (struct rt_msghdr *) buf.get();
        if (rtm->rtm_version != RTM_VERSION)
        {
            LOG_S(ERROR) << "Error in runActiveScanAndWait: RTM version mismatch, expected " << RTM_VERSION << " got " << rtm->rtm_version;
            sock.close();
            return ActiveScanResult::PROTOCOL_ERROR;
        }
        ifan = (struct if_announcemsghdr *) rtm;
        i++;
    } while ((rtm->rtm_type != RTM_IEEE80211 || ifan->ifan_what != RTM_IEEE80211_SCAN || ifname != ifan->ifan_name) && i<=IMAX);

    sock.close();

    if(i>IMAX)
    {
        LOG_S(ERROR) << "Timeout waiting for scan-done response from PF_ROUTE socket for " << ifname;
        return ActiveScanResult::FAILED;
    }

    // D16b/D17: a real scan of all channels takes about 1 s or more; a
    // scan-done after a few ms means net80211 answered from its cache
    LOG_S(INFO) << "runActiveScanAndWait: scan of " << ifname << (flush ? " (flush)" : "")
                << " done after " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - scan_start).count() << " ms";
    return ActiveScanResult::COMPLETED;
}

std::string Tool::getMediaDesc(std::string ifname)
{
    std::string str_desc;
    std::unique_ptr<struct ifmediareq> ifmr = Tool::getMediaState(ifname);
    if(ifmr==nullptr)
        return str_desc;

    str_desc += getDescWord(ifmr->ifm_current, 1);

    if (ifmr->ifm_active != ifmr->ifm_current)
    {
        str_desc += " (";
        str_desc += getDescWord(ifmr->ifm_active, 0);
        str_desc += ")";
    }

    return str_desc;
}

// ifconfig code is used here
std::string Tool::getDescWord(int ifmw, int print_toptype)
{
    std::string str_desc_word;
    struct ifmedia_description *desc;
    struct ifmedia_description *desc1;
    struct ifmedia_type_to_subtype *ttos;
    int seen_option = 0;
    bool found = false;

    /* Find the top-level interface type. */
//    desc = get_toptype_desc(ifmw);
    for (desc = ifm_type_descriptions; desc->ifmt_string != NULL; desc++)
    {
        if (IFM_TYPE(ifmw) == desc->ifmt_word)
            break;
    }

//    ttos = get_toptype_ttos(ifmw);
    for (desc1 = ifm_type_descriptions, ttos = ifmedia_types_to_subtypes;
        desc1->ifmt_string != NULL; desc1++, ttos++)
    {
        if (IFM_TYPE(ifmw) == desc1->ifmt_word)
            break;
    }

    if (desc->ifmt_string == NULL)
    {
        return str_desc_word;
    }
    else if (print_toptype)
    {
        str_desc_word += std::string(desc->ifmt_string);
    }
    /* Find subtype. */
//    desc = get_subtype_desc(ifmw, ttos);
    for (int i = 0; ttos->subtypes[i].desc != NULL; i++)
    {
        if (ttos->subtypes[i].alias>0)
            continue;
        desc = nullptr;
        found = false;
        for (desc = ttos->subtypes[i].desc; desc->ifmt_string != NULL; desc++)
        {
            if (IFM_SUBTYPE(ifmw) == desc->ifmt_word)
            {
                found = true;
                break;
            }
        }
        if(found)
            break;
    }

    if (desc == nullptr)
    {
        return str_desc_word;
    }

    if (print_toptype)
        str_desc_word += " ";

    if(desc->ifmt_string != NULL)
        str_desc_word += std::string(desc->ifmt_string);

    if (print_toptype)
    {
//        desc = get_mode_desc(ifmw, ttos);
        for (int i = 0; ttos->modes[i].desc != NULL; i++)
        {
            if (ttos->modes[i].alias)
                continue;
            desc = nullptr;
            found = false;
            for (desc = ttos->modes[i].desc; desc->ifmt_string != NULL; desc++)
            {
                if (IFM_MODE(ifmw) == desc->ifmt_word)
                {
                    found = true;
                    break;
                }
            }
            if(found)
                break;
        }
        if (desc != nullptr && desc->ifmt_string != NULL && strcasecmp("autoselect", desc->ifmt_string))
            str_desc_word += " mode " + std::string(desc->ifmt_string);
    }

    /* Find options. */
    for (int i = 0; ttos->options[i].desc != NULL; i++)
    {
        if (ttos->options[i].alias)
            continue;
        desc = nullptr;
        for (desc = ttos->options[i].desc; desc->ifmt_string != NULL; desc++)
        {
            if (ifmw & desc->ifmt_word)
            {
                if (seen_option == 0)
                    str_desc_word += " <";
                if(seen_option++ > 0)
                    str_desc_word += ",";
                str_desc_word += std::string(desc->ifmt_string);
//                printf("%s%s", seen_option++ ? "," : "", desc->ifmt_string);
            }
        }
    }
    if(seen_option > 0)
        str_desc_word += ">";

    if (print_toptype && IFM_INST(ifmw) != 0)
    {
        str_desc_word += " instance ";
        str_desc_word += std::to_string(IFM_INST(ifmw));
    }
    return str_desc_word;
}

std::string Tool::getIfDriverName(const std::string& ifname)
{
    std::string driverName;
    unsigned int ifindex = if_nametoindex(ifname.c_str());

    if(ifindex == 0)
    {
        LOG_S(INFO) << "getIfDriverName: cannot get index of interface " << ifname;
        return driverName;
    }

    int mib[6] = { CTL_NET, PF_LINK, NETLINK_GENERIC, IFMIB_IFDATA, (int)ifindex, IFDATA_DRIVERNAME };
    size_t len = 0;

    if( (sysctl(mib, 6, nullptr, &len, nullptr, 0) < 0) || (len == 0) )
    {
        LOG_S(INFO) << "getIfDriverName: cannot get driver name length for interface " << ifname;
        return driverName;
    }

    std::vector<char> buf(len, 0);
    if(sysctl(mib, 6, buf.data(), &len, nullptr, 0) < 0)
    {
        LOG_S(INFO) << "getIfDriverName: cannot get driver name for interface " << ifname;
        return driverName;
    }

    driverName.assign(buf.data());
    return driverName;
}

std::string Tool::getIfDescription(const std::string& ifname)
{
    struct ifreq ifr;
    std::string description;
    std::vector<char> buf(1024, 0);

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));
    ifr.ifr_buffer.buffer = buf.data();
    ifr.ifr_buffer.length = buf.size();

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFDESCR, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot get description for interface " << ifname;
        sock.close();
        return description;
    }

    sock.close();
    description.assign(buf.data());
    return description;
}

int Tool::getIfMtu(const std::string& ifname)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(struct ifreq));
    strlcpy(ifr.ifr_name, ifname.c_str(), sizeof(ifr.ifr_name));

    sockpp::socket sock = sockpp::socket::create(AF_INET, SOCK_DGRAM);
    if (ioctl(sock.handle(), SIOCGIFMTU, (caddr_t)&ifr) < 0)
    {
        LOG_S(INFO) << "Cannot get MTU for interface " << ifname;
        sock.close();
        return 0;
    }

    sock.close();
    return ifr.ifr_mtu;
}

std::vector<JailParam> Tool::getJails()
{
    int jflags=0;
    std::vector<JailParam> vect_jails;

    JailParam::InitRequestParams();
    while(true)
    {
        std::unique_ptr<JailParam> pjail = std::make_unique<JailParam>();
        JailParam::Lastjid = pjail->GetJailParams(jflags);
        if(JailParam::Lastjid<0)
            break;
        vect_jails.push_back(*pjail.get());
    }
    if (errno != 0 && errno != ENOENT)
    {
        LOG_S(ERROR) << "Error in getJails, got from GetJailParams: " << jail_errmsg;
    }
    return vect_jails;
}

std::string Tool::getLastDHCPLeaseAddress(const std::string if_name)
{
    const std::string lease_file_name = DHCP_CLIENT_LEASES_FILE + if_name;
    const std::string param_start = "lease {";
    const std::string param_addr = "fixed-address";
    const char delim_close = '}';
    std::string strbuf = "";
    std::vector<std::string> leases;
    std::vector<std::string> lease_params;
    std::vector<std::string> param;
    std::string last_lease = "";
    std::string ret_addr = "127.0.0.1";

    std::ifstream file_stream(lease_file_name);
    while (std::getline(file_stream, strbuf, delim_close))
    {
        if( std::string lease=trimString(strbuf, '\n'); !lease.empty() )
            leases.push_back(lease);
    }
    file_stream.close();
    if(!leases.empty())
    {
        last_lease = leases[leases.size()-1];
        if(!last_lease.empty())
        {
            lease_params = splitString(last_lease);
            if(lease_params.size()>1)
            {
                if(lease_params[0] == param_start)
                {
                    for(unsigned int i=1; i<lease_params.size(); i++)
                    {
                        param = splitString(leftTrimString(lease_params[i]), ' ');
                        if(param.size()>1)
                        {
                            if(param[0] == param_addr)
                            {
                                ret_addr = rightTrimString(param[1], ';');     // fixed-address 192.168.211.66;
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    return ret_addr;
}

std::vector<std::string> Tool::splitString(const std::string str, const char delim)
{
    std::vector<std::string> ret_vect;
    std::string strbuf;
    std::stringstream ss(str);
    while (std::getline(ss, strbuf, delim))
    {
        ret_vect.push_back(strbuf);
    }
    return ret_vect;
}

std::string Tool::leftTrimString(const std::string str, const char delim)
{
    std::string_view str_view = str;
    if(str_view.empty())
        return std::string(str_view);
    str_view.remove_prefix(std::min(str.find_first_not_of(delim), str.size()));
    return std::string(str_view);
}

std::string Tool::rightTrimString(const std::string str, const char delim)
{
    std::string_view str_view = str;
    if(str_view.empty())
        return std::string(str_view);
    str_view.remove_suffix(std::min(str.size() - str.find_last_not_of(delim) - 1, str.size()));
    return std::string(str_view);
}

std::string Tool::trimString(const std::string str, const char delim)
{
    std::string_view str_view = str;
    if(str_view.empty())
        return std::string(str_view);
    str_view.remove_prefix(std::min(str.find_first_not_of(delim), str.size()));
    if(str_view.empty())
        return std::string(str_view);
    str_view.remove_suffix(std::min(str.size() - str.find_last_not_of(delim) - 1, str.size()));
    return std::string(str_view);
}

void Tool::initRandomGenerator()
{
    RANDOM_MT = std::mt19937(RANDOM_DEVICE());
    RND_DISTR = std::uniform_int_distribution<int>(1000000, 1999999);
}

int Tool::getRandomInt()
{
    return RND_DISTR(RANDOM_MT);
}

bool Tool::rotateConfigFile(const std::string file_name, const int num_backups, const std::string delim)
{
    std::string rc_file_name1;
    std::string rc_file_name2;
    bool error = false;
    if(num_backups<=0)
        return true;
    rc_file_name1 = file_name + delim + std::to_string(num_backups);
    try
    {
        if(std::filesystem::exists(rc_file_name1))
        {
            LOG_S(INFO) << "rotateConfigFile: Removing " << rc_file_name1 << " during " << file_name << " file rotation";
            std::filesystem::remove(rc_file_name1);
        }
    }
    catch(std::exception& e)
    {
        LOG_S(WARNING) << "Exception in rotateConfigFile: " << e.what();
    }
    for(short i=num_backups; i>1; i--)
    {
        rc_file_name1 = file_name + delim + std::to_string(i-1);
        rc_file_name2 = file_name + delim + std::to_string(i);
        try
        {
            if(std::filesystem::exists(rc_file_name1))
            {
                LOG_S(INFO) << "rotateConfigFile: Moving " << rc_file_name1 << " to " << rc_file_name2 << " during " << file_name << " file rotation";
                std::filesystem::copy(rc_file_name1, rc_file_name2);
                std::filesystem::remove(rc_file_name1);
            }
        }
        catch(std::exception& e)
        {
            LOG_S(WARNING) << "Exception in rotateConfigFile: " << e.what();
            error = true;
        }
    }
    try
    {
        LOG_S(INFO) << "rotateConfigFile: Copy " << file_name << " to " << rc_file_name2 << " during " << file_name << " file rotation";
        std::filesystem::copy(file_name, rc_file_name1);
    }
    catch (std::exception& e)
    {
        LOG_S(WARNING) << "Exception in rotateConfigFile: " << e.what();
        error = true;
    }
    return !error;
}

bool Tool::isValidIfName(const std::string& name)
{
    if(name.empty() || name.size() >= IFNAMSIZ)
        return false;
    if(!isalpha((unsigned char)name[0]))
        return false;
    for(unsigned char c : name)
    {
        if(!(isalnum(c) || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool Tool::isValidIpAddr(const std::string& addr)
{
    struct in_addr a4;
    struct in6_addr a6;
    if(addr.empty())
        return false;
    return (inet_pton(AF_INET, addr.c_str(), &a4) == 1) || (inet_pton(AF_INET6, addr.c_str(), &a6) == 1);
}

bool Tool::isValidName(const std::string& name)
{
    if(name.empty() || name.size() > 64)
        return false;
    for(unsigned char c : name)
    {
        if(!(isalnum(c) || c == '_'))
            return false;
    }
    return true;
}

bool Tool::isValidRcWord(const std::string& word)
{
    if(word.empty() || word.size() > 64)
        return false;
    for(unsigned char c : word)
    {
        if(!(isalnum(c) || c == ' ' || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool Tool::isValidDomainName(const std::string& name)
{
    if(name.empty() || name.size() > 253)
        return false;
    for(unsigned char c : name)
    {
        if(!(isalnum(c) || c == '.' || c == '-' || c == '_'))
            return false;
    }
    return true;
}

bool Tool::isValidWpaParamName(const std::string& name)
{
    if(name.empty() || name.size() > 64)
        return false;
    for(unsigned char c : name)
    {
        if(!(islower(c) || isdigit(c) || c == '_'))
            return false;
    }
    return true;
}

std::string Tool::hideSecrets(const std::string& text)
{
    static const char* markers[] = { "psk", "wep_key", "password", "passphrase" };
    std::string lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
    size_t cut = std::string::npos;
    for(const char* m : markers)
    {
        size_t pos = lower.find(m);
        if(pos != std::string::npos && (cut == std::string::npos || pos < cut))
            cut = pos;
    }
    if(cut == std::string::npos)
        return text;
    return text.substr(0, cut) + "<secret hidden>";
}