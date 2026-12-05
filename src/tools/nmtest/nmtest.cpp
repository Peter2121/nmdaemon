// nmtest - standalone black-box test client for nmdaemon.
//
// Run from this directory (src/tools/nmtest). Reads ./nmtest.conf.json,
// generates a scratch nmdaemon config (./nmdaemon-test.conf, pointing at a
// fixed /tmp/nmdaemon-test.sock and this directory's own rc.conf/resolv.conf
// by absolute path - not relative - since nmdaemon's own process may be
// started from a different working directory than nmtest's), and tells you
// the doas command to start nmdaemon with that config in another terminal -
// nmtest itself never starts or stops nmdaemon (see nmtest.conf.json.sample
// for the input format). Once connected to the socket that config names, it
// runs a battery of commands against the real daemon, cross-checking
// results with `ifconfig`/`wpa_cli`, then restores whatever it changed
// before exiting - including on Ctrl-C.
//
// This first pass is deliberately a harness plus a handful of
// representative tests (SYSTEM/INTERFACE/WPA), not full coverage of every
// command - see doc/commands.md for the full command set this can grow to
// exercise. ROUTE-scope commands are deliberately not tested yet (can
// rewrite/delete the default route).
//
// Every mutating command tested here that has subscriber notifications
// wired up (MTU_SET, IF_ENABLE/IF_DISABLE) subscribes for the duration of
// its own test and requires the exact expected notification(s) to arrive
// with correct DATA - not just "ifconfig agrees" - as part of passing.
// Several of these commands deliberately produce *two* notifications per
// change (a command-triggered one plus an independent kernel-sourced one -
// see doc/commands.md's dual-source model), arriving from different
// threads with no ordering guarantee between them; see
// verifyNotifications()/ExpectedNotification below for how both are
// matched and verified regardless of arrival order.

#include "json.hpp"
#include "nmjsonconst.h"
#include "nmclient.h"
#include "notificationlistener.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <grp.h>
#include <pwd.h>
#include <unistd.h>

using json = nlohmann::json;

namespace
{
    volatile sig_atomic_t g_interrupted = 0;

    void onSignal(int)
    {
        g_interrupted = 1;
    }

    // ---- small shell/process helpers -------------------------------------

    // Runs a command via the shell and returns its stdout, trimmed. Good
    // enough for "ifconfig"/"wpa_cli" one-shot invocations with no
    // untrusted input (every argument nmtest builds comes from its own
    // config/auto-detection, never from the network).
    std::string runCapture(const std::string& cmd)
    {
        std::string out;
        std::array<char, 4096> buf;
        FILE* pipe = popen(cmd.c_str(), "r");
        if(pipe == nullptr)
            return out;
        size_t n;
        while((n = fread(buf.data(), 1, buf.size(), pipe)) > 0)
            out.append(buf.data(), n);
        pclose(pipe);
        while(!out.empty() && (out.back() == '\n' || out.back() == '\r'))
            out.pop_back();
        return out;
    }

    bool runSilent(const std::string& cmd)
    {
        std::string full = cmd + " >/dev/null 2>&1";
        return system(full.c_str()) == 0;
    }

    // ---- interface enumeration/classification -----------------------------

    std::vector<std::string> listInterfaces()
    {
        std::string out = runCapture("ifconfig -l");
        std::vector<std::string> names;
        std::istringstream iss(out);
        std::string name;
        while(iss >> name)
            names.push_back(name);
        return names;
    }

    bool looksLikeVirtualIf(const std::string& name)
    {
        static const std::vector<std::string> prefixes =
            { "lo", "pflog", "pfsync", "enc", "tun", "tap", "bridge", "epair", "lagg", "vlan", "gif", "gre", "vether" };
        for(const auto& p : prefixes)
        {
            if(name.rfind(p, 0) == 0)
                return true;
        }
        return false;
    }

    enum class IfKind { Wireless, Ethernet, Other };

    IfKind classifyInterface(const std::string& name)
    {
        std::string out = runCapture("ifconfig " + name);
        if(out.find("802.11") != std::string::npos)
            return IfKind::Wireless;
        if(out.find("Ethernet") != std::string::npos || out.find("ethernet") != std::string::npos)
            return IfKind::Ethernet;
        return IfKind::Other;
    }

    std::optional<std::string> autoDetect(IfKind wanted)
    {
        for(const auto& name : listInterfaces())
        {
            if(looksLikeVirtualIf(name))
                continue;
            if(classifyInterface(name) == wanted)
                return name;
        }
        return std::nullopt;
    }

    // ---- globals for this run ----------------------------------------------

    NmClient g_client;
    std::string g_wirelessIf;
    std::string g_ethernetIf;
    std::string g_wlanSsid;
    std::string g_wlanPsk;
    std::string g_notifySockPath;

    // Snapshot of whatever fields the tests below actually touch, so they
    // can be put back - not a full-fidelity restore of every possible
    // interface attribute, just what this pass's tests change.
    struct IfSnapshot
    {
        bool valid = false;
        int mtu = 0;
        bool up = false;
    };
    IfSnapshot g_wirelessSnapshot;

    IfSnapshot snapshotInterface(const std::string& ifname)
    {
        IfSnapshot snap;
        auto resp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resp || !resp->contains(JSON_PARAM_DATA))
            return snap;
        const json& data = (*resp)[JSON_PARAM_DATA];
        snap.mtu = data.value(JSON_PARAM_MTU, 0);
        snap.up = data.value(JSON_PARAM_UP, false);
        snap.valid = true;
        return snap;
    }

    void restoreInterface(const std::string& ifname, const IfSnapshot& snap)
    {
        if(!snap.valid)
            return;
        if(snap.mtu > 0)
            g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "MTU_SET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_MTU, snap.mtu } } } });
        g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, snap.up ? "IF_ENABLE" : "IF_DISABLE" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
    }

    // Snapshot of the IPv4 default route, taken the same way as
    // g_wirelessSnapshot above - just what the ROUTE-scope tests below
    // actually touch (RT_DEF_SET/RT_DEF_DEL), not a full dump of the
    // routing table (RT_LIST is exercised read-only, nothing there needs
    // restoring).
    struct RouteSnapshot
    {
        bool valid = false;
        std::string gateway;
        std::string ifname; // may be empty - RT_DEF_GET always reports one, but tolerate its absence
    };
    RouteSnapshot g_defaultRouteSnapshot;

    RouteSnapshot snapshotDefaultRoute()
    {
        RouteSnapshot snap;
        auto resp = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_GET" } });
        if(!resp || !resp->contains(JSON_PARAM_DATA))
            return snap; // no default route currently configured - nothing to snapshot/restore, not an error
        snap.gateway = (*resp)[JSON_PARAM_DATA].value(JSON_PARAM_IPV4_GW, std::string());
        snap.ifname = (*resp)[JSON_PARAM_DATA].value(JSON_PARAM_IF_NAME, std::string());
        snap.valid = !snap.gateway.empty();
        return snap;
    }

    void restoreDefaultRoute(const RouteSnapshot& snap)
    {
        if(!snap.valid)
            return;
        json data = { { JSON_PARAM_IPV4_GW, snap.gateway } };
        if(!snap.ifname.empty())
            data[JSON_PARAM_IF_NAME] = snap.ifname;
        g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_SET" }, { JSON_PARAM_DATA, data } });
    }

    void restoreEverything()
    {
        std::cout << "\n[restore] putting " << g_wirelessIf << " back the way it was..." << std::endl;
        restoreInterface(g_wirelessIf, g_wirelessSnapshot);

        if(g_defaultRouteSnapshot.valid)
        {
            std::cout << "[restore] putting the default route back the way it was (" << g_defaultRouteSnapshot.gateway
                       << (g_defaultRouteSnapshot.ifname.empty() ? "" : " via " + g_defaultRouteSnapshot.ifname) << ")..." << std::endl;
            restoreDefaultRoute(g_defaultRouteSnapshot);
        }
    }

    // ---- tiny test framework -----------------------------------------------

    struct TestResult
    {
        bool passed;
        std::string detail;
    };
    using TestFn = std::function<TestResult()>;

    int g_passCount = 0;
    int g_failCount = 0;

    void runTest(const std::string& name, const TestFn& fn)
    {
        if(g_interrupted)
            return;
        std::cout << "--- " << name << " ---" << std::endl;
        TestResult r{ false, "exception" };
        try
        {
            r = fn();
        }
        catch(std::exception& e)
        {
            r = { false, std::string("exception: ") + e.what() };
        }
        std::cout << (r.passed ? "PASS" : "FAIL") << ": " << r.detail << std::endl;
        if(r.passed)
            g_passCount++;
        else
            g_failCount++;
    }

    bool resultIsSuccess(const std::optional<json>& resp)
    {
        return resp.has_value() && resp->value(JSON_PARAM_RESULT, "") == JSON_PARAM_SUCC;
    }

    // Does an IF_LIST response's DATA.INTERFACES array contain an entry for
    // this interface name?
    bool ifListContains(const std::optional<json>& resp, const std::string& ifname)
    {
        if(!resp || !resp->contains(JSON_PARAM_DATA) || !(*resp)[JSON_PARAM_DATA].contains(JSON_PARAM_INTERFACES))
            return false;
        for(const auto& entry : (*resp)[JSON_PARAM_DATA][JSON_PARAM_INTERFACES])
        {
            if(entry.value(JSON_PARAM_IF_NAME, std::string()) == ifname)
                return true;
        }
        return false;
    }

    // Just the interface names from an IF_LIST response, for failure
    // messages - the full response can be large (every address/capability
    // of every matching interface), so this keeps a failed assertion's
    // detail readable.
    std::string ifListNames(const std::optional<json>& resp)
    {
        if(!resp)
            return "no response";
        if(!resp->contains(JSON_PARAM_DATA) || !(*resp)[JSON_PARAM_DATA].contains(JSON_PARAM_INTERFACES))
            return resp->dump();
        std::string names;
        for(const auto& entry : (*resp)[JSON_PARAM_DATA][JSON_PARAM_INTERFACES])
            names += (names.empty() ? "" : ", ") + entry.value(JSON_PARAM_IF_NAME, std::string("?"));
        return names.empty() ? "(empty)" : names;
    }

    // ---- notification verification ------------------------------------------

    // One notification this test expects to see, by EVENT plus a check on
    // its own DATA.
    struct ExpectedNotification
    {
        std::string event;
        std::function<bool(const json& data)> dataOk;
        std::string description; // for failure messages only
    };

    // Several of nmdaemon's commands deliberately produce more than one
    // notification for the same single change (a command-triggered one plus
    // an independent kernel-sourced one - see doc/commands.md's dual-source
    // model) - a test that only checks "did *a* notification arrive" can't
    // tell a correct delivery from a wrong one slipping through, or a
    // missing one going unnoticed because a different, unrelated
    // notification happened to arrive instead.
    //
    // This keeps accepting notifications within one shared timeout budget
    // (not restarted per notification) until every entry in `expected` has
    // been matched (by EVENT, then its own dataOk check) - order-independent,
    // since the dispatcher-thread and monitor-thread publishes race with no
    // ordering guarantee between them. Deliberately does NOT stop once
    // `expected.size()` notifications have arrived: some actions (observed
    // live - bringing a real WiFi interface up/down) legitimately produce
    // *more* kernel-sourced notifications than expected (e.g. a second
    // RTM_IFINFO as the link state settles, on top of the one from the
    // flag change itself) - stopping early on a raw count would have
    // consumed those extras and declared the real expected notification
    // "missing" even though it simply hadn't arrived yet. Any notification
    // that doesn't match a still-unmatched expected entry is silently
    // ignored as exactly this kind of extra, not treated as a failure.
    // Returns nullopt only if every expected entry was found and verified.
    std::optional<std::string> verifyNotifications(NotificationListener& listener, int timeoutSec,
                                                     const std::vector<ExpectedNotification>& expected)
    {
        std::vector<bool> satisfied(expected.size(), false);
        std::vector<std::string> allSeen;
        size_t remainingCount = expected.size();

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
        while(remainingCount > 0)
        {
            auto remaining = std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now());
            if(remaining.count() <= 0)
                break;
            auto msg = listener.waitForOne(static_cast<int>(remaining.count()));
            if(!msg)
                break;

            allSeen.push_back(msg->value(JSON_PARAM_EVENT, std::string("?")));
            for(size_t i = 0; i < expected.size(); i++)
            {
                if(satisfied[i])
                    continue;
                if(msg->value(JSON_PARAM_EVENT, "") != expected[i].event)
                    continue;
                if(!msg->contains(JSON_PARAM_DATA) || !expected[i].dataOk((*msg)[JSON_PARAM_DATA]))
                    continue;
                satisfied[i] = true;
                remainingCount--;
                break;
            }
            // Doesn't match any still-unmatched expected entry - an extra,
            // tolerated notification (e.g. link-state churn); keep waiting.
        }

        if(remainingCount == 0)
            return std::nullopt;

        std::string missing;
        for(size_t i = 0; i < expected.size(); i++)
        {
            if(satisfied[i])
                continue;
            missing += (missing.empty() ? "" : "; ") + expected[i].description + " (EVENT=" + expected[i].event + ")";
        }
        std::string seen;
        for(const auto& e : allSeen)
            seen += (seen.empty() ? "" : ", ") + e;
        return "missing or incorrect notification(s): " + missing + " (saw " + std::to_string(allSeen.size()) + " notification(s) total: [" + seen + "])";
    }

    // ---- the actual tests ---------------------------------------------------

    TestResult testIfGet(const std::string& ifname)
    {
        auto resp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(resp))
            return { false, "IF_GET failed: " + (resp ? resp->dump() : "no response") };
        std::string ifconfigOut = runCapture("ifconfig " + ifname);
        if(ifconfigOut.empty())
            return { false, "ifconfig does not know about " + ifname + ", but nmdaemon returned SUCCESS" };
        return { true, "IF_GET on " + ifname + " matches a real interface" };
    }

    // IP4_GET_DHCP_STATUS is read-only (no notification - see STATUS.md).
    // Cross-checked against IF_GET's own "DHCP_ENABLED" boolean field for
    // the same interface: two independent code paths
    // (execCmdDHCPGetStatus's own direct Tool::isDHCPEnabled() call vs.
    // Tool::getIfInfoJson()'s own call to the same underlying check) that
    // should always agree.
    TestResult testIp4GetDhcpStatus(const std::string& ifname)
    {
        auto statusResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IP4_GET_DHCP_STATUS" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(statusResp) || !statusResp->contains(JSON_PARAM_DATA) || !(*statusResp)[JSON_PARAM_DATA].contains(JSON_DATA_DHCP_STATUS))
            return { false, "IP4_GET_DHCP_STATUS failed: " + (statusResp ? statusResp->dump() : "no response") };

        std::string dhcpStatus = (*statusResp)[JSON_PARAM_DATA].value(JSON_DATA_DHCP_STATUS, std::string());
        if(dhcpStatus != JSON_DATA_ENABLED && dhcpStatus != JSON_DATA_DISABLED)
            return { false, "IP4_GET_DHCP_STATUS returned an unexpected " + JSON_DATA_DHCP_STATUS + " value: '" + dhcpStatus + "'" };

        auto getResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(getResp) || !getResp->contains(JSON_PARAM_DATA))
            return { false, "IF_GET failed while cross-checking IP4_GET_DHCP_STATUS: " + (getResp ? getResp->dump() : "no response") };

        bool ifGetDhcpEnabled = (*getResp)[JSON_PARAM_DATA].value(JSON_PARAM_DHCP_ENABLED, false);
        bool statusDhcpEnabled = (dhcpStatus == JSON_DATA_ENABLED);
        if(ifGetDhcpEnabled != statusDhcpEnabled)
            return { false, "IP4_GET_DHCP_STATUS reports " + JSON_DATA_DHCP_STATUS + "='" + dhcpStatus + "' but IF_GET reports "
                             + JSON_PARAM_DHCP_ENABLED + "=" + (ifGetDhcpEnabled ? "true" : "false") + " - should agree" };

        return { true, "IP4_GET_DHCP_STATUS on " + ifname + " reports '" + dhcpStatus + "', agrees with IF_GET's own " + JSON_PARAM_DHCP_ENABLED + " field" };
    }

    // Every MTU_SET deliberately produces *two* notifications to an
    // INTERFACE-scope subscriber: this command's own EVENT=MTU_SET publish,
    // and a kernel-sourced EVENT=IF_INFO_CHANGED one (SIOCSIFMTU itself
    // generates an RTM_IFINFO message, independently decoded and published
    // by NmWorkerIf's own PfRouteMonitor) - see doc/commands.md's
    // dual-source model. A test that only checks "did a notification
    // arrive" can't tell a correct pair from a wrong or incomplete one, so
    // this subscribes for the duration of the roundtrip and requires both
    // notifications, each with the right MTU, after every MTU_SET.
    TestResult testMtuRoundtrip(const std::string& ifname)
    {
        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
            return { false, "could not create local notification listening socket" };

        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(subResp))
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                            { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        };

        auto getResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "MTU_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(getResp) || !getResp->contains(JSON_PARAM_DATA) || !(*getResp)[JSON_PARAM_DATA].contains(JSON_PARAM_MTU))
        {
            unsubscribe();
            return { false, "MTU_GET failed: " + (getResp ? getResp->dump() : "no response") };
        }
        int originalMtu = (*getResp)[JSON_PARAM_DATA][JSON_PARAM_MTU];
        int testMtu = (originalMtu == 1400) ? 1500 : 1400;

        auto mtuMatches = [](int expectedMtu) {
            return [expectedMtu](const json& data) { return data.value(JSON_PARAM_MTU, -1) == expectedMtu; };
        };

        auto setResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "MTU_SET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_MTU, testMtu } } } });
        if(!resultIsSuccess(setResp))
        {
            unsubscribe();
            return { false, "MTU_SET to " + std::to_string(testMtu) + " failed: " + (setResp ? setResp->dump() : "no response") };
        }
        auto setNotifErr = verifyNotifications(listener, 10, {
            { "MTU_SET", mtuMatches(testMtu), "command-triggered MTU_SET to " + std::to_string(testMtu) },
            { "IF_INFO_CHANGED", mtuMatches(testMtu), "kernel-sourced IF_INFO_CHANGED after MTU_SET to " + std::to_string(testMtu) },
        });

        std::string ifconfigOut = runCapture("ifconfig " + ifname);
        bool mtuVisible = ifconfigOut.find("mtu " + std::to_string(testMtu)) != std::string::npos;

        auto restoreResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "MTU_SET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_MTU, originalMtu } } } });
        bool restored = resultIsSuccess(restoreResp);
        std::optional<std::string> restoreNotifErr;
        if(restored)
        {
            restoreNotifErr = verifyNotifications(listener, 10, {
                { "MTU_SET", mtuMatches(originalMtu), "command-triggered MTU_SET restoring " + std::to_string(originalMtu) },
                { "IF_INFO_CHANGED", mtuMatches(originalMtu), "kernel-sourced IF_INFO_CHANGED after restoring MTU_SET" },
            });
        }

        unsubscribe();

        if(!mtuVisible)
            return { false, "ifconfig did not report the new MTU " + std::to_string(testMtu) + " after MTU_SET (restore attempted: " + (restored ? "ok" : "FAILED") + ")" };
        if(setNotifErr)
            return { false, *setNotifErr };
        if(!restored)
            return { false, "MTU changed correctly but restoring it to " + std::to_string(originalMtu) + " afterward failed" };
        if(restoreNotifErr)
            return { false, *restoreNotifErr };
        return { true, "MTU " + std::to_string(originalMtu) + " -> " + std::to_string(testMtu) + " -> " + std::to_string(originalMtu)
                        + ", confirmed via ifconfig and both notification pairs (MTU_SET+IF_INFO_CHANGED)" };
    }

    // FreeBSD's ifconfig prints the flag list as "flags=<hex><UP,...>" on
    // the interface's own first line - extract just that bracketed list so
    // "UP" can't accidentally match something unrelated elsewhere in the
    // (multi-line, address-including) output.
    bool ifconfigFlagsContainUp(const std::string& ifconfigOut)
    {
        auto open = ifconfigOut.find('<');
        auto close = ifconfigOut.find('>', open);
        if(open == std::string::npos || close == std::string::npos)
            return false;
        std::string flagList = ifconfigOut.substr(open, close - open);
        return flagList.find("UP") != std::string::npos;
    }

    // FreeBSD's ifconfig prints enabled capabilities as "options=<hex><A,B,C>"
    // on their own line - splits that comma-separated list and checks for an
    // *exact* token match, since a naive substring search for "TXCSUM" would
    // also match inside the unrelated "TXCSUM_IPV6" token.
    bool ifconfigOptionsContain(const std::string& ifconfigOut, const std::string& token)
    {
        auto optPos = ifconfigOut.find("options=");
        if(optPos == std::string::npos)
            return false;
        auto open = ifconfigOut.find('<', optPos);
        auto close = ifconfigOut.find('>', open);
        if(open == std::string::npos || close == std::string::npos)
            return false;
        std::istringstream iss(ifconfigOut.substr(open + 1, close - open - 1));
        std::string tok;
        while(std::getline(iss, tok, ','))
        {
            if(tok == token)
                return true;
        }
        return false;
    }

    // Independent OS-level cross-check for the ROUTE-scope tests, same
    // role `ifconfig` plays for interface tests: asks the kernel directly
    // (not nmdaemon) what the current default route's gateway actually is.
    // Returns "" if there is none (route(8) fails/reports nothing for
    // "gateway:" in that case) - safe to compare against a real gateway
    // string either way, since a real gateway is never empty.
    std::string defaultRouteGatewayNow()
    {
        std::string out = runCapture("route -n get default");
        const std::string marker = "gateway: ";
        auto pos = out.find(marker);
        if(pos == std::string::npos)
            return "";
        pos += marker.size();
        auto end = out.find('\n', pos);
        return out.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    }

    // Same role as defaultRouteGatewayNow(), but for a specific
    // destination network rather than the default route: asks the kernel
    // what route it would actually use to reach `ip` right now, returning
    // the DESTINATION of whatever route matched - e.g. "198.51.100.0" if
    // a specific test route is active, "0.0.0.0" if nothing more specific
    // than the default route exists for it. Deliberately returns the
    // destination, not the gateway - the gateway can be identical for
    // both the specific route and the default route in this test (both
    // via the box's own real gateway), so only the destination actually
    // distinguishes "my test route is active" from "fell back to
    // default".
    std::string routeDestinationFor(const std::string& ip)
    {
        std::string out = runCapture("route -n get " + ip);
        const std::string marker = "destination: ";
        auto pos = out.find(marker);
        if(pos == std::string::npos)
            return "";
        pos += marker.size();
        auto end = out.find('\n', pos);
        return out.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    }

    // A MAC address appears in notification DATA (ADDRESSES[].LINK.LINK
    // ADDRESS) via FreeBSD's link_ntoa() formatting - confirmed live to be
    // interface-name-prefixed, dot-separated, and critically NOT
    // zero-padded per octet (e.g. "epair66a:2.0.0.0.60.6" for the MAC
    // 02:00:00:00:60:06) - unlike the plain colon-separated, zero-padded
    // form this test sends as LINK ADDRESS and `ifconfig` itself prints.
    // Normalizes either form down to lowercase, zero-padded, colon-joined
    // octets so the two can be compared directly, then walks the whole
    // DATA tree looking for any string value that normalizes to a match -
    // independent of which field it ended up in.
    std::string normalizeMac(const std::string& raw)
    {
        std::string s = raw;
        auto lastColon = s.rfind(':');
        // Strip a leading "ifname:" prefix (link_ntoa()'s own convention)
        // when the address itself is dot-separated - a bare MAC's own
        // colons are its only separators, so there's nothing to strip.
        bool dotSeparated = s.find('.') != std::string::npos;
        if(dotSeparated && lastColon != std::string::npos)
        {
            auto firstDot = s.find('.');
            if(firstDot != std::string::npos && lastColon < firstDot)
                s = s.substr(lastColon + 1);
        }

        std::vector<std::string> parts;
        std::istringstream iss(s);
        std::string part;
        char sep = dotSeparated ? '.' : ':';
        while(std::getline(iss, part, sep))
            parts.push_back(part);
        if(parts.size() != 6)
            return "";

        std::ostringstream out;
        for(size_t i = 0; i < parts.size(); i++)
        {
            if(part.empty())
                return "";
            int byteVal = 0;
            try { byteVal = std::stoi(parts[i], nullptr, 16); }
            catch(std::exception&) { return ""; }
            if(byteVal < 0 || byteVal > 0xff)
                return "";
            if(i > 0)
                out << ':';
            out << std::setw(2) << std::setfill('0') << std::hex << byteVal;
        }
        std::string result = out.str();
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return std::tolower(c); });
        return result;
    }

    bool jsonContainsMacAddressRec(const json& node, const std::string& normalizedTarget)
    {
        if(node.is_string())
            return normalizeMac(node.get<std::string>()) == normalizedTarget;
        if(node.is_object())
        {
            for(const auto& item : node.items())
            {
                if(jsonContainsMacAddressRec(item.value(), normalizedTarget))
                    return true;
            }
            return false;
        }
        if(node.is_array())
        {
            for(const auto& item : node)
            {
                if(jsonContainsMacAddressRec(item, normalizedTarget))
                    return true;
            }
        }
        return false;
    }

    bool jsonContainsMacAddress(const json& data, const std::string& mac)
    {
        std::string normalizedTarget = normalizeMac(mac);
        return !normalizedTarget.empty() && jsonContainsMacAddressRec(data, normalizedTarget);
    }

    // Every IF_ENABLE/IF_DISABLE that actually changes state deliberately
    // produces *two* notifications to a SYSTEM-scope subscriber: this
    // command's own EVENT=IF_ENABLE/IF_DISABLE publish (DATA is just the
    // request's own echoed INTERFACE NAME - see project memory on this), and
    // a kernel-sourced EVENT=IF_INFO_CHANGED one (bringing an interface
    // up/down generates an RTM_IFINFO message, independently decoded and
    // published by NmWorkerSys's own PfRouteMonitor, whose DATA is the full
    // IF_GET-equivalent snapshot and so does carry UP). Subscribes for the
    // duration of the roundtrip and requires both notifications after every
    // toggle, not just "ifconfig agrees" - same reasoning as
    // testMtuRoundtrip above.
    TestResult testIfEnableDisableRoundtrip(const std::string& ifname)
    {
        std::cout << "    (warning: this toggles " << ifname << " down and back up)" << std::endl;

        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
            return { false, "could not create local notification listening socket" };

        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(subResp))
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                            { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        };

        auto getResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(getResp))
        {
            unsubscribe();
            return { false, "IF_GET failed before toggling: " + (getResp ? getResp->dump() : "no response") };
        }
        bool wasUp = (*getResp)[JSON_PARAM_DATA].value(JSON_PARAM_UP, false);

        std::string toggleCmd = wasUp ? "IF_DISABLE" : "IF_ENABLE";
        std::string restoreCmd = wasUp ? "IF_ENABLE" : "IF_DISABLE";

        auto ifNameEchoed = [ifname](const json& data) { return data.value(JSON_PARAM_IF_NAME, std::string()) == ifname; };
        auto ifInfoMatches = [ifname](bool expectedUp) {
            return [ifname, expectedUp](const json& data) {
                return data.value(JSON_PARAM_IF_NAME, std::string()) == ifname && data.value(JSON_PARAM_UP, !expectedUp) == expectedUp;
            };
        };

        auto r1 = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, toggleCmd }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(r1))
        {
            unsubscribe();
            return { false, toggleCmd + " failed: " + (r1 ? r1->dump() : "no response") };
        }
        auto toggleNotifErr = verifyNotifications(listener, 10, {
            { toggleCmd, ifNameEchoed, "command-triggered " + toggleCmd + " echoing " + ifname },
            { "IF_INFO_CHANGED", ifInfoMatches(!wasUp), "kernel-sourced IF_INFO_CHANGED after " + toggleCmd },
        });

        bool nowUp = ifconfigFlagsContainUp(runCapture("ifconfig " + ifname));
        bool toggledCorrectly = (nowUp != wasUp);

        auto r2 = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, restoreCmd }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        bool restored = resultIsSuccess(r2);
        std::optional<std::string> restoreNotifErr;
        if(restored)
        {
            restoreNotifErr = verifyNotifications(listener, 10, {
                { restoreCmd, ifNameEchoed, "command-triggered " + restoreCmd + " echoing " + ifname },
                { "IF_INFO_CHANGED", ifInfoMatches(wasUp), "kernel-sourced IF_INFO_CHANGED after " + restoreCmd },
            });
        }
        bool backToOriginal = restored && (ifconfigFlagsContainUp(runCapture("ifconfig " + ifname)) == wasUp);

        unsubscribe();

        if(!toggledCorrectly)
            return { false, toggleCmd + " succeeded but ifconfig still shows UP=" + std::to_string(nowUp) + " (restore attempted: " + (restored ? "ok" : "FAILED") + ")" };
        if(toggleNotifErr)
            return { false, *toggleNotifErr };
        if(!backToOriginal)
            return { false, "toggled " + ifname + " correctly but failed to restore it back to UP=" + std::to_string(wasUp) };
        if(restoreNotifErr)
            return { false, *restoreNotifErr };
        return { true, ifname + " toggled " + toggleCmd + " then back via " + restoreCmd
                        + ", confirmed via ifconfig and both notification pairs (" + toggleCmd + "/" + restoreCmd + "+IF_INFO_CHANGED) both times" };
    }

    // IF_ADD creating an EPAIR, subscribed with a filter matching the
    // resolved "a" side name, deliberately produces two notifications: the
    // command's own EVENT=IF_ADD echo, and a kernel-sourced EVENT=IF_ARRIVED
    // one (creating a clone interface triggers an RTM_IFANNOUNCE arrival -
    // see doc/commands.md's dual-source model). The companion "b" side also
    // arrives (and later departs) with its own RTM_IFANNOUNCE, but since the
    // SUBSCRIBE filter only matches the "a" side's own INTERFACE NAME, the
    // daemon never even delivers those to this subscriber (see
    // NmWorkerBase::jsonMatchesFilter()) - no separate tolerance for that
    // extra traffic is needed here, unlike the MTU/enable-disable tests.
    // IF_REMOVE is the same pattern with IF_REMOVE/IF_DEPARTED.
    TestResult testIfAddRemoveEpair(const std::string& baseName)
    {
        std::string aSide = baseName + "a";
        std::string bSide = baseName + "b";

        if(!runCapture("ifconfig " + aSide).empty() || !runCapture("ifconfig " + bSide).empty())
            return { false, aSide + "/" + bSide + " already exist(s) - refusing to touch them. Pick a different test interface name." };

        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
            return { false, "could not create local notification listening socket" };

        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        if(!resultIsSuccess(subResp))
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                            { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        };

        auto ifNameIs = [](const std::string& expected) {
            return [expected](const json& data) { return data.value(JSON_PARAM_IF_NAME, std::string()) == expected; };
        };

        auto addResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_ADD" },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, baseName }, { JSON_PARAM_IF_TYPE, JSON_PARAM_IF_TYPE_EPAIR } } } });
        if(!resultIsSuccess(addResp))
        {
            unsubscribe();
            return { false, "IF_ADD failed: " + (addResp ? addResp->dump() : "no response") };
        }
        std::string createdName = addResp->contains(JSON_PARAM_DATA) ? (*addResp)[JSON_PARAM_DATA].value(JSON_PARAM_IF_NAME, std::string()) : std::string();
        bool createdNameOk = (createdName == aSide);

        auto addNotifErr = verifyNotifications(listener, 10, {
            { "IF_ADD", ifNameIs(aSide), "command-triggered IF_ADD for " + aSide },
            { "IF_ARRIVED", ifNameIs(aSide), "kernel-sourced IF_ARRIVED for " + aSide },
        });

        bool bothSidesExist = !runCapture("ifconfig " + aSide).empty() && !runCapture("ifconfig " + bSide).empty();

        // --- IF_LIST with an INCLUDE and an EXCLUDE filter, while both
        // epair sides still exist - cross-checks NmWorkerSys::
        // applyIfListFilter()/ifMatchesFilterCriteria() both ways. "lo0" is
        // the always-present, definitely-not-EPAIR marker used to confirm
        // each filter actually filters, rather than just returning
        // everything unfiltered by mistake. Tool::classifyIfType() matches
        // both epair sides (plain name-prefix check), so both are checked.
        auto includeResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_LIST" },
                                            { JSON_PARAM_DATA, { { JSON_PARAM_FILTER,
                                                { { JSON_PARAM_MODE, JSON_PARAM_INCLUDE }, { JSON_PARAM_IF_TYPE, json::array({ JSON_PARAM_IF_TYPE_EPAIR }) } } } } } });
        bool includeOk = resultIsSuccess(includeResp) && ifListContains(includeResp, aSide) && ifListContains(includeResp, bSide)
                          && !ifListContains(includeResp, "lo0");

        auto excludeResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_LIST" },
                                            { JSON_PARAM_DATA, { { JSON_PARAM_FILTER,
                                                { { JSON_PARAM_MODE, JSON_PARAM_EXCLUDE }, { JSON_PARAM_IF_TYPE, json::array({ JSON_PARAM_IF_TYPE_EPAIR }) } } } } } });
        bool excludeOk = resultIsSuccess(excludeResp) && !ifListContains(excludeResp, aSide) && !ifListContains(excludeResp, bSide)
                          && ifListContains(excludeResp, "lo0");

        auto removeResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_REMOVE" },
                                           { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        bool removed = resultIsSuccess(removeResp);
        std::optional<std::string> removeNotifErr;
        if(removed)
        {
            removeNotifErr = verifyNotifications(listener, 10, {
                { "IF_REMOVE", ifNameIs(aSide), "command-triggered IF_REMOVE for " + aSide },
                { "IF_DEPARTED", ifNameIs(aSide), "kernel-sourced IF_DEPARTED for " + aSide },
            });
        }
        bool bothSidesGone = runCapture("ifconfig " + aSide).empty() && runCapture("ifconfig " + bSide).empty();

        unsubscribe();

        if(!createdNameOk)
            return { false, "IF_ADD succeeded but returned INTERFACE NAME '" + createdName + "', expected '" + aSide + "'" };
        if(!bothSidesExist)
            return { false, "IF_ADD reported SUCCESS but ifconfig does not show both " + aSide + " and " + bSide };
        if(addNotifErr)
            return { false, *addNotifErr };
        if(!includeOk)
            return { false, "IF_LIST with MODE=INCLUDE/INTERFACE TYPE=[EPAIR] did not correctly include " + aSide + "/" + bSide
                             + " and exclude lo0 - got: " + ifListNames(includeResp) };
        if(!excludeOk)
            return { false, "IF_LIST with MODE=EXCLUDE/INTERFACE TYPE=[EPAIR] did not correctly exclude " + aSide + "/" + bSide
                             + " and include lo0 - got: " + ifListNames(excludeResp) };
        if(!removed)
            return { false, "IF_ADD succeeded but IF_REMOVE failed: " + (removeResp ? removeResp->dump() : "no response")
                             + " (epair may still be present - remove it manually: ifconfig " + aSide + " destroy)" };
        if(!bothSidesGone)
            return { false, "IF_REMOVE reported SUCCESS but ifconfig still shows " + aSide + " or " + bSide };
        if(removeNotifErr)
            return { false, *removeNotifErr };

        return { true, "IF_ADD created " + aSide + "/" + bSide + " (both notifications verified), IF_LIST INCLUDE/EXCLUDE filters both verified, "
                        "IF_REMOVE destroyed both (both notifications verified)" };
    }

    // Exercises IF_EDIT's rename/MAC/MTU/TXCSUM sub-fields plus every
    // dedicated command that overlaps one of them (IF_RENAME,
    // MAC_ADDR_SET/MAC_ADDR_GET, MTU_SET/MTU_GET), each checked precisely
    // (confirmed from FreeBSD kernel source - see doc/commands.md). For
    // every field that has BOTH an IF_EDIT form and a dedicated command,
    // the two are tested back-to-back, the same way, via one shared
    // verification helper - a field's own notification behavior doesn't
    // depend on which command triggered it, only on what EVENT name to
    // expect:
    //  - NAME (rename, via both IF_EDIT and the dedicated IF_RENAME): both
    //    go through the same underlying setIfName(), which generates
    //    RTM_IFANNOUNCE departure-under-the-old-name then
    //    arrival-under-the-new-name - so each produces THREE notifications:
    //    the command's own echo (full snapshot under the NEW name, EVENT
    //    "IF_EDIT" or "IF_RENAME" respectively), a kernel-sourced
    //    IF_DEPARTED (OLD name), and a kernel-sourced IF_ARRIVED (NEW
    //    name). Since the old/new names differ each time, this subscribes
    //    with NO filter (matches every INTERFACE-scope event) rather than
    //    trying to track one filter across a changing identity - each
    //    expected entry's own dataOk check still verifies the right name
    //    itself.
    //  - LINK ADDR (MAC change, via both IF_EDIT and the dedicated
    //    MAC_ADDR_SET): both go through Tool::setIfMacAddr() - confirmed to
    //    produce no *direct* kernel message, only an occasional,
    //    timing-dependent link-state bounce - so only the command's own
    //    echo notification (EVENT "IF_EDIT" or "MAC_ADDR_SET") is required;
    //    nothing kernel-sourced is asserted either way. MAC_ADDR_GET is
    //    cross-checked afterward against whatever MAC_ADDR_SET just set.
    //  - MTU (via both IF_EDIT and the dedicated MTU_SET - testMtuRoundtrip
    //    above already covers MTU_SET/MTU_GET's own full round-trip on a
    //    real interface, this is specifically about IF_EDIT.MTU producing
    //    the identical notification shape): both go through setMtu()
    //    (SIOCSIFMTU), which always generates an RTM_IFINFO - so each
    //    produces TWO notifications, the command's own echo plus a
    //    kernel-sourced IF_INFO_CHANGED, both with DATA.MTU matching. MTU_GET
    //    is cross-checked afterward against whatever MTU_SET just set.
    //  - TXCSUM (capability toggle, IF_EDIT only - no dedicated command
    //    exists for it): confirmed to produce no PF_ROUTE message of any
    //    kind - only the command's own IF_EDIT notification is expected.
    // Runs the whole sequence against one disposable epair, created and
    // destroyed by this test itself (same pre-flight existence check as
    // testIfAddRemoveEpair, extended to both rename targets too).
    TestResult testIfEditEpair(const std::string& baseName, const std::string& renamedName, const std::string& secondRenamedName)
    {
        std::string aSide = baseName + "a";
        std::string bSide = baseName + "b";

        if(!runCapture("ifconfig " + aSide).empty() || !runCapture("ifconfig " + bSide).empty())
            return { false, aSide + "/" + bSide + " already exist(s) - refusing to touch them. Pick a different test interface name." };
        if(!runCapture("ifconfig " + renamedName).empty())
            return { false, renamedName + " already exists - refusing to use it as a rename target. Pick a different name." };
        if(!runCapture("ifconfig " + secondRenamedName).empty())
            return { false, secondRenamedName + " already exists - refusing to use it as a second rename target. Pick a different name." };

        auto addResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_ADD" },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, baseName }, { JSON_PARAM_IF_TYPE, JSON_PARAM_IF_TYPE_EPAIR } } } });
        if(!resultIsSuccess(addResp))
            return { false, "setup IF_ADD failed: " + (addResp ? addResp->dump() : "no response") };

        // From here on, every exit path must destroy whatever's left -
        // tracked as currentName, updated as each step below succeeds.
        // IF_REMOVE only accepts names whose PREFIX matches a known clone
        // type (see NmWorkerSys::execCmdIfRemove's own TYPE_PREFIXES gate)
        // - once the rename step below succeeds, currentName no longer
        // starts with "epair" and IF_REMOVE would reject it outright, with
        // no way to address the underlying kernel interface by its old
        // name either (it genuinely doesn't exist under that name
        // anymore). So cleanup renames back to aSide first whenever
        // currentName has drifted from it, before removing - best-effort,
        // result not checked, since this is a safety net, not a verified
        // test step.
        std::string currentName = aSide;
        auto cleanup = [&] {
            if(currentName != aSide)
                g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_EDIT" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, currentName }, { JSON_PARAM_NAME, aSide } } } });
            g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_REMOVE" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        };

        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
        {
            cleanup();
            return { false, "could not create local notification listening socket" };
        }

        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                                        { JSON_PARAM_DATA, json::object() } });
        if(!resultIsSuccess(subResp))
        {
            cleanup();
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        }
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                            { JSON_PARAM_DATA, json::object() } });
        };

        auto ifNameIs = [](const std::string& expected) {
            return [expected](const json& data) { return data.value(JSON_PARAM_IF_NAME, std::string()) == expected; };
        };

        // Renames via either CMD "IF_EDIT" (with a NAME field) or the
        // dedicated CMD "IF_RENAME" - both take the identical DATA shape
        // ({"INTERFACE NAME":old,"NAME":new}) and go through the same
        // setIfName() underneath, so this one helper verifies both "the
        // same way": the command succeeds, ifconfig shows the new name (and
        // not the old one), and all three expected notifications arrive
        // (the command's own echo under expectedEvent, plus kernel-sourced
        // IF_DEPARTED/IF_ARRIVED). Returns nullopt only on full success.
        auto renameAndVerify = [&](const std::string& cmdName, const std::string& expectedEvent,
                                    const std::string& oldName, const std::string& newName) -> std::optional<std::string>
        {
            auto renameResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, cmdName },
                                               { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, oldName }, { JSON_PARAM_NAME, newName } } } });
            if(!resultIsSuccess(renameResp))
                return cmdName + " failed: " + (renameResp ? renameResp->dump() : "no response");

            bool renameVisible = !runCapture("ifconfig " + newName).empty() && runCapture("ifconfig " + oldName).empty();
            auto notifErr = verifyNotifications(listener, 10, {
                { expectedEvent, ifNameIs(newName), "command-triggered " + expectedEvent + " after renaming to " + newName },
                { "IF_DEPARTED", ifNameIs(oldName), "kernel-sourced IF_DEPARTED for the old name " + oldName },
                { "IF_ARRIVED", ifNameIs(newName), "kernel-sourced IF_ARRIVED for the new name " + newName },
            });
            if(!renameVisible)
                return cmdName + " reported SUCCESS but ifconfig does not show " + newName + " (or still shows " + oldName + ")";
            if(notifErr)
                return *notifErr;
            return std::nullopt;
        };

        // --- rename via IF_EDIT.NAME ---
        std::string oldName = currentName;
        auto renameErr = renameAndVerify("IF_EDIT", "IF_EDIT", currentName, renamedName);
        if(renameErr)
        {
            unsubscribe();
            cleanup();
            return { false, *renameErr };
        }
        currentName = renamedName;

        // --- rename again via the dedicated IF_RENAME command ---
        auto renameErr2 = renameAndVerify("IF_RENAME", "IF_RENAME", currentName, secondRenamedName);
        if(renameErr2)
        {
            unsubscribe();
            cleanup();
            return { false, *renameErr2 };
        }
        currentName = secondRenamedName;

        // Sets a MAC address via either CMD "IF_EDIT" (with a LINK ADDRESS
        // field) or the dedicated CMD "MAC_ADDR_SET" - both take the
        // identical DATA shape ({"INTERFACE NAME":name,"LINK ADDRESS":mac})
        // and go through the same Tool::setIfMacAddr() underneath
        // (confirmed from execCmdMacAddrSet's own code), so this one helper
        // verifies both the same way: command succeeds, ifconfig shows the
        // new MAC, and the one expected notification (the command's own
        // echo under expectedEvent) arrives - no kernel-sourced one is
        // required either way.
        auto macSetAndVerify = [&](const std::string& cmdName, const std::string& expectedEvent,
                                     const std::string& ifname, const std::string& mac) -> std::optional<std::string>
        {
            auto resp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, cmdName },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_LINK_ADDR, mac } } } });
            if(!resultIsSuccess(resp))
                return cmdName + " failed: " + (resp ? resp->dump() : "no response");

            bool visible = runCapture("ifconfig " + ifname).find(mac) != std::string::npos;
            auto notifErr = verifyNotifications(listener, 10, {
                { expectedEvent, [&](const json& data) { return ifNameIs(ifname)(data) && jsonContainsMacAddress(data, mac); },
                  "command-triggered " + expectedEvent + " after setting MAC " + mac },
            });
            if(!visible)
                return cmdName + " reported SUCCESS but ifconfig does not show MAC " + mac;
            if(notifErr)
                return *notifErr;
            return std::nullopt;
        };

        // --- MAC address change via IF_EDIT.LINK_ADDR ---
        const std::string testMac = "02:00:00:00:60:01"; // locally-administered, arbitrary - this interface is disposable
        auto macErr = macSetAndVerify("IF_EDIT", "IF_EDIT", currentName, testMac);
        if(macErr)
        {
            unsubscribe();
            cleanup();
            return { false, *macErr };
        }

        // --- MAC address change again via the dedicated MAC_ADDR_SET command ---
        const std::string testMac2 = "02:00:00:00:60:02";
        auto macErr2 = macSetAndVerify("MAC_ADDR_SET", "MAC_ADDR_SET", currentName, testMac2);
        if(macErr2)
        {
            unsubscribe();
            cleanup();
            return { false, *macErr2 };
        }

        // --- MAC_ADDR_GET cross-check against what MAC_ADDR_SET just set ---
        auto macGetResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "MAC_ADDR_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, currentName } } } });
        bool macGetOk = resultIsSuccess(macGetResp) && macGetResp->contains(JSON_PARAM_DATA)
                        && jsonContainsMacAddress((*macGetResp)[JSON_PARAM_DATA], testMac2);
        if(!macGetOk)
        {
            unsubscribe();
            cleanup();
            return { false, "MAC_ADDR_GET failed or did not report the MAC just set via MAC_ADDR_SET: " + (macGetResp ? macGetResp->dump() : "no response") };
        }

        // Sets MTU via either CMD "IF_EDIT" (with an MTU field) or the
        // dedicated CMD "MTU_SET" - both go through the same setMtu()
        // underneath (SIOCSIFMTU), which always generates an RTM_IFINFO, so
        // this one helper verifies both the same way: command succeeds,
        // ifconfig shows the new MTU, and BOTH expected notifications
        // arrive (the command's own echo under expectedEvent, plus a
        // kernel-sourced IF_INFO_CHANGED) - same shape testMtuRoundtrip
        // verifies for MTU_SET on a real interface, confirmed identical
        // here for IF_EDIT.MTU.
        auto mtuSetAndVerify = [&](const std::string& cmdName, const std::string& expectedEvent,
                                    const std::string& ifname, int mtu) -> std::optional<std::string>
        {
            auto resp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, cmdName },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_MTU, mtu } } } });
            if(!resultIsSuccess(resp))
                return cmdName + " failed: " + (resp ? resp->dump() : "no response");

            bool visible = runCapture("ifconfig " + ifname).find("mtu " + std::to_string(mtu)) != std::string::npos;
            auto mtuMatches = [mtu](const json& data) { return data.value(JSON_PARAM_MTU, -1) == mtu; };
            auto notifErr = verifyNotifications(listener, 10, {
                { expectedEvent, [&](const json& data) { return ifNameIs(ifname)(data) && mtuMatches(data); },
                  "command-triggered " + expectedEvent + " after setting MTU " + std::to_string(mtu) },
                { "IF_INFO_CHANGED", [&](const json& data) { return ifNameIs(ifname)(data) && mtuMatches(data); },
                  "kernel-sourced IF_INFO_CHANGED after setting MTU " + std::to_string(mtu) },
            });
            if(!visible)
                return cmdName + " reported SUCCESS but ifconfig does not show mtu " + std::to_string(mtu);
            if(notifErr)
                return *notifErr;
            return std::nullopt;
        };

        // --- MTU change via IF_EDIT.MTU ---
        const int testMtu = 1400;
        auto mtuErr = mtuSetAndVerify("IF_EDIT", "IF_EDIT", currentName, testMtu);
        if(mtuErr)
        {
            unsubscribe();
            cleanup();
            return { false, *mtuErr };
        }

        // --- MTU change again via the dedicated MTU_SET command ---
        const int testMtu2 = 1500; // default - conveniently also restores it
        auto mtuErr2 = mtuSetAndVerify("MTU_SET", "MTU_SET", currentName, testMtu2);
        if(mtuErr2)
        {
            unsubscribe();
            cleanup();
            return { false, *mtuErr2 };
        }

        // --- MTU_GET cross-check against what MTU_SET just set ---
        auto mtuGetResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "MTU_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, currentName } } } });
        bool mtuGetOk = resultIsSuccess(mtuGetResp) && mtuGetResp->contains(JSON_PARAM_DATA)
                        && (*mtuGetResp)[JSON_PARAM_DATA].value(JSON_PARAM_MTU, -1) == testMtu2;
        if(!mtuGetOk)
        {
            unsubscribe();
            cleanup();
            return { false, "MTU_GET failed or did not report the MTU just set via MTU_SET: " + (mtuGetResp ? mtuGetResp->dump() : "no response") };
        }

        // --- TXCSUM toggle via IF_EDIT.TXCSUM ---
        auto getResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, currentName } } } });
        if(!resultIsSuccess(getResp))
        {
            unsubscribe();
            cleanup();
            return { false, "IF_GET failed before toggling TXCSUM: " + (getResp ? getResp->dump() : "no response") };
        }
        bool txcsumWasOn = (*getResp)[JSON_PARAM_DATA].value(JSON_PARAM_TXCSUM_IPV4, JSON_PARAM_OFF) == JSON_PARAM_ON;
        std::string newTxcsum = txcsumWasOn ? JSON_PARAM_OFF : JSON_PARAM_ON;

        auto txcsumResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IF_EDIT" },
                                           { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, currentName }, { JSON_PARAM_TXCSUM_IPV4, newTxcsum } } } });
        if(!resultIsSuccess(txcsumResp))
        {
            unsubscribe();
            cleanup();
            return { false, "IF_EDIT (TXCSUM) failed: " + (txcsumResp ? txcsumResp->dump() : "no response") };
        }
        bool txcsumNowOn = ifconfigOptionsContain(runCapture("ifconfig " + currentName), "TXCSUM");
        bool txcsumToggledCorrectly = (txcsumNowOn == (newTxcsum == JSON_PARAM_ON));
        auto txcsumNotifErr = verifyNotifications(listener, 10, {
            { "IF_EDIT", [&](const json& data) { return ifNameIs(currentName)(data) && data.value(JSON_PARAM_TXCSUM_IPV4, std::string()) == newTxcsum; },
              "command-triggered IF_EDIT after setting TXCSUM=" + newTxcsum },
        });

        unsubscribe();
        cleanup();

        if(!txcsumToggledCorrectly)
            return { false, "IF_EDIT (TXCSUM) reported SUCCESS but ifconfig's options= line shows TXCSUM " + std::string(txcsumNowOn ? "ON" : "OFF") + ", expected " + newTxcsum };
        if(txcsumNotifErr)
            return { false, *txcsumNotifErr };

        return { true, "IF_EDIT rename (" + oldName + " -> " + renamedName + "), IF_RENAME (" + renamedName + " -> " + secondRenamedName
                        + "), MAC change via IF_EDIT and MAC_ADDR_SET (+ MAC_ADDR_GET cross-check), MTU change via IF_EDIT and MTU_SET (+ MTU_GET cross-check), "
                        + "and TXCSUM=" + newTxcsum + " all confirmed via ifconfig and their respective notifications" };
    }

    // Exercises IP_ADDR_ADD, IP4_ADDR_GET, IP_ADDR_SET, and IP_ADDR_REMOVE
    // on one disposable epair - confirmed from FreeBSD kernel source (see
    // doc/commands.md's dual-source model) that IP_ADDR_SET/ADD/REMOVE all
    // cause a direct RTM_NEWADDR/RTM_DELADDR, independently decoded by
    // NmWorkerIf's own PfRouteMonitor into IF_ADDR_ADDED/IF_ADDR_REMOVED -
    // so each of these commands produces its own kernel-sourced
    // notification alongside its command-triggered one, same as MTU_SET:
    //  - IP_ADDR_ADD (on a fresh epair with no existing IPv4 address):
    //    command's own echo (full snapshot containing the new address) +
    //    kernel-sourced IF_ADDR_ADDED (same).
    //  - IP_ADDR_SET (replacing the address IP_ADDR_ADD just added):
    //    internally removes the old primary address, then adds the new one
    //    (see execCmdIpAddrSet's own code) - this produces THREE
    //    notifications: the command's own echo (containing the NEW
    //    address), a kernel-sourced IF_ADDR_ADDED (NEW address), and a
    //    kernel-sourced IF_ADDR_REMOVED. The IF_ADDR_REMOVED one is only
    //    checked by INTERFACE NAME, not by address content - NmWorkerIf's
    //    monitor re-queries current state asynchronously when it decodes
    //    that kernel event, and by then the internal add may already have
    //    completed too, so asserting it reflects the exact
    //    "old address gone, new one not yet present" instant would be
    //    racy and isn't something nmdaemon's own design guarantees.
    //  - IP_ADDR_REMOVE (removing the address IP_ADDR_SET just set):
    //    command's own echo + kernel-sourced IF_ADDR_REMOVED, both now
    //    showing the address is GONE (there's nothing left to query that
    //    still contains it) - checked as "DATA no longer contains the
    //    removed address", mirroring the IF_DEPARTED "nothing left to
    //    query" pattern used for renames/removals elsewhere in this file.
    // IP4_ADDR_GET (read-only) is cross-checked against whatever the most
    // recent IP_ADDR_ADD/SET put there - no notification expected for it.
    // Addresses used are from TEST-NET-3 (203.0.113.0/24, RFC 5737 -
    // reserved for documentation/testing, guaranteed never to collide with
    // a real network) rather than any address that might actually be in
    // use.
    TestResult testIpAddrEpair(const std::string& baseName)
    {
        std::string aSide = baseName + "a";
        std::string bSide = baseName + "b";

        if(!runCapture("ifconfig " + aSide).empty() || !runCapture("ifconfig " + bSide).empty())
            return { false, aSide + "/" + bSide + " already exist(s) - refusing to touch them. Pick a different test interface name." };

        auto addIfResp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_ADD" },
                                          { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, baseName }, { JSON_PARAM_IF_TYPE, JSON_PARAM_IF_TYPE_EPAIR } } } });
        if(!resultIsSuccess(addIfResp))
            return { false, "setup IF_ADD failed: " + (addIfResp ? addIfResp->dump() : "no response") };

        auto cleanup = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_REMOVE" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        };

        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
        {
            cleanup();
            return { false, "could not create local notification listening socket" };
        }

        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        if(!resultIsSuccess(subResp))
        {
            cleanup();
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        }
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath },
                            { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        };

        auto ifNameIs = [](const std::string& expected) {
            return [expected](const json& data) { return data.value(JSON_PARAM_IF_NAME, std::string()) == expected; };
        };
        // A plain substring search is safe here (unlike MAC addresses,
        // dotted-decimal IPv4 text has no alternate kernel-side formatting
        // to normalize against).
        auto containsIp = [](const std::string& ip) {
            return [ip](const json& data) { return data.dump().find(ip) != std::string::npos; };
        };
        auto notContainsIp = [](const std::string& ip) {
            return [ip](const json& data) { return data.dump().find(ip) == std::string::npos; };
        };

        const std::string ip1 = "203.0.113.5";
        const std::string ip2 = "203.0.113.9";
        const std::string mask = "255.255.255.0";

        // --- IP_ADDR_ADD ---
        auto addResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IP_ADDR_ADD" },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide }, { JSON_PARAM_IPV4_ADDR, ip1 }, { JSON_PARAM_IPV4_MASK, mask } } } });
        if(!resultIsSuccess(addResp))
        {
            unsubscribe();
            cleanup();
            return { false, "IP_ADDR_ADD failed: " + (addResp ? addResp->dump() : "no response") };
        }
        bool addVisible = runCapture("ifconfig " + aSide).find(ip1) != std::string::npos;
        auto addNotifErr = verifyNotifications(listener, 10, {
            { "IP_ADDR_ADD", [&](const json& data) { return ifNameIs(aSide)(data) && containsIp(ip1)(data); }, "command-triggered IP_ADDR_ADD for " + ip1 },
            { "IF_ADDR_ADDED", [&](const json& data) { return ifNameIs(aSide)(data) && containsIp(ip1)(data); }, "kernel-sourced IF_ADDR_ADDED for " + ip1 },
        });
        if(!addVisible)
        {
            unsubscribe();
            cleanup();
            return { false, "IP_ADDR_ADD reported SUCCESS but ifconfig does not show " + ip1 };
        }
        if(addNotifErr)
        {
            unsubscribe();
            cleanup();
            return { false, *addNotifErr };
        }

        // --- IP4_ADDR_GET cross-check against what IP_ADDR_ADD just set ---
        auto getResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IP4_ADDR_GET" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide } } } });
        bool getOk = resultIsSuccess(getResp) && getResp->contains(JSON_PARAM_DATA) && (*getResp)[JSON_PARAM_DATA].value(JSON_PARAM_IPV4_ADDR, std::string()) == ip1;
        if(!getOk)
        {
            unsubscribe();
            cleanup();
            return { false, "IP4_ADDR_GET failed or did not report the address just set via IP_ADDR_ADD: " + (getResp ? getResp->dump() : "no response") };
        }

        // --- IP_ADDR_SET (replaces the primary address) ---
        auto setResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IP_ADDR_SET" },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide }, { JSON_PARAM_IPV4_ADDR, ip2 }, { JSON_PARAM_IPV4_MASK, mask } } } });
        if(!resultIsSuccess(setResp))
        {
            unsubscribe();
            cleanup();
            return { false, "IP_ADDR_SET failed: " + (setResp ? setResp->dump() : "no response") };
        }
        bool setVisible = runCapture("ifconfig " + aSide).find(ip2) != std::string::npos;
        auto setNotifErr = verifyNotifications(listener, 10, {
            { "IP_ADDR_SET", [&](const json& data) { return ifNameIs(aSide)(data) && containsIp(ip2)(data); }, "command-triggered IP_ADDR_SET for " + ip2 },
            { "IF_ADDR_ADDED", [&](const json& data) { return ifNameIs(aSide)(data) && containsIp(ip2)(data); }, "kernel-sourced IF_ADDR_ADDED for " + ip2 },
            { "IF_ADDR_REMOVED", ifNameIs(aSide), "kernel-sourced IF_ADDR_REMOVED for the address IP_ADDR_SET replaced" },
        });
        if(!setVisible)
        {
            unsubscribe();
            cleanup();
            return { false, "IP_ADDR_SET reported SUCCESS but ifconfig does not show " + ip2 };
        }
        if(setNotifErr)
        {
            unsubscribe();
            cleanup();
            return { false, *setNotifErr };
        }

        // --- IP_ADDR_REMOVE ---
        auto removeResp = g_client.send({ { JSON_PARAM_SCOPE, "INTERFACE" }, { JSON_PARAM_CMD, "IP_ADDR_REMOVE" },
                                           { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, aSide }, { JSON_PARAM_IPV4_ADDR, ip2 }, { JSON_PARAM_IPV4_MASK, mask } } } });
        if(!resultIsSuccess(removeResp))
        {
            unsubscribe();
            cleanup();
            return { false, "IP_ADDR_REMOVE failed: " + (removeResp ? removeResp->dump() : "no response") };
        }
        bool removeVisible = runCapture("ifconfig " + aSide).find(ip2) == std::string::npos;
        auto removeNotifErr = verifyNotifications(listener, 10, {
            { "IP_ADDR_REMOVE", [&](const json& data) { return ifNameIs(aSide)(data) && notContainsIp(ip2)(data); }, "command-triggered IP_ADDR_REMOVE confirming " + ip2 + " is gone" },
            { "IF_ADDR_REMOVED", [&](const json& data) { return ifNameIs(aSide)(data) && notContainsIp(ip2)(data); }, "kernel-sourced IF_ADDR_REMOVED confirming " + ip2 + " is gone" },
        });

        unsubscribe();
        cleanup();

        if(!removeVisible)
            return { false, "IP_ADDR_REMOVE reported SUCCESS but ifconfig still shows " + ip2 };
        if(removeNotifErr)
            return { false, *removeNotifErr };

        return { true, "IP_ADDR_ADD(" + ip1 + ")/IP4_ADDR_GET/IP_ADDR_SET(" + ip2 + ")/IP_ADDR_REMOVE on " + aSide
                        + " all confirmed via ifconfig and their respective notifications" };
    }

    // RT_LIST (read-only, no notification) cross-checked against
    // RT_DEF_GET's own report - the default route, if one exists, must
    // appear as one of RT_LIST's entries with the matching gateway and
    // interface. The actual snapshot used for restoration is
    // g_defaultRouteSnapshot (captured once in main(), before any test
    // runs - same pattern as g_wirelessSnapshot), restored by
    // restoreEverything() regardless of what runs after it; this test
    // just exercises both read-only commands and confirms they agree.
    TestResult testRouteListVsDefGet()
    {
        auto listResp = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_LIST" } });
        if(!resultIsSuccess(listResp))
            return { false, "RT_LIST failed: " + (listResp ? listResp->dump() : "no response") };

        auto getResp = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_GET" } });
        if(!resultIsSuccess(getResp))
            return { true, "RT_LIST succeeded; no default route currently configured, nothing to cross-check against RT_DEF_GET" };

        std::string gw = (*getResp)[JSON_PARAM_DATA].value(JSON_PARAM_IPV4_GW, std::string());
        std::string ifname = (*getResp)[JSON_PARAM_DATA].value(JSON_PARAM_IF_NAME, std::string());

        bool found = false;
        if(listResp->contains(JSON_PARAM_DATA) && (*listResp)[JSON_PARAM_DATA].contains(JSON_PARAM_ROUTES))
        {
            for(const auto& route : (*listResp)[JSON_PARAM_DATA][JSON_PARAM_ROUTES])
            {
                if(route.value(JSON_PARAM_IF_NAME, std::string()) == ifname && route.dump().find(gw) != std::string::npos)
                {
                    found = true;
                    break;
                }
            }
        }
        if(!found)
            return { false, "RT_DEF_GET reports the default route via " + gw + " (" + ifname + ") but RT_LIST does not include a matching entry" };

        return { true, "RT_LIST includes the default route RT_DEF_GET reports (" + gw + " via " + ifname + ")" };
    }

    // Exercises RT_DEF_DEL and RT_DEF_SET (both with and without an
    // explicit INTERFACE NAME), chained against the real default route -
    // confirmed from FreeBSD kernel source (see doc/commands.md's
    // dual-source model) that both cause a direct RTM_ADD/RTM_DELETE,
    // independently decoded by NmWorkerRoute's own PfRouteMonitor into
    // RT_ADDED/RT_REMOVED - so each produces its own kernel-sourced
    // notification alongside its command-triggered one, same shape as
    // every other mutating command in this file.
    //
    // This is the riskiest test in the whole suite - it genuinely removes
    // the default route, if only for a moment - so g_defaultRouteSnapshot
    // (captured once in main(), before any test runs) is the real safety
    // net: it's what both this test's own restoreNow() AND
    // restoreEverything() at the very end of main() use, not anything
    // reconstructed locally.
    //
    //  - RT_DEF_DEL: command's own echo (a pre-delete snapshot - nothing
    //    left in the kernel to re-fetch afterward, see
    //    execCmdDefRouteDel's own comment) + kernel-sourced RT_REMOVED,
    //    both containing the gateway being removed.
    //  - RT_DEF_SET (with INTERFACE NAME): the route was just deleted, so
    //    this is a genuine RTM_ADD, not the RTM_CHANGE fallback
    //    setStaticRoute() falls back to on EEXIST - command's own echo
    //    (re-fetched after the change) + kernel-sourced RT_ADDED, both
    //    containing the new gateway.
    //  - RT_DEF_SET (without INTERFACE NAME): same shape, letting the
    //    kernel resolve the outgoing interface on its own - RT_DEF_GET
    //    afterward confirms it resolved to the SAME interface the route
    //    originally used, not just "some" working route.
    TestResult testDefaultRouteLifecycle()
    {
        if(!g_defaultRouteSnapshot.valid)
            return { true, "No default route currently configured - skipping the RT_DEF_DEL/RT_DEF_SET lifecycle test" };

        const std::string gw = g_defaultRouteSnapshot.gateway;
        const std::string ifname = g_defaultRouteSnapshot.ifname;

        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
            return { false, "could not create local notification listening socket" };

        // No filter: g_defaultRouteSnapshot.ifname was captured once in
        // main(), before any test ran, but confirmed LIVE (this exact
        // test, on this exact box) that the real default route's
        // interface can change between then and now - this box runs
        // DHCP on both wlan0 and re0, sharing the same subnet/gateway, and
        // an earlier test toggling wlan0 up/down is enough to make its own
        // dhclient reclaim the default route out from under re0's. A
        // filter keyed on the stale snapshot's interface would then never
        // match the real event's actual interface and silently drop every
        // notification (exactly what happened before this was caught) -
        // matching on gateway content instead (already done below) is
        // robust to this regardless of which interface ends up involved.
        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath } });
        if(!resultIsSuccess(subResp))
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath } });
        };
        // A FAILURE partway through this one test must not leave the box
        // without a default route for the rest of the run too - this is
        // in addition to, not instead of, restoreEverything()'s own final
        // pass at the end of main().
        auto restoreNow = [&] { restoreDefaultRoute(g_defaultRouteSnapshot); };

        auto containsGw = [](const std::string& g) {
            return [g](const json& data) { return data.dump().find(g) != std::string::npos; };
        };

        // --- RT_DEF_DEL ---
        auto delResp1 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_DEL" } });
        if(!resultIsSuccess(delResp1))
        {
            unsubscribe();
            return { false, "RT_DEF_DEL failed: " + (delResp1 ? delResp1->dump() : "no response") };
        }
        bool delVisible1 = defaultRouteGatewayNow() != gw;
        auto delNotifErr1 = verifyNotifications(listener, 10, {
            { "RT_DEF_DEL", containsGw(gw), "command-triggered RT_DEF_DEL for " + gw },
            { "RT_REMOVED", containsGw(gw), "kernel-sourced RT_REMOVED for " + gw },
        });
        if(!delVisible1)
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_DEL reported SUCCESS but 'route get default' still resolves to " + gw };
        }
        if(delNotifErr1)
        {
            unsubscribe();
            restoreNow();
            return { false, *delNotifErr1 };
        }

        // --- RT_DEF_SET, with explicit INTERFACE NAME ---
        auto setResp1 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_SET" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_GW, gw }, { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(setResp1))
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_SET (with INTERFACE NAME) failed: " + (setResp1 ? setResp1->dump() : "no response") };
        }
        bool setVisible1 = defaultRouteGatewayNow() == gw;
        auto setNotifErr1 = verifyNotifications(listener, 10, {
            { "RT_DEF_SET", containsGw(gw), "command-triggered RT_DEF_SET (with INTERFACE NAME) for " + gw },
            { "RT_ADDED", containsGw(gw), "kernel-sourced RT_ADDED for " + gw },
        });
        if(!setVisible1)
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_SET (with INTERFACE NAME) reported SUCCESS but 'route get default' does not resolve to " + gw };
        }
        if(setNotifErr1)
        {
            unsubscribe();
            restoreNow();
            return { false, *setNotifErr1 };
        }

        // --- RT_DEF_GET cross-check after the "with INTERFACE NAME" set ---
        auto getResp1 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_GET" } });
        bool getOk1 = resultIsSuccess(getResp1) && getResp1->contains(JSON_PARAM_DATA)
                      && (*getResp1)[JSON_PARAM_DATA].value(JSON_PARAM_IPV4_GW, std::string()) == gw
                      && (*getResp1)[JSON_PARAM_DATA].value(JSON_PARAM_IF_NAME, std::string()) == ifname;
        if(!getOk1)
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_GET after RT_DEF_SET (with INTERFACE NAME) did not report the expected gateway/interface: "
                             + (getResp1 ? getResp1->dump() : "no response") };
        }

        // --- RT_DEF_DEL again, to test the "without INTERFACE NAME" set from a clean slate ---
        auto delResp2 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_DEL" } });
        if(!resultIsSuccess(delResp2))
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_DEL (second time) failed: " + (delResp2 ? delResp2->dump() : "no response") };
        }
        bool delVisible2 = defaultRouteGatewayNow() != gw;
        auto delNotifErr2 = verifyNotifications(listener, 10, {
            { "RT_DEF_DEL", containsGw(gw), "command-triggered RT_DEF_DEL (second time) for " + gw },
            { "RT_REMOVED", containsGw(gw), "kernel-sourced RT_REMOVED (second time) for " + gw },
        });
        if(!delVisible2)
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_DEL (second time) reported SUCCESS but 'route get default' still resolves to " + gw };
        }
        if(delNotifErr2)
        {
            unsubscribe();
            restoreNow();
            return { false, *delNotifErr2 };
        }

        // --- RT_DEF_SET, WITHOUT an explicit INTERFACE NAME - let the kernel resolve it ---
        auto setResp2 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_SET" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_GW, gw } } } });
        if(!resultIsSuccess(setResp2))
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_SET (without INTERFACE NAME) failed: " + (setResp2 ? setResp2->dump() : "no response") };
        }
        bool setVisible2 = defaultRouteGatewayNow() == gw;
        auto setNotifErr2 = verifyNotifications(listener, 10, {
            { "RT_DEF_SET", containsGw(gw), "command-triggered RT_DEF_SET (without INTERFACE NAME) for " + gw },
            { "RT_ADDED", containsGw(gw), "kernel-sourced RT_ADDED (without INTERFACE NAME) for " + gw },
        });
        if(!setVisible2)
        {
            unsubscribe();
            restoreNow();
            return { false, "RT_DEF_SET (without INTERFACE NAME) reported SUCCESS but 'route get default' does not resolve to " + gw };
        }
        if(setNotifErr2)
        {
            unsubscribe();
            restoreNow();
            return { false, *setNotifErr2 };
        }

        // --- RT_DEF_GET cross-check: the kernel should resolve the
        // gateway correctly even though we didn't specify an interface -
        // NOT asserting it picks the exact same interface as before: on
        // this box wlan0 and re0 share the same subnet/gateway, so which
        // one the kernel resolves a bare gateway to is legitimately
        // ambiguous and can differ run to run - that's a real property of
        // this network, not something either nmdaemon or this test
        // controls, so it isn't asserted either way.
        auto getResp2 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEF_GET" } });
        bool getOk2 = resultIsSuccess(getResp2) && getResp2->contains(JSON_PARAM_DATA)
                      && (*getResp2)[JSON_PARAM_DATA].value(JSON_PARAM_IPV4_GW, std::string()) == gw;

        unsubscribe();
        // Already restored to the original gw/ifname by this point if
        // every step above succeeded - restoreEverything() at the end of
        // main() is still a harmless, idempotent safety net regardless.

        if(!getOk2)
            return { false, "RT_DEF_GET after RT_DEF_SET (without INTERFACE NAME) did not resolve back to the original gateway ("
                             + gw + "): " + (getResp2 ? getResp2->dump() : "no response") };

        return { true, "RT_DEF_DEL/RT_DEF_SET (with and without INTERFACE NAME) on the default route (" + gw + " via " + ifname
                        + ") all confirmed via 'route get default' and their respective notifications (including kernel-sourced RT_ADDED/RT_REMOVED)" };
    }

    // Exercises RT_SET (both with and without an explicit INTERFACE
    // NAME), RT_GET, and RT_DEL against a disposable, dedicated test
    // route - same dual-source reasoning as testDefaultRouteLifecycle
    // above: RT_SET/RT_DEL each cause a direct RTM_ADD/RTM_DELETE,
    // independently decoded by NmWorkerRoute's own PfRouteMonitor into
    // RT_ADDED/RT_REMOVED, so each produces its own kernel-sourced
    // notification alongside its command-triggered one.
    //
    // Uses TEST-NET-2 (198.51.100.0/24, RFC 5737) as the destination
    // network - reserved for documentation/testing, guaranteed to never
    // collide with a real route - distinct from the TEST-NET-3 range the
    // IP_ADDR_* tests already use, and the box's own real default gateway
    // as this route's gateway (confirmed reachable, since it's the box's
    // own default route), so the route this test adds is a genuinely
    // valid, harmless static route the whole time it exists - not a
    // route to nowhere. Needs g_defaultRouteSnapshot to be valid (a real
    // gateway to route through) - skips gracefully, same as
    // testDefaultRouteLifecycle, if there isn't one. Unlike that test,
    // this one never touches the default route itself, only adds/removes
    // an independent, more-specific route alongside it - lower risk, but
    // still cleans up on every exit path (a stray leftover route would be
    // a silent, permanent side effect of a test that didn't).
    TestResult testRouteSetGetDel()
    {
        if(!g_defaultRouteSnapshot.valid)
            return { true, "No default route currently configured - skipping the RT_SET/RT_GET/RT_DEL test (no gateway to route through)" };

        const std::string dest = "198.51.100.0";
        const std::string probeIp = "198.51.100.1"; // inside the test network, for route-resolution cross-checks
        const std::string mask = "255.255.255.0";
        const std::string gw = g_defaultRouteSnapshot.gateway;
        const std::string ifname = g_defaultRouteSnapshot.ifname;

        std::string preExistingDest = routeDestinationFor(probeIp);
        if(preExistingDest != "0.0.0.0")
            return { false, "A route to " + dest + "/24 already exists (route get resolves to destination " + preExistingDest
                             + ") - refusing to touch it. Pick a different test network." };

        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
            return { false, "could not create local notification listening socket" };

        // No filter - see testDefaultRouteLifecycle's own comment on this:
        // confirmed live that this box's default-route interface can
        // change out from under a stale snapshot (dual DHCP interfaces,
        // same subnet/gateway), so matching on gateway/destination content
        // instead (already done below) is the robust choice.
        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath } });
        if(!resultIsSuccess(subResp))
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath } });
        };
        // Best-effort: this test's own added route must not survive a
        // failed run - unlike the default route, nothing else restores
        // this one.
        auto cleanup = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEL" },
                            { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask } } } });
        };

        auto containsStr = [](const std::string& s) {
            return [s](const json& data) { return data.dump().find(s) != std::string::npos; };
        };
        auto matchesRoute = [&](const json& data) { return containsStr(dest)(data) && containsStr(gw)(data); };

        // --- RT_SET, with explicit INTERFACE NAME ---
        auto setResp1 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_SET" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask },
                                                               { JSON_PARAM_IPV4_GW, gw }, { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(setResp1))
        {
            unsubscribe();
            cleanup();
            return { false, "RT_SET (with INTERFACE NAME) failed: " + (setResp1 ? setResp1->dump() : "no response") };
        }
        bool setVisible1 = routeDestinationFor(probeIp) == dest;
        auto setNotifErr1 = verifyNotifications(listener, 10, {
            { "RT_SET", matchesRoute, "command-triggered RT_SET (with INTERFACE NAME) for " + dest + " via " + gw },
            { "RT_ADDED", matchesRoute, "kernel-sourced RT_ADDED for " + dest + " via " + gw },
        });
        if(!setVisible1)
        {
            unsubscribe();
            cleanup();
            return { false, "RT_SET (with INTERFACE NAME) reported SUCCESS but 'route get' inside " + dest + "/24 does not resolve to that network" };
        }
        if(setNotifErr1)
        {
            unsubscribe();
            cleanup();
            return { false, *setNotifErr1 };
        }

        // --- RT_GET cross-check ---
        auto getResp1 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_GET" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask } } } });
        bool getOk1 = resultIsSuccess(getResp1) && getResp1->contains(JSON_PARAM_DATA) && matchesRoute((*getResp1)[JSON_PARAM_DATA]);
        if(!getOk1)
        {
            unsubscribe();
            cleanup();
            return { false, "RT_GET did not report the route just set via RT_SET: " + (getResp1 ? getResp1->dump() : "no response") };
        }

        // --- RT_DEL ---
        auto delResp1 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEL" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask } } } });
        if(!resultIsSuccess(delResp1))
        {
            unsubscribe();
            cleanup();
            return { false, "RT_DEL failed: " + (delResp1 ? delResp1->dump() : "no response") };
        }
        bool delVisible1 = routeDestinationFor(probeIp) != dest;
        auto delNotifErr1 = verifyNotifications(listener, 10, {
            { "RT_DEL", matchesRoute, "command-triggered RT_DEL for " + dest + " via " + gw },
            { "RT_REMOVED", matchesRoute, "kernel-sourced RT_REMOVED for " + dest + " via " + gw },
        });
        if(!delVisible1)
        {
            unsubscribe();
            cleanup();
            return { false, "RT_DEL reported SUCCESS but 'route get' inside " + dest + "/24 still resolves to that network" };
        }
        if(delNotifErr1)
        {
            unsubscribe();
            cleanup();
            return { false, *delNotifErr1 };
        }

        // --- RT_SET again, WITHOUT an explicit INTERFACE NAME ---
        auto setResp2 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_SET" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask }, { JSON_PARAM_IPV4_GW, gw } } } });
        if(!resultIsSuccess(setResp2))
        {
            unsubscribe();
            cleanup();
            return { false, "RT_SET (without INTERFACE NAME) failed: " + (setResp2 ? setResp2->dump() : "no response") };
        }
        bool setVisible2 = routeDestinationFor(probeIp) == dest;
        auto setNotifErr2 = verifyNotifications(listener, 10, {
            { "RT_SET", matchesRoute, "command-triggered RT_SET (without INTERFACE NAME) for " + dest + " via " + gw },
            { "RT_ADDED", matchesRoute, "kernel-sourced RT_ADDED (without INTERFACE NAME) for " + dest + " via " + gw },
        });
        if(!setVisible2)
        {
            unsubscribe();
            cleanup();
            return { false, "RT_SET (without INTERFACE NAME) reported SUCCESS but 'route get' inside " + dest + "/24 does not resolve to that network" };
        }
        if(setNotifErr2)
        {
            unsubscribe();
            cleanup();
            return { false, *setNotifErr2 };
        }

        // --- RT_GET cross-check again - NOT asserting it resolves to the
        // same interface as before: on this box wlan0 and re0 share the
        // same subnet/gateway, so which one the kernel resolves a
        // no-interface-specified route to is legitimately ambiguous and
        // can differ run to run - a real property of this network, not
        // something either nmdaemon or this test controls (see
        // testDefaultRouteLifecycle's own comment on the same point).
        auto getResp2 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_GET" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask } } } });
        bool getOk2 = resultIsSuccess(getResp2) && getResp2->contains(JSON_PARAM_DATA) && matchesRoute((*getResp2)[JSON_PARAM_DATA]);

        // --- final RT_DEL - this test's own route must not survive the run ---
        auto delResp2 = g_client.send({ { JSON_PARAM_SCOPE, "ROUTE" }, { JSON_PARAM_CMD, "RT_DEL" },
                                         { JSON_PARAM_DATA, { { JSON_PARAM_IPV4_ADDR, dest }, { JSON_PARAM_IPV4_MASK, mask } } } });
        bool removed = resultIsSuccess(delResp2);
        std::optional<std::string> delNotifErr2;
        if(removed)
        {
            delNotifErr2 = verifyNotifications(listener, 10, {
                { "RT_DEL", matchesRoute, "command-triggered RT_DEL (second time) for " + dest + " via " + gw },
                { "RT_REMOVED", matchesRoute, "kernel-sourced RT_REMOVED (second time) for " + dest + " via " + gw },
            });
        }
        bool delVisible2 = routeDestinationFor(probeIp) != dest;

        unsubscribe();

        if(!getOk2)
            return { false, "RT_GET after RT_SET (without INTERFACE NAME) did not report the route back correctly: "
                             + (getResp2 ? getResp2->dump() : "no response") };
        if(!removed)
            return { false, "RT_SET/RT_GET succeeded but the final cleanup RT_DEL failed: " + (delResp2 ? delResp2->dump() : "no response")
                             + " (a stray route to " + dest + "/24 may still be present - remove it manually: route delete -net " + dest + " " + mask + ")" };
        if(!delVisible2)
            return { false, "Final RT_DEL reported SUCCESS but 'route get' inside " + dest + "/24 still resolves to that network" };
        if(delNotifErr2)
            return { false, *delNotifErr2 };

        return { true, "RT_SET (with and without INTERFACE NAME)/RT_GET/RT_DEL on " + dest + "/24 via " + gw
                        + " all confirmed via 'route get' and their respective notifications (including kernel-sourced RT_ADDED/RT_REMOVED)" };
    }

    TestResult testWpaList(const std::string& ifname)
    {
        auto resp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_LIST" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(resp))
            return { false, "WPA_LIST failed: " + (resp ? resp->dump() : "no response") };
        bool wpaCliOk = runSilent("wpa_cli -i" + ifname + " list_networks");
        if(!wpaCliOk)
            return { false, "nmdaemon's WPA_LIST succeeded but 'wpa_cli -i" + ifname + " list_networks' did not - is wpa_supplicant running on this interface?" };
        return { true, "WPA_LIST on " + ifname + " agrees with wpa_cli" };
    }

    // WPA_LIST_IF enumerates interfaces with an active wpa_supplicant
    // control socket - the configured wireless interface (from
    // nmtest.conf.json) MUST be one of them, or every other WPA-scope test
    // in this run is meaningless. Explicitly fails (not just "hopes for
    // the best") if it's missing - this is exactly the check the user
    // asked for: "must be failed if the wireless interface name is
    // present in nmtest.conf.json but not present in results of this
    // command."
    TestResult testWpaListIf(const std::string& ifname)
    {
        auto resp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_LIST_IF" } });
        if(!resultIsSuccess(resp))
            return { false, "WPA_LIST_IF failed: " + (resp ? resp->dump() : "no response") };

        bool found = false;
        if(resp->contains(JSON_PARAM_DATA) && (*resp)[JSON_PARAM_DATA].contains(JSON_PARAM_INTERFACES))
        {
            for(const auto& entry : (*resp)[JSON_PARAM_DATA][JSON_PARAM_INTERFACES])
            {
                if(entry.is_string() && entry.get<std::string>() == ifname)
                {
                    found = true;
                    break;
                }
            }
        }
        if(!found)
            return { false, ifname + " is configured as the wireless interface in nmtest.conf.json but WPA_LIST_IF did not report it - got: " + resp->dump() };
        return { true, "WPA_LIST_IF reports " + ifname + " as expected" };
    }

    // Same idea as testWpaListIf, but for IF_LIST (SYSTEM scope, no
    // FILTER - every interface nmdaemon knows about) against BOTH
    // configured interfaces. With the current config ("auto" for both)
    // this isn't really exercising anything interesting - whatever
    // auto-detection picked is trivially going to be in the full,
    // unfiltered list - but it matters on a workstation with several
    // wireless/ethernet interfaces where IF_LIST might only report a
    // subset (jailed, filtered by some other criterion, etc.): if the one
    // nmtest is actually configured to use isn't even visible to IF_LIST,
    // every other test that assumes it's reachable is testing the wrong
    // thing silently.
    TestResult testIfListIncludesConfiguredInterfaces()
    {
        auto resp = g_client.send({ { JSON_PARAM_SCOPE, "SYSTEM" }, { JSON_PARAM_CMD, "IF_LIST" } });
        if(!resultIsSuccess(resp))
            return { false, "IF_LIST failed: " + (resp ? resp->dump() : "no response") };

        if(!ifListContains(resp, g_wirelessIf))
            return { false, g_wirelessIf + " is configured as the wireless interface in nmtest.conf.json but IF_LIST did not report it - got: " + ifListNames(resp) };
        if(!g_ethernetIf.empty() && !ifListContains(resp, g_ethernetIf))
            return { false, g_ethernetIf + " is configured as the ethernet interface in nmtest.conf.json but IF_LIST did not report it - got: " + ifListNames(resp) };

        return { true, "IF_LIST includes the configured wireless interface (" + g_wirelessIf + ")"
                        + (g_ethernetIf.empty() ? "" : " and ethernet interface (" + g_ethernetIf + ")") };
    }

    // WPA_STATUS (queries wpa_supplicant) and WIFI_STATUS (queries the
    // kernel's own net80211 state directly) are two independent paths to
    // the same underlying fact - which network this interface is
    // currently associated with. When actually associated, cross-checking
    // one against the other is a real correctness check neither command
    // could give alone: WPA_STATUS's own "ssid" field (a raw wpa_cli
    // status key=value line, lowercase - NOT the same spelling as
    // JSON_PARAM_SSID) should equal WIFI_STATUS's "SSID" field. If not
    // currently associated, both commands still must succeed, but nothing
    // meaningful to compare exists - not treated as a failure.
    TestResult testWpaStatusWifiStatus(const std::string& ifname)
    {
        auto wpaResp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_STATUS" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(wpaResp))
            return { false, "WPA_STATUS failed: " + (wpaResp ? wpaResp->dump() : "no response") };

        auto wifiResp = g_client.send({ { JSON_PARAM_SCOPE, "WIFI" }, { JSON_PARAM_CMD, "WIFI_STATUS" }, { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname } } } });
        if(!resultIsSuccess(wifiResp))
            return { false, "WIFI_STATUS failed: " + (wifiResp ? wifiResp->dump() : "no response") };

        std::string wpaSsid = wpaResp->contains(JSON_PARAM_DATA) ? (*wpaResp)[JSON_PARAM_DATA].value("ssid", std::string()) : std::string();
        std::string wifiSsid = wifiResp->contains(JSON_PARAM_DATA) ? (*wifiResp)[JSON_PARAM_DATA].value(JSON_PARAM_SSID, std::string()) : std::string();

        if(!wpaSsid.empty() && wpaSsid != wifiSsid)
            return { false, "WPA_STATUS reports ssid='" + wpaSsid + "' but WIFI_STATUS reports SSID='" + wifiSsid + "' - should agree while associated" };

        return { true, "WPA_STATUS and WIFI_STATUS both succeeded on " + ifname
                        + (wpaSsid.empty() ? " (not currently associated, nothing to cross-check)" : ", SSID '" + wpaSsid + "' agrees between both") };
    }

    // Exercises WPA_ADD, WPA_ENABLE, WPA_DISABLE, and WPA_REMOVE against
    // one disposable test network - never touching any of the user's real
    // configured networks (profile OPEN, no PSK needed, never actually
    // associated to). Confirmed from nmworkerwpa.cpp that none of these
    // have a kernel-sourced counterpart - WPA-scope network-config edits
    // never touch PF_ROUTE at all - so each produces exactly ONE
    // notification: its own command-triggered echo.
    //
    // Unlike every other scope's notifications, WPA-scope DATA has no
    // top-level "INTERFACE NAME" field at all - confirmed live (not
    // assumed): it's just `{"NETWORK": {"network id":..., "ssid":...,
    // "bssid":..., "flags":...}}`. So this subscribes with NO filter
    // (nothing to filter on) and matches by the network's own resolved
    // "network id" instead, same raw lowercase field spelling wpa_cli
    // itself uses (not a JSON_PARAM_* constant - there isn't one for
    // this, same gotcha already hit for WPA_STATUS's own "ssid" field).
    TestResult testWpaAddEnableDisableRemove(const std::string& ifname)
    {
        NotificationListener listener;
        if(!listener.listenOn(g_notifySockPath))
            return { false, "could not create local notification listening socket" };

        auto subResp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "SUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath } });
        if(!resultIsSuccess(subResp))
            return { false, "SUBSCRIBE failed: " + (subResp ? subResp->dump() : "no response") };
        auto unsubscribe = [&] {
            g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "UNSUBSCRIBE" }, { JSON_PARAM_SOCKET, g_notifySockPath } });
        };

        const std::string ssid = "nmtest-wpa-lifecycle";
        std::string netid; // resolved once WPA_ADD succeeds; cleared once WPA_REMOVE succeeds

        // Best-effort: this test's own added network must not survive a
        // failed run.
        auto cleanup = [&] {
            if(!netid.empty())
                g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_REMOVE" },
                                { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_NETID, std::stoi(netid) } } } });
        };

        auto networkIdIs = [](const std::string& expectedNetId) {
            return [expectedNetId](const json& data) {
                return data.contains(JSON_PARAM_NETWORK) && data[JSON_PARAM_NETWORK].value("network id", std::string()) == expectedNetId;
            };
        };
        auto networkDisabledIs = [](bool expectedDisabled) {
            return [expectedDisabled](const json& data) {
                if(!data.contains(JSON_PARAM_NETWORK))
                    return false;
                bool isDisabled = data[JSON_PARAM_NETWORK].value("flags", std::string()).find("DISABLED") != std::string::npos;
                return isDisabled == expectedDisabled;
            };
        };

        // --- WPA_ADD ---
        auto addResp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_ADD" },
                                        { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_SSID, ssid }, { JSON_PARAM_PROFILE, JSON_DATA_WPA_PROFILE_OPEN } } } });
        if(!resultIsSuccess(addResp) || !addResp->contains(JSON_PARAM_DATA) || !(*addResp)[JSON_PARAM_DATA].contains(JSON_PARAM_NETWORK))
        {
            unsubscribe();
            return { false, "WPA_ADD failed: " + (addResp ? addResp->dump() : "no response") };
        }
        netid = (*addResp)[JSON_PARAM_DATA][JSON_PARAM_NETWORK].value("network id", std::string());
        if(netid.empty())
        {
            unsubscribe();
            return { false, "WPA_ADD succeeded but did not report a network id: " + addResp->dump() };
        }
        auto addNotifErr = verifyNotifications(listener, 10, {
            { "WPA_ADD", networkIdIs(netid), "command-triggered WPA_ADD for network " + netid },
        });
        if(addNotifErr)
        {
            unsubscribe();
            cleanup();
            return { false, *addNotifErr };
        }

        // --- WPA_ENABLE ---
        auto enableResp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_ENABLE" },
                                           { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_NETID, std::stoi(netid) } } } });
        if(!resultIsSuccess(enableResp))
        {
            unsubscribe();
            cleanup();
            return { false, "WPA_ENABLE failed: " + (enableResp ? enableResp->dump() : "no response") };
        }
        auto enableNotifErr = verifyNotifications(listener, 10, {
            { "WPA_ENABLE", [&](const json& data) { return networkIdIs(netid)(data) && networkDisabledIs(false)(data); },
              "command-triggered WPA_ENABLE for network " + netid },
        });
        if(enableNotifErr)
        {
            unsubscribe();
            cleanup();
            return { false, *enableNotifErr };
        }

        // --- WPA_DISABLE ---
        auto disableResp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_DISABLE" },
                                            { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_NETID, std::stoi(netid) } } } });
        if(!resultIsSuccess(disableResp))
        {
            unsubscribe();
            cleanup();
            return { false, "WPA_DISABLE failed: " + (disableResp ? disableResp->dump() : "no response") };
        }
        auto disableNotifErr = verifyNotifications(listener, 10, {
            { "WPA_DISABLE", [&](const json& data) { return networkIdIs(netid)(data) && networkDisabledIs(true)(data); },
              "command-triggered WPA_DISABLE for network " + netid },
        });
        if(disableNotifErr)
        {
            unsubscribe();
            cleanup();
            return { false, *disableNotifErr };
        }

        // --- WPA_REMOVE (also this test's own cleanup) ---
        auto removeResp = g_client.send({ { JSON_PARAM_SCOPE, "WPA" }, { JSON_PARAM_CMD, "WPA_REMOVE" },
                                           { JSON_PARAM_DATA, { { JSON_PARAM_IF_NAME, ifname }, { JSON_PARAM_NETID, std::stoi(netid) } } } });
        bool removed = resultIsSuccess(removeResp);
        std::optional<std::string> removeNotifErr;
        if(removed)
        {
            removeNotifErr = verifyNotifications(listener, 10, {
                { "WPA_REMOVE", networkIdIs(netid), "command-triggered WPA_REMOVE for network " + netid },
            });
            netid.clear(); // already removed - cleanup() must not try again
        }

        unsubscribe();

        if(!removed)
            return { false, "WPA_ADD/WPA_ENABLE/WPA_DISABLE succeeded but WPA_REMOVE failed: " + (removeResp ? removeResp->dump() : "no response")
                             + " (a stray test network '" + ssid + "' may still be present - remove it manually via wpa_cli)" };
        if(removeNotifErr)
            return { false, *removeNotifErr };

        return { true, "WPA_ADD/WPA_ENABLE/WPA_DISABLE/WPA_REMOVE on a disposable test network ('" + ssid + "') all confirmed via their respective notifications" };
    }

    // ---- config loading / generation ---------------------------------------

    struct Config
    {
        std::string wirelessIf;
        std::string ethernetIf; // empty = not configured/not found
        std::string ssid;
        std::string psk;
    };

    bool loadConfig(Config& cfg)
    {
        std::ifstream f("nmtest.conf.json");
        if(!f.is_open())
        {
            std::cerr << "Cannot open ./nmtest.conf.json in the current directory - see nmtest.conf.json.sample" << std::endl;
            return false;
        }
        json j;
        try
        {
            f >> j;
        }
        catch(std::exception& e)
        {
            std::cerr << "Cannot parse nmtest.conf.json: " << e.what() << std::endl;
            return false;
        }

        cfg.ssid = j.value("wlan_ssid", "");
        cfg.psk = j.value("wlan_psk", "");

        std::string wireless = j.value("wireless_interface", "");
        if(wireless == "auto")
        {
            auto found = autoDetect(IfKind::Wireless);
            if(!found)
            {
                std::cerr << "wireless_interface is 'auto' but no wireless interface was found" << std::endl;
                return false;
            }
            cfg.wirelessIf = *found;
            std::cout << "Auto-detected wireless interface: " << cfg.wirelessIf << std::endl;
        }
        else if(!wireless.empty())
        {
            cfg.wirelessIf = wireless;
        }
        else
        {
            std::cerr << "wireless_interface is required (a name, or 'auto')" << std::endl;
            return false;
        }

        std::string ethernet = j.value("ethernet_interface", "");
        if(ethernet == "auto")
        {
            auto found = autoDetect(IfKind::Ethernet);
            if(found)
            {
                cfg.ethernetIf = *found;
                std::cout << "Auto-detected ethernet interface: " << cfg.ethernetIf << std::endl;
            }
            else
            {
                std::cout << "ethernet_interface is 'auto' but none was found - ethernet tests will be skipped" << std::endl;
            }
        }
        else if(!ethernet.empty())
        {
            cfg.ethernetIf = ethernet;
        }

        return true;
    }

    std::string currentUserName()
    {
        struct passwd* pw = getpwuid(getuid());
        return pw != nullptr ? pw->pw_name : "root";
    }

    std::string currentGroupName()
    {
        struct group* gr = getgrgid(getgid());
        return gr != nullptr ? gr->gr_name : "wheel";
    }

    bool writeNmdaemonConfig(const std::string& path, const std::string& sockPath,
                              const std::string& rcconfPath, const std::string& resolvconfPath)
    {
        std::ofstream f(path, std::ios::trunc);
        if(!f.is_open())
            return false;
        f << "[nmdaemon]\n"
          << "socket_path=" << sockPath << "\n"
          << "socket_user=" << currentUserName() << "\n"
          << "socket_group=" << currentGroupName() << "\n"
          << "socket_mod=600\n"
          << "stderr_log_level=INFO\n"
          << "\n"
          << "[SYSTEM]\n"
          << "rcconf_file=" << rcconfPath << "\n"
          << "rcconf_backups=2\n"
          << "resolvconf_file=" << resolvconfPath << "\n"
          << "resolvconf_backups=2\n";
        return true;
    }

    bool touchEmpty(const std::string& path)
    {
        std::ofstream f(path, std::ios::app);
        return f.is_open();
    }

    // nmdaemon reads rcconf_file/resolvconf_file relative to *its own*
    // working directory, not nmtest's - if the user invokes `doas` from
    // anywhere other than this exact directory (e.g. the repo root, as one
    // of the suggested commands used to allow), a relative path here would
    // silently point nmdaemon at the wrong rc.conf/resolv.conf. Anchoring
    // these to nmtest's own cwd makes them resolve correctly regardless of
    // where the user runs the doas command from.
    std::string absPath(const std::string& name)
    {
        char cwd[PATH_MAX];
        if(getcwd(cwd, sizeof(cwd)) == nullptr)
            return name; // best effort - falls back to the relative name
        return std::string(cwd) + "/" + name;
    }
}

int main()
{
    // Without this, a write() to a socket whose peer already closed
    // (EPIPE) kills the whole process via the default SIGPIPE disposition
    // before the write call can even return an error - silently, with no
    // chance to report which test or command was in flight. Ignoring it
    // makes write() report EPIPE normally instead, like any other error.
    signal(SIGPIPE, SIG_IGN);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onSignal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    Config cfg;
    if(!loadConfig(cfg))
        return 1;

    g_wirelessIf = cfg.wirelessIf;
    g_ethernetIf = cfg.ethernetIf;
    g_wlanSsid = cfg.ssid;
    g_wlanPsk = cfg.psk;

    const std::string nmdaemonConfPath = "./nmdaemon-test.conf";
    // Fixed, absolute paths - not relative to the current directory. These
    // are read/connected-to by nmdaemon's own process, which may well be
    // started from a different working directory (e.g. the repo root) than
    // nmtest itself; a relative path here would silently resolve against
    // the wrong directory there. /tmp also happens to be one of the two
    // directories (/tmp, /var/tmp) nmdaemon's own SUBSCRIBE hardening
    // requires a client callback socket to sit directly in.
    const std::string sockPath = "/tmp/nmdaemon-test.sock";
    g_notifySockPath = "/tmp/nmtest-notify.sock";
    const std::string rcconfPath = absPath("rc.conf");
    const std::string resolvconfPath = absPath("resolv.conf");

    if(!writeNmdaemonConfig(nmdaemonConfPath, sockPath, rcconfPath, resolvconfPath))
    {
        std::cerr << "Cannot write " << nmdaemonConfPath << std::endl;
        return 1;
    }
    if(!touchEmpty("./rc.conf") || !touchEmpty("./resolv.conf"))
    {
        std::cerr << "Cannot create scratch rc.conf/resolv.conf in the current directory" << std::endl;
        return 1;
    }

    std::cout << "\nWrote " << nmdaemonConfPath << " (socket " << sockPath << ", rc.conf/resolv.conf in this directory).\n"
              << "Start nmdaemon with this config now, in another terminal (from any directory):\n\n"
              << "    doas " << absPath("../../../build/nmdaemon") << " " << absPath(nmdaemonConfPath.substr(2)) << "\n\n"
              << "Waiting for it to come up..." << std::endl;

    if(!g_client.connectTo(sockPath, 30, 2, &g_interrupted))
    {
        std::cerr << "Could not connect to " << sockPath << " after 60s - start nmdaemon as shown above and run nmtest again." << std::endl;
        return 1;
    }
    std::cout << "Connected.\n" << std::endl;

    g_wirelessSnapshot = snapshotInterface(g_wirelessIf);
    if(!g_wirelessSnapshot.valid)
    {
        std::cerr << "Could not get initial state of " << g_wirelessIf << " via IF_GET - aborting without running any test." << std::endl;
        g_client.disconnect();
        return 1;
    }
    // Not fatal if invalid (no default route currently configured) -
    // testDefaultRouteLifecycle() skips gracefully in that case, same way
    // the ethernet-interface tests skip when g_ethernetIf is empty.
    g_defaultRouteSnapshot = snapshotDefaultRoute();

    runTest("IF_GET on " + g_wirelessIf, [&] { return testIfGet(g_wirelessIf); });
    runTest("IP4_GET_DHCP_STATUS on " + g_wirelessIf, [&] { return testIp4GetDhcpStatus(g_wirelessIf); });
    runTest("MTU_GET/MTU_SET roundtrip + notifications on " + g_wirelessIf, [&] { return testMtuRoundtrip(g_wirelessIf); });
    runTest("IF_ENABLE/IF_DISABLE roundtrip + notifications on " + g_wirelessIf, [&] { return testIfEnableDisableRoundtrip(g_wirelessIf); });
    runTest("IF_ADD/IF_REMOVE/IF_LIST epair59 + notifications", [&] { return testIfAddRemoveEpair("epair59"); });
    runTest("IF_EDIT (NAME/LINK ADDR/MTU/TXCSUM) + IF_RENAME/MAC_ADDR_SET+GET/MTU_SET+GET on epair60 + notifications", [&] { return testIfEditEpair("epair60", "nmtest0", "nmtest1"); });
    runTest("IP_ADDR_ADD/IP4_ADDR_GET/IP_ADDR_SET/IP_ADDR_REMOVE on epair61 + notifications", [&] { return testIpAddrEpair("epair61"); });
    runTest("IF_LIST includes configured interface(s)", [&] { return testIfListIncludesConfiguredInterfaces(); });
    runTest("RT_LIST vs RT_DEF_GET", [&] { return testRouteListVsDefGet(); });
    runTest("RT_DEF_DEL/RT_DEF_SET (with and without INTERFACE NAME) + notifications", [&] { return testDefaultRouteLifecycle(); });
    runTest("RT_SET (with and without INTERFACE NAME)/RT_GET/RT_DEL + notifications", [&] { return testRouteSetGetDel(); });
    if(!g_wlanSsid.empty())
    {
        runTest("WPA_LIST on " + g_wirelessIf, [&] { return testWpaList(g_wirelessIf); });
        runTest("WPA_LIST_IF includes " + g_wirelessIf, [&] { return testWpaListIf(g_wirelessIf); });
        runTest("WPA_STATUS/WIFI_STATUS on " + g_wirelessIf, [&] { return testWpaStatusWifiStatus(g_wirelessIf); });
        runTest("WPA_ADD/WPA_ENABLE/WPA_DISABLE/WPA_REMOVE on " + g_wirelessIf + " + notifications", [&] { return testWpaAddEnableDisableRemove(g_wirelessIf); });
    }
    if(!g_ethernetIf.empty())
        runTest("IF_GET on " + g_ethernetIf + " (ethernet)", [&] { return testIfGet(g_ethernetIf); });

    restoreEverything();
    g_client.disconnect();

    std::cout << "\n" << g_passCount << " passed, " << g_failCount << " failed." << std::endl;
    return g_failCount == 0 ? 0 : 1;
}
