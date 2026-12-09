#ifndef NMWORKERWPA_H
#define NMWORKERWPA_H

#include <unistd.h>
#include <sys/socket.h>
#include <net/route.h>
#include <filesystem>
#include <sstream>
#include <vector>
#include <algorithm>
#include <string_view>
#include <thread>
#include <atomic>
//#define LOGURU_WITH_STREAMS 1
#include "loguru/loguru.hpp"
//#define LIBASYNC_STATIC
#include "async++.h"
#include "sockpp/socket.h"
#include "sockpp/unix_dgram_socket.h"
#include "sockpp/version.h"
#include "nmworkerbase.h"
#include "addressgroup.h"
#include "tool.h"
#include "wpasocket.h"

namespace fs = std::filesystem;

class WpaCommunicationException : public std::exception
{
protected:
    std::string Info;

public:
    WpaCommunicationException(std::string info) : Info(info) {}
    // D13 fix: this used to not be "const noexcept", so it didn't actually
    // override std::exception::what() - a caller holding a std::exception&
    // (e.g. the dispatcher's generic catch) got the base class's generic
    // "std::exception" instead of Info, hiding the real error in the log.
    const char *what() const noexcept override
    {
        return Info.c_str();
    }
};

class NmWorkerWpa : public NmWorkerBase
{
protected:
    static constexpr NmCommand Cmds[] =
    {
        { NmScope::WPA, NmCmd::WPA_LIST_IF },
        { NmScope::WPA, NmCmd::WPA_LIST },
        { NmScope::WPA, NmCmd::WPA_LIST_ASYNC },
        { NmScope::WPA, NmCmd::WPA_LIST_RESULTS },
        { NmScope::WPA, NmCmd::WPA_SCAN },
        { NmScope::WPA, NmCmd::WPA_SCAN_ASYNC },
        { NmScope::WPA, NmCmd::WPA_SCAN_RESULTS },
        { NmScope::WPA, NmCmd::WPA_STATUS },
        { NmScope::WPA, NmCmd::WPA_SETPSK },
        { NmScope::WPA, NmCmd::WPA_SETPARAM },
        { NmScope::WPA, NmCmd::WPA_CONNECT },
        { NmScope::WPA, NmCmd::WPA_CONNECT_ASYNC },
        { NmScope::WPA, NmCmd::WPA_DISCONNECT },
        { NmScope::WPA, NmCmd::WPA_REASSOC },
        { NmScope::WPA, NmCmd::WPA_ADD },
        { NmScope::WPA, NmCmd::WPA_REMOVE },
        { NmScope::WPA, NmCmd::WPA_RESET },
        { NmScope::WPA, NmCmd::WPA_SAVE },
        { NmScope::WPA, NmCmd::WPA_ENABLE },
        { NmScope::WPA, NmCmd::WPA_DISABLE },
        { NmScope::WPA, NmCmd::WPA_SET_BSSID },
        { NmScope::WPA, NmCmd::WPA_SELECT },
        { NmScope::WPA, NmCmd::SUBSCRIBE },
        { NmScope::WPA, NmCmd::UNSUBSCRIBE }
    };

    static inline const std::string COMMAND_LIST = "LIST_NETWORKS";
    static inline const std::string COMMAND_SCAN = "SCAN";
    static inline const std::string COMMAND_SCAN_RESULTS = "SCAN_RESULTS";
    static inline const std::string COMMAND_PING = "PING";
    static inline const std::string COMMAND_STATUS = "STATUS";
    static inline const std::string COMMAND_ADD = "ADD_NETWORK";
    static inline const std::string COMMAND_SET = "SET_NETWORK";
    static inline const std::string COMMAND_GET = "GET_NETWORK";
    static inline const std::string COMMAND_SELECT = "SELECT_NETWORK";
    static inline const std::string COMMAND_REMOVE = "REMOVE_NETWORK";
    static inline const std::string COMMAND_ATTACH = "ATTACH";
    static inline const std::string COMMAND_DISCONNECT = "DISCONNECT";
    static inline const std::string COMMAND_REASSOCIATE = "REASSOCIATE";
    static inline const std::string COMMAND_FLUSH = "FLUSH";
    static inline const std::string COMMAND_RECONFIGURE = "RECONFIGURE";
    static inline const std::string COMMAND_SAVE = "SAVE_CONFIG";
    static inline const std::string COMMAND_ENABLE = "ENABLE_NETWORK";
    static inline const std::string COMMAND_DISABLE = "DISABLE_NETWORK";
    static inline const std::string COMMAND_SET_BSSID = "BSSID";
    // D17 fix (Option A): clears wpa_supplicant's own temporarily-ignored-BSSID
    // list, so a recovery REASSOCIATE isn't rejected again because the BSSID
    // the first failed attempt just ignored is still on it.
    static inline const std::string COMMAND_BSSID_IGNORE_CLEAR = "BSSID_IGNORE clear";
    static inline const std::string RESULT_CONNECTED = "CTRL-EVENT-CONNECTED";
    static inline const std::string RESULT_NOT_FOUND = "CTRL-EVENT-NETWORK-NOT-FOUND";
    static inline const std::string RESULT_TEMP_DISABLED = "CTRL-EVENT-SSID-TEMP-DISABLED";
    static inline const std::string RESULT_SCAN_RESULTS = "CTRL-EVENT-SCAN-RESULTS";
    static inline const std::string RESULT_WRONG_KEY = "reason=WRONG_KEY";
    static inline const std::string RESULT_CONN_FAILED = "reason=CONN_FAILED";
    static inline const std::string RESULT_HANDSHAKE_FAILED = "4-Way Handshake failed";
    static inline const std::string RESULT_DRIVER_REQUEST_FAILED = "Association request to the driver failed";
    static inline const std::string RESULT_COMPLETED = "wpa_state=COMPLETED";
    static inline const std::string RESULT_REJECT_SCAN = "<3>Reject scan trigger since one is already pending";
    static inline const std::string RESULT_FAILED_SCAN = "<4>Failed to initiate AP scan";
    static inline const std::string RESULT_FAIL_BUSY = "FAIL-BUSY";
    static inline const std::string RESULT_FAIL = "FAIL";
    static inline const std::string PARAM_PRIORITY = "priority";

    static inline const std::string SuppParamNames[] = { "priority", "key_mgmt", "proto" };

    static constexpr int BUF_LEN = 4096;
    static constexpr std::chrono::milliseconds WAIT_TIME = std::chrono::milliseconds(300);
    static constexpr std::chrono::milliseconds WAIT_RECONFIGURE_TIME = std::chrono::milliseconds(3000);
    static constexpr std::chrono::milliseconds WAIT_CONNECT_TIME = std::chrono::milliseconds(2000);
    static constexpr int WAIT_CYCLES = 50;
    static constexpr int MAX_PRIORITY = 500;
    static constexpr int HIGH_PRIORITY = 200;

    // How long a WPA_LIST_ASYNC result stays available to WPA_LIST_RESULTS.
    // TODO: move to configuration file.
    static constexpr std::chrono::seconds LIST_RESULTS_VALIDITY = std::chrono::seconds(30);

    static constexpr char DELIM_HEAD = '/';
    static constexpr char DELIM_FIELDS = '\t';

    char* buf = nullptr;
    const std::string csaPrefix = "/var/run/nmd_wpaw.";
    const std::string defSsaDir = "/var/run/wpa_supplicant/";
    std::string cliSockAddr;
    std::string srvSockAddrDir;
    // D13 fix: client socket path suffixes used to come from
    // Tool::getRandomInt(), backed by a single, non-thread-safe
    // std::mt19937 - concurrent calls (one per network, from
    // getSuppParamsAsync()'s async tasks) raced on it, so two tasks could
    // draw the same suffix and the second bind() failed with "Address
    // already in use". A per-process atomic counter guarantees a distinct
    // suffix on every call, concurrent or not.
    static std::atomic<unsigned long> sockSuffixCounter;

    // Single-slot cache of the last WPA_LIST_ASYNC result, consumed by
    // WPA_LIST_RESULTS. Only ever accessed while worker_access is held (by a
    // sync command's WorkerAccessGuard in execCmd, or by the async job itself
    // before it releases its guard), so it needs no locking of its own.
    struct ListResultsCache
    {
        bool valid = false;
        std::string ifname;
        bool details = false;
        std::chrono::steady_clock::time_point timestamp;
        json data;
    };
    ListResultsCache listResultsCache;
    void storeListResults(std::string ifname, bool details, const json& result);
    bool wpaCtrlCmd(WpaSocket*, const std::string);
    bool wpaCtrlCmd(WpaSocket*, const std::string, const std::string);
    bool wpaCtrlCmd(const std::string, const std::string);
    bool wpaCtrlCmd(const std::string, const std::string, const std::string);
    json wpaSelectCmd(std::string, int);
    json wpaConnectCmd(std::string, int);
    bool isValidWpaIf(std::string);
    json getJsonFromBufTable(std::string);
    json getJsonFromBufLines(std::string);
    std::string getStringParamFromCommand(NmCommandData*, std::string);
    bool getBoolParamFromCommand(NmCommandData*, std::string);
    int getIntParamFromCommand(NmCommandData*, std::string);
    bool setNetworkParam(std::string, int, std::string, std::string, bool);
    std::string getNetworkParam(std::string, int, std::string);
    //char* searchLineInBuf(const char* mask);
    bool removeNetwork(std::string, int);
    json resetWpaStatus(std::string);
    void getSuppParams(std::string, json&);
    void getSuppParamsAsync(std::string, json&);
    std::vector<std::tuple<std::string, std::string>> GetWpaNetworkParams(std::string, int);
    bool enableNetwork(std::string, int);
    std::string searchLineInBuf(const std::string, bool, bool exact = false);
    int getNetId(std::string, std::string, std::string);
    // Core of WPA_LIST (talks to wpa_supplicant and builds the NETWORKS
    // json), factored out so it can be called with a plain ifname instead
    // of an NmCommandData.
    json getWpaListJson(const std::string& ifname, bool details = false);
    // Looks up one network's entry (same per-network shape WPA_LIST's own
    // "NETWORKS" array elements have) by netid, wrapped as { "NETWORK": {} }
    // - the same shape WPA_ADD's own response already uses for the network
    // it just created. Returns an ERROR result if the list itself can't be
    // retrieved, or if no entry with that netid is found in it.
    json getWpaNetworkJson(const std::string& ifname, int netid);
    // Publishes just the one affected network's entry as a WPA event's
    // DATA - not every other network configured on the same interface.
    // Skipped if getWpaNetworkJson() can't find/retrieve it.
    void publishWpaNetworkEvent(NmCmd cmd, const std::string& ifname, int netid);
public:
    NmWorkerWpa();
    NmWorkerWpa(std::string);
    ~NmWorkerWpa();
    NmScope getScope();
    json execCmd(NmCommandData*);
    bool isValidCmd(NmCommandData*);
    json execCmdWpaListIf(NmCommandData*);
    json execCmdWpaList(NmCommandData*);
    json execCmdWpaListAsync(NmCommandData*);
    json execCmdWpaListResults(NmCommandData*);
    json execCmdWpaScan(NmCommandData*);
    json execCmdWpaScanAsync(NmCommandData*);
    json execCmdWpaScanResults(NmCommandData*);
    json execCmdWpaStatus(NmCommandData*);
    json execCmdWpaSetPsk(NmCommandData*);
    json execCmdWpaSetNetParam(NmCommandData*);
    json execCmdWpaConnect(NmCommandData*);
    json execCmdWpaConnectAsync(NmCommandData*);
    json execCmdWpaDisconnect(NmCommandData*);
    json execCmdWpaReassoc(NmCommandData*);
    json execCmdWpaAdd(NmCommandData*);
    json execCmdWpaRemove(NmCommandData*);
    json execCmdWpaReset(NmCommandData*);
    json execCmdWpaSave(NmCommandData*);
    json execCmdWpaEnable(NmCommandData*);
    json execCmdWpaDisable(NmCommandData*);
    json execCmdWpaSetBssid(NmCommandData*);
    json execCmdWpaSelect(NmCommandData*);
    std::string GetRandomSockCliAddr();
};


#endif // NMWORKERWPA_H
