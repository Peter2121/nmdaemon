#pragma once

#include <string>
#include "json/json.hpp"

const std::string JSON_PARAM_SCOPE = "SCOPE";
const std::string JSON_PARAM_CMD = "CMD";
const std::string JSON_PARAM_DATA = "DATA";
const std::string JSON_PARAM_EVENT = "EVENT";
const std::string JSON_PARAM_SOCKET = "SOCKET";
const std::string JSON_PARAM_REQUEST = "REQUEST";
const std::string JSON_PARAM_RESULT = "RESULT";
const std::string JSON_PARAM_SUCC = "SUCCESS";
const std::string JSON_PARAM_ERR = "ERROR";
const std::string JSON_PARAM_NOTFOUND = "NOT FOUND";
const std::string JSON_PARAM_BUSY = "BUSY";
// D16a: WPA_CONNECT is still in progress (wpa_supplicant keeps retrying an
// enabled network indefinitely rather than actually failing) - not SUCCESS,
// but not an error either.
const std::string JSON_PARAM_CONNECTING = "CONNECTING";
const std::string JSON_PARAM_EXISTS = "EXISTS";
const std::string JSON_PARAM_MEMBERS = "MEMBERS";
const std::string JSON_PARAM_DHCP = "DHCP";
const std::string JSON_DATA_ERR_INVALID_REQUEST = "INVALID REQUEST";
const std::string JSON_DATA_ERR_NOT_IMPLEMENTED = "NOT IMPLEMENTED";
const std::string JSON_DATA_ERR_INVALID_COMMAND = "INVALID COMMAND";
const std::string JSON_DATA_ERR_INTERNAL_ERROR = "INTERNAL ERROR";
const std::string JSON_DATA_ERR_AUTH_FAILED = "AUTHENTICATION FAILED";
const std::string JSON_DATA_ERR_NOT_AVAILABLE = "NOT AVAILABLE";
const std::string JSON_DATA_ERR_DRV_REQ_FAILED = "DRIVER REQUEST FAILED";
const std::string JSON_DATA_ERR_NO_DATA = "NO DATA";
// D4c: WPA_CONNECT-specific reasons for an otherwise-ambiguous ERROR -
// distinguishes "never got back to wpa_state=COMPLETED at all" from
// "got to COMPLETED, but for a different network than the one requested"
// (e.g. wpa_supplicant fell back to the previously-connected network).
const std::string JSON_DATA_ERR_TIMEOUT = "TIMEOUT";
const std::string JSON_DATA_ERR_NETID_MISMATCH = "NETID MISMATCH";
const std::string JSON_PARAM_ADDR_TYPE = "ADDRESS TYPE";
const std::string JSON_PARAM_ADDR_PRIMARY = "PRIMARY";
const std::string JSON_PARAM_ADDR_RUNNING = "RUNNING";
const std::string JSON_PARAM_IPV4_ADDR = "IPV4 ADDRESS";
const std::string JSON_PARAM_IPV6_ADDR = "IPV6 ADDRESS";
const std::string JSON_PARAM_LINK_ADDR = "LINK ADDRESS";
const std::string JSON_PARAM_HWADDR = "HARDWARE ADDRESS";
const std::string JSON_PARAM_IPV4_MASK = "IPV4 SUBNET MASK";
const std::string JSON_PARAM_IPV6_MASK = "IPV6 SUBNET MASK";
const std::string JSON_PARAM_IPV4_BCAST = "IPV4 BROADCAST ADDRESS";
const std::string JSON_PARAM_IPV6_BCAST = "IPV6 BROADCAST ADDRESS";
const std::string JSON_PARAM_IPV4_GW = "IPV4 GATEWAY";
const std::string JSON_PARAM_IPV6_GW = "IPV6 GATEWAY";
const std::string JSON_PARAM_IF_NAME = "INTERFACE NAME";
const std::string JSON_PARAM_IF_TYPE = "INTERFACE TYPE";
const std::string JSON_PARAM_IF_TYPE_TUN = "TUN";
const std::string JSON_PARAM_IF_TYPE_TAP = "TAP";
const std::string JSON_PARAM_IF_TYPE_EPAIR = "EPAIR";
const std::string JSON_PARAM_IF_TYPE_BRIDGE = "BRIDGE";
const std::string JSON_PARAM_IF_TYPE_LAGG = "LAGG";
const std::string JSON_PARAM_LAGG_TYPE = "LAGG TYPE";
const std::string JSON_PARAM_LAGG_TYPE_ETHERNET = "ETHERNET";
const std::string JSON_PARAM_LAGG_TYPE_INFINIBAND = "INFINIBAND";
const std::string JSON_PARAM_LAGG_PROTO = "LAGG PROTOCOL";
const std::string JSON_PARAM_LAGG_PROTO_FAILOVER = "FAILOVER";
const std::string JSON_PARAM_LAGG_PROTO_LACP = "LACP";
const std::string JSON_PARAM_LAGG_PROTO_LOADBALANCE = "LOADBALANCE";
const std::string JSON_PARAM_LAGG_PROTO_ROUNDROBIN = "ROUNDROBIN";
const std::string JSON_PARAM_LAGG_PROTO_BROADCAST = "BROADCAST";
const std::string JSON_PARAM_LAGG_PROTO_NONE = "NONE";
const std::string JSON_PARAM_LAGG_ROUNDROBIN_LIMIT="RR_LIMIT";
const std::string JSON_PARAM_LAGG_MASTER = "MASTER";
const std::string JSON_PARAM_TXCSUM_IPV4 = "TXCSUM";
const std::string JSON_PARAM_TXCSUM_IPV6 = "TXCSUM6";
const std::string JSON_PARAM_ON = "ON";
const std::string JSON_PARAM_OFF = "OFF";
const std::string JSON_PARAM_FILTER = "FILTER";
const std::string JSON_PARAM_MODE = "MODE";
const std::string JSON_PARAM_INCLUDE = "INCLUDE";
const std::string JSON_PARAM_EXCLUDE = "EXCLUDE";
const std::string JSON_PARAM_RT_NAME = "ROUTE NAME";
const std::string JSON_PARAM_MTU = "MTU";
const std::string JSON_PARAM_DHCP_ENABLED = "DHCP_ENABLED";
const std::string JSON_PARAM_ADDRESSES = "ADDRESSES";
const std::string JSON_PARAM_INTERFACES = "INTERFACES";
const std::string JSON_PARAM_ROUTES = "ROUTES";
const std::string JSON_PARAM_NETWORK = "NETWORK";
const std::string JSON_PARAM_NETWORKS = "NETWORKS";
const std::string JSON_PARAM_SSID = "SSID";
const std::string JSON_PARAM_BSSID = "BSSID";
const std::string JSON_PARAM_MESHID = "MESHID";
const std::string JSON_PARAM_CHANNEL = "CHANNEL";
const std::string JSON_PARAM_MAX_RATE = "MAX_RATE";
const std::string JSON_PARAM_SIGNAL = "SIGNAL";
const std::string JSON_PARAM_NOISE = "NOISE";
const std::string JSON_PARAM_CAPS = "CAPS";
const std::string JSON_PARAM_IES = "IES";
const std::string JSON_PARAM_PSK = "PSK";
const std::string JSON_PARAM_NETID = "NETID";
const std::string JSON_PARAM_STATUS = "STATUS";
const std::string JSON_PARAM_MEDIA = "MEDIA";
const std::string JSON_PARAM_DRIVER_NAME = "DRIVER NAME";
const std::string JSON_PARAM_DESCRIPTION = "DESCRIPTION";
const std::string JSON_PARAM_UP = "UP";
const std::string JSON_PARAM_RUNNING = "RUNNING";
const std::string JSON_PARAM_NET_PARAM_NAME = "PARAM_NAME";
const std::string JSON_PARAM_NET_PARAM_VALUE = "PARAM_VALUE";
const std::string JSON_PARAM_NET_PARAM_QUOTES = "PARAM_QUOTES";
const std::string JSON_PARAM_PROFILE = "PROFILE";
const std::string JSON_PARAM_DETAILS = "DETAILS";
const std::string JSON_DATA_ENABLED = "ENABLED";
const std::string JSON_DATA_DISABLED = "DISABLED";
const std::string JSON_PARAM_FLAGS = "FLAGS";
const std::string JSON_DATA_RTFLAG_UP = "UP";
const std::string JSON_DATA_RTFLAG_GATEWAY = "GATEWAY";
const std::string JSON_DATA_RTFLAG_HOST = "HOST";
const std::string JSON_DATA_RTFLAG_REJECT = "REJECT";
const std::string JSON_DATA_RTFLAG_DYNAMIC = "DYNAMIC";
const std::string JSON_DATA_RTFLAG_MODIFIED = "MODIFIED";
const std::string JSON_DATA_RTFLAG_LLINFO = "LLINFO";
const std::string JSON_DATA_RTFLAG_STATIC = "STATIC";
const std::string JSON_DATA_RTFLAG_BLACKHOLE = "BLACKHOLE";
const std::string JSON_DATA_RTFLAG_FIXEDMTU = "FIXEDMTU";
const std::string JSON_DATA_RTFLAG_PINNED = "PINNED";
const std::string JSON_DATA_RTFLAG_LOCAL = "LOCAL";
const std::string JSON_DATA_RTFLAG_BROADCAST = "BROADCAST";
const std::string JSON_DATA_RTFLAG_MULTICAST = "MULTICAST";
const std::string JSON_DATA_RTFLAG_STICKY = "STICKY";
const std::string JSON_DATA_WPA_PROFILE_OPEN = "OPEN";
const std::string JSON_DATA_WPA_PROFILE_WEP = "WEP";
const std::string JSON_DATA_WPA_PROFILE_WPA_PSK = "WPA-PSK";
const std::string JSON_DATA_WPA_PROFILE_WPA2_PSK = "WPA2-PSK";
const std::string JSON_DATA_DHCP_STATUS = "DHCP STATUS";
const std::string JSON_PARAM_ID = "ID";
const std::string JSON_PARAM_NAME = "NAME";
const std::string JSON_PARAM_HOSTNAME = "HOSTNAME";
const std::string JSON_PARAM_PATH = "PATH";
const std::string JSON_PARAM_JAILS = "JAILS";
const std::string JSON_PARAM_JAIL = "JAIL";
const std::string JSON_PARAM_NAMESERVERS = "NAMESERVERS";
const std::string JSON_PARAM_SEARCH_DOMAINS = "SEARCH DOMAINS";
const std::string JSON_PARAM_HOST_DOMAIN = "DOMAIN";

// RTM_IEEE80211 kernel event fields (see NmWorkerIeee80211's routing-socket
// monitor). JSON_PARAM_LINK_ADDR/CHANNEL/MODE/ON/OFF/IF_NAME above are
// reused where their existing meaning already fits.
const std::string JSON_PARAM_FREQUENCY = "FREQUENCY";
const std::string JSON_PARAM_CHAN_FLAGS = "CHANNEL FLAGS";
const std::string JSON_PARAM_COUNT = "COUNT";
const std::string JSON_PARAM_CAC_TYPE = "CAC TYPE";
const std::string JSON_PARAM_CIPHER = "CIPHER";
const std::string JSON_PARAM_KEY_INDEX = "KEY INDEX";
const std::string JSON_PARAM_KEY_RSC = "KEY RSC";
const std::string JSON_PARAM_FRAME_RSC = "FRAME RSC";
const std::string JSON_PARAM_SRC_ADDR = "SOURCE ADDRESS";
const std::string JSON_PARAM_DST_ADDR = "DESTINATION ADDRESS";
const std::string JSON_PARAM_COUNTRY_CODE = "COUNTRY CODE";
const std::string JSON_PARAM_RADIO_STATE = "RADIO STATE";
const std::string JSON_DATA_CAC_START = "START";
const std::string JSON_DATA_CAC_STOP = "STOP";
const std::string JSON_DATA_CAC_RADAR = "RADAR";
const std::string JSON_DATA_CAC_EXPIRE = "EXPIRE";

const nlohmann::json JSON_RESULT_SUCCESS = { { JSON_PARAM_RESULT, JSON_PARAM_SUCC } };
const nlohmann::json JSON_RESULT_ERR = { { JSON_PARAM_RESULT, JSON_PARAM_ERR } };
const nlohmann::json JSON_RESULT_NOTFOUND = { { JSON_PARAM_RESULT, JSON_PARAM_NOTFOUND } };
const nlohmann::json JSON_RESULT_NOTAVAIL = { { JSON_PARAM_RESULT, JSON_DATA_ERR_NOT_AVAILABLE } };
const nlohmann::json JSON_RESULT_AUTH_FAILED = { { JSON_PARAM_RESULT, JSON_DATA_ERR_AUTH_FAILED } };
const nlohmann::json JSON_RESULT_DRV_REQ_FAILED = { { JSON_PARAM_RESULT, JSON_DATA_ERR_DRV_REQ_FAILED } };
const nlohmann::json JSON_RESULT_BUSY = { { JSON_PARAM_RESULT, JSON_PARAM_BUSY } };
const nlohmann::json JSON_RESULT_EXISTS = { { JSON_PARAM_RESULT, JSON_PARAM_EXISTS } };
const nlohmann::json JSON_RESULT_NO_DATA = { { JSON_PARAM_RESULT, JSON_PARAM_ERR }, { JSON_PARAM_ERR, JSON_DATA_ERR_NO_DATA } };


