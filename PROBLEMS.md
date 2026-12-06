# nmdaemon: problems found while analysing the pc-networkmanager NetworkTray client

Analysis date: 2026-12-03. Nothing below has been fixed yet.

These were found while tracing NetworkTray's "scan/connect show errors" and "wrong status" symptoms. The client-side problems are listed in `/usr/home/peter/Programming/trueos/Peter2121/pc-networkmanager/PROBLEMS.md`. IDs below (D1, D2, ...) are referenced from that file.

---

### D1. The request reader is not aligned with fixed-size 8192-byte messages
- `src/nmdaemon.cpp:41`: `sockin.read(buf, sizeof(buf)-1)` reads at most 8191 bytes. The pc-networkmanager client writes a full 8192-byte message (JSON padded with zero bytes).
- One zero byte is left in the socket per request. If the client's next request arrives before the receiver loop (which sleeps 200 ms, `:95`) has read that byte, the next `read()` returns `"\0{...next request...}"`. `std::string(buf)` of that is empty, so the request is silently ignored: no reply, no log entry.
- A client that waits for the reply then blocks forever.
- The same problem appears whenever a request is split across two `read()` calls (no message framing at all). A long request can be split into two invalid parts, and two short requests sent back to back can be merged into one.
- **Fix:** define framing explicitly. Options:
  1. Fixed 8192-byte messages read with `read_n()`. Simple and symmetric with the replies, which already use `write_n(buf, NM_MAXBUF)`, but every client must send exactly 8192 bytes.
  2. A delimiter (`\0` or `\n`) with an accumulating buffer, cutting complete messages out of it.
  3. A length prefix.

  At minimum, skip leading zero bytes before building `strBuf`, so that the leftover byte doesn't hide the next request.

**Resolution (2026-12-05):** fixed on both sides, split into two independent sub-problems rather than adopting one of the three framing options above wholesale:
- The actual root cause turned out to be the pc-networkmanager client padding every request to a fixed 8192 bytes, symmetric with the daemon's own fixed-size replies, while the daemon's request-side read only ever consumed 8191 of them. Fixed client-side: `nmdaemonclient.cpp`'s `AsyncSendRequest()` now writes only the real request bytes (`write(buf, len)`), matching what `nmtest`'s own client already did. No daemon change was needed for this part, and it's confirmed to be a genuine timing-dependent race (a clean synchronous round-trip didn't reproduce it; tight back-to-back pipelining with no read in between did, reliably).
- **"Problem 1"** (two or more complete, unpadded requests landing in the same `read()` call, concatenated with no separator - reproducible once padding was removed, via tight pipelining): fixed daemon-side in `sock_receiver()` (`nmdaemon.cpp`), using nlohmann json's own non-strict stream extraction (`operator>>`, which parses exactly one top-level value and leaves the stream positioned right after it) in a loop, instead of treating one `read()`'s worth of bytes as exactly one request. No wire-format change, no delimiter, no length prefix - JSON's own nesting is the framing.
- **"Problem 2"** (a request split *across* two `read()` calls - the daemon's receive loop has no accumulator and discards whatever's left over at the top of every loop iteration) is **deliberately NOT fixed yet**. The current code detects this case (can't tell it apart from genuinely malformed trailing bytes) and just drops it with a logged warning rather than guessing. The planned fix is a persistent, variable-length accumulator buffer carried across `read()` calls in `sock_receiver()`, instead of the current per-iteration reset - revisit `nmdaemon.cpp`'s receive loop (look for the "Problem 2" comment next to the `operator>>` loop) when picking this up.

### D2. `execCmdScan`: wrong loop condition, and a sleep after every routing message
- `src/nmworkerieee80211.cpp:305`: `while (rtm->rtm_type != RTM_IEEE80211 || ifan->ifan_what != RTM_IEEE80211_SCAN || ifname != ifan->ifan_name || i>IMAX);`
  - `|| i>IMAX` keeps the loop running once the limit is exceeded, instead of stopping it. The loop ends only when the scan-done message arrives or `read()` fails on the `READ_TIMEOUT` (5 s) socket timeout. In the latter case `ERROR` is returned instead of the previous results, as the documentation promises.
  - Should be: `while ((rtm->rtm_type != RTM_IEEE80211 || ifan->ifan_what != RTM_IEEE80211_SCAN || ifname != ifan->ifan_name) && i <= IMAX);`
- Each routing message received (the PF_ROUTE socket gets *all* routing messages, not only 802.11 ones) is followed by `sleep_for(200 ms)`. On a busy system the scan takes much longer than necessary. The sleep is not needed, because `read()` already blocks.
- `ifname != ifan->ifan_name` is checked even when the message is not an `if_announcemsghdr`. The comparison then looks at unrelated memory; it is harmless only because of the checks before it.
- The documentation says: "if the scan request is failed – the results of previous scan is returned". Check that the read-error and timeout paths really return the previous results, not `JSON_RESULT_ERR`.

### D3. `WPA_CONNECT` by SSID: the "already connected" check can never succeed
- `src/nmworkerwpa.cpp:1776`: `if( (ptr1!=nullptr) && (str_found==("ssid="+ssid)) )`. `ptr1` is declared `nullptr` at `:1720` and never assigned, so the condition is always false.
- A `WPA_CONNECT` to the network that is already connected therefore always runs the full disconnect/reassociate sequence. That interrupts a working connection and may end in `ERROR`.
- **Fix:** remove `ptr1` from the condition.

### D4. `WPA_CONNECT` returns `ERROR` although the requested SSID is connected
Observed (pc-networkmanager `error-connect-network.txt`):

```
{"CMD":"WPA_CONNECT","DATA":{"INTERFACE NAME":"wlan3","SSID":"moto-peter"},"SCOPE":"WPA"}
-> {"DATA":{..."id":"30",..."ssid":"moto-peter",..."wpa_state":"COMPLETED"},"RESULT":"ERROR"}
```

Likely causes:
- **D4a.** `getNetId()` (`src/nmworkerwpa.cpp:1824`) finds the network with `searchLineInBuf(ssid+DELIM_FIELDS, false)`, a substring match anywhere in the line.
  - It returns the *first* matching line. That can be an older, disabled duplicate with the same SSID (duplicates exist, created by the client), or a different SSID that ends with the requested one (`"xmoto-peter"` matches `"moto-peter\t"`).
  - wpa_supplicant then connects to another network ID with the same SSID (here 30). `wpaConnectCmd` compares the status `id=` with the ID it chose and returns `ERROR`.
  - **Fix:** split each `list_networks` line into fields and compare the SSID field exactly. If there are several matches, prefer the enabled one, or the one with the highest priority.
- **D4b.** `wpaConnectCmd` (`:883, :938`) and other places (`:1064, :1757, :2165`) search for `"id="+netid+"\n"` with `at_start=true`. `searchLineInBuf()` (`:1543`) strips the trailing `\n` from the mask and then uses `line.find()`. So `id=3` also matches `id=30`, `id=31`, ... A wrong network can be reported as `SUCCESS`, and the "already connected" check by `NETID` (`:1757`) can return a false success.
  - **Fix:** compare the whole line (`line == mask_stripped`), or add an exact-match mode.
- **D4c.** When the network ID doesn't match but `wpa_state=COMPLETED` for the requested SSID, returning `ERROR` doesn't tell the client anything useful. Consider returning `SUCCESS`, or adding an explicit `"ERROR"` reason field such as `"NETID MISMATCH"`, `"AUTHENTICATION FAILED"` or `"TIMEOUT"`. The pc-networkmanager client currently guesses "wrong password" from a bare `ERROR`.

### D5. `getNetId()` returns a JSON object from a function declared to return `int`
- `src/nmworkerwpa.cpp:1811`: `return JSON_RESULT_ERR;` in `int NmWorkerWpa::getNetId(...)`.
- nlohmann's implicit conversion of an object to `int` throws `type_error` at runtime. The dispatcher catches it and returns `INTERNAL ERROR` instead of a clean `ERROR`.
- **Fix:** `return -1;`. Also check `wpaSelectCmd` (declared `json`, returns `bool` values `false`/`true`, at `:951`).

### D6. `WPA_ADD` returns the new network as `[DISABLED]`
- The `WPA_ADD` reply shows `"flags":"[DISABLED]"` (pc-networkmanager `error-add-network.txt`).
- That is wpa_supplicant's normal behaviour after `ADD_NETWORK`. The client must then connect by the returned `network id`, which `WPA_CONNECT` enables.
- Not a bug in itself. It's worth documenting in `doc/commands.md` together with D4a, because connecting by SSID after an add can pick an older duplicate.

### D7. The documentation doesn't explain how `IF_LIST` `STATUS` relates to "up"
- `Tool::getMediaStatus()` (`src/tool.cpp:1030-1063`) reports `NO_CARRIER` both for a wlan that is UP but not associated, and for a disabled interface.
- The pc-networkmanager client used `NO_CARRIER` to mean "interface disabled, don't scan", and so never scanned while disconnected.
- **Suggestion:** document in `doc/commands.md` that `STATUS` is only the media state, and that clients must use the `UP` flag to know whether the interface is enabled.

### D8. Minor
- `src/nmworkerwpa.cpp:1766` (and `:2174`): the "already connected by BSSID" check uses `searchLineInBuf("bssid="+bssid, true)`, a prefix match on the BSSID text. It is harmless for full MAC addresses but inconsistent with D4b.
- The receiver loop sleeps 200 ms after every request (`src/nmdaemon.cpp:95`), and the dispatcher sleeps 500 ms per loop (`:175`). Each request therefore has up to about 0.7 s of extra delay. A condition variable on the `requests` queue would remove the dispatcher's polling.

### D9. After a `WIFI_SCAN` on an associated interface, wpa_supplicant often roams (not a foreground/background-scan problem)
Found on 2026-12-05 while testing the pc-networkmanager client, whose periodic refresh used to send `WIFI_SCAN` every 60–180 s. Investigated on 2026-12-05/06 with the kernel and wpa_supplicant sources (FreeBSD 15.1, iwlwifi through LinuxKPI, wpa_supplicant 2.11).

**Correction:** the first version of this entry said the scan itself takes the station out of its connected state, and proposed `IEEE80211_IOC_SCAN_BGSCAN` as the fix. Both were wrong; see below.

**Observed:**
- wlan0 was associated to `ppp-rrr` and stable for 60 s with no scans.
- After a `WIFI_SCAN` (about 5 s), syslog showed wpa_supplicant switching to the other access point of the same network:
  - `Trying to associate with 3a:07:16:35:3c:f0`
  - a first failure (`ioctl[SIOCS80211, op=20, ...]: Can't assign requested address`, `CTRL-EVENT-DISCONNECTED`, BSSID put on the ignore list for 10 s)
  - success about 1 s later
  - dhclient then removed the IPv4 address and got it back about 6 s later
- Syslog shows 5 such roams during the tests on 2026-12-05 (20:58, 20:59, 21:19, 21:21 and 21:45), from about 12 active scans, in both directions between `3a:07:16:e6:87:54` and `3a:07:16:35:3c:f0`.
- During the switch, `ifconfig` showed `no carrier` / `wpa_state=SCANNING` and `WIFI_STATUS` returned an empty SSID/BSSID. This is the "bouncing" status seen in NetworkTray.

**What the sources show:**
- **The scan doesn't disconnect.** net80211 doesn't change the station state for a scan (`ieee80211_scan_sw.c`, `ieee80211_swscan_start_scan_locked()`), foreground or background.
- **Background scanning doesn't exist for iwlwifi here.**
  - LinuxKPI advertises `IEEE80211_C_BGSCAN` only when built with `LKPI_80211_BGSCAN`, which is commented out (`sys/compat/linuxkpi/common/src/linux_80211.c:81`).
  - net80211 then removes `IEEE80211_IOC_SCAN_BGSCAN` from every request (`ieee80211_ioctl.c`, `ieee80211_scanreq()`). Un-commenting it in `execCmdScan()` would change nothing.
- **One scan covers both bands.** iwlwifi sets `SINGLE_SCAN_ON_ALL_BANDS` (`sys/contrib/dev/iwlwifi/mvm/mac80211.c:523`), so LinuxKPI's firmware scan (`lkpi_ic_scan_start()`) always includes every 2.4 GHz and 5 GHz channel.
- **Why wpa_supplicant roams:**
  - `driver_bsd` turns every `RTM_IEEE80211_SCAN` message into `EVENT_SCAN_RESULTS` (`src/drivers/driver_bsd.c:838`), so wpa_supplicant re-runs network selection after *any* scan, including scans started by nmdaemon, `ifconfig wlan0 scan` or itself.
  - `wpa_supplicant_need_to_roam()` (`wpa_supplicant/events.c:2359`) roams if the current BSS is not in the results, or wasn't seen in the last scan; otherwise it compares signal levels.
- **The scan results it judges by are unreliable.**
  - After a scan, one access point's entries (both bands) had `SIGNAL == NOISE`, i.e. RSSI 0.
  - The entries of the access point the station was associated with kept exactly the same values for 30 minutes (-71/-76/-77 dBm), so they were not refreshed.
  - In another scan, the other access point came back at -33 dBm and wpa_supplicant moved there. That move is reasonable, but the next scan reverses it.
  - This looks like a LinuxKPI/iwlwifi scan-reporting problem (the RSSI of some entries, and the associated BSS not being refreshed). It is a candidate for a FreeBSD bug report, not an nmdaemon bug.
- **Why active scans are still needed:**
  - While associated, net80211 adds or updates scan-cache entries only while a scan runs (`ieee80211_sta.c`, beacon handling under `IEEE80211_F_SCAN`).
  - So without active scans the cached list (`WIFI_SCAN_RESULTS`) is frozen: no new networks, stale signal values.
  - Entries are not dropped quickly; the 5 GHz entries were still there after 30 minutes.

**Possible nmdaemon follow-ups** (none of them removes the roaming, which is wpa_supplicant's decision):
- Document in `doc/commands.md` that `WIFI_SCAN` on an associated interface can trigger a roam by wpa_supplicant, and that `WIFI_SCAN_RESULTS` is the non-disruptive alternative.
- In `execCmdScan()`, don't keep `IEEE80211_IOC_SCAN_BGSCAN` as a commented-out "fix": it has no effect on this hardware.

**Client side (pc-networkmanager, problems N2/N3):**
- The periodic refresh scans actively only while the interface is not associated, or at most every 10 minutes while associated (configurable, 0 = never). Otherwise it reads `WIFI_SCAN_RESULTS`.
- Explicit user actions ("Scan Wifi", opening the tray menu at most once a minute, wificonfig "Rescan") always scan actively.

**Resolution (2026-12-06):** documentation only, as scoped - `doc/commands.md`'s `WIFI_SCAN` entry now notes that it can make wpa_supplicant roam on an associated interface, and points clients at `WIFI_SCAN_RESULTS` as the non-disruptive alternative. The other follow-up this entry named - removing the dead, commented-out `IEEE80211_IOC_SCAN_BGSCAN` line in `execCmdScan()` (`nmworkerieee80211.cpp:276`), since it has no effect on this hardware - is still open.

---

The following three problems were found on 2026-12-06 while connecting to the 5 GHz network `Freebox-2AE167` from the pc-networkmanager tray, with the default `WPA_CONNECT` by SSID.

Evidence:
- the client log
- `/var/log/nmdaemon.log` (21:54 and 22:16)
- syslog
- a wpa_supplicant control-interface monitor attached at debug level (`ATTACH` + `LEVEL 0`; wpa_supplicant's own settings unchanged), which recorded the 22:16 attempt

Test setup:
- FreeBSD 15.1, iwlwifi (Intel AC 9560) through LinuxKPI, wpa_supplicant 2.11
- network 30 = `Freebox-2AE167` (WPA2-PSK, 5 GHz, BSSID `3a:07:16:e6:87:50`)
- network 14 = `ppp-rrr` (2.4 GHz)

**Outcome:**
- The first attempt (21:54) returned `NETID MISMATCH`: still on ppp-rrr.
- The second attempt (22:16) returned `SUCCESS`, but only after the interface down/up workaround (D11) had forced a real scan.
- In both cases the network disappeared from the kernel scan cache, and therefore from the tray's menu, right after the failed step.

### D10. `WPA_CONNECT` lets wpa_supplicant decide on a stale kernel scan cache; the target network can be missing from it
- **Mechanism:**
  - `wpaConnectCmd` sends `DISCONNECT`, then `REASSOCIATE`.
  - wpa_supplicant then scans for the configured SSIDs. On FreeBSD, `driver_bsd` adds `IEEE80211_IOC_SCAN_CHECK` to such scans (`src/drivers/driver_bsd.c:1440`).
  - If the last scan is younger than `scanvalid` (60 s), net80211 answers from its cache, without scanning, as soon as its own matcher finds any candidate (`ieee80211_scan_sw.c`, `ieee80211_swscan_check_scan()`, lines 288–318).
- **Observed:**
  - 21:54: the "scan" after `REASSOCIATE` completed in 0.6 s (a real dual-band scan takes about 5 s).
  - 22:16:37: wpa_supplicant's debug output shows `BSS: Remove id 24 BSSID 3a:07:16:e6:87:50 SSID 'Freebox-2AE167' due to no match in scan`. The target was no longer in the cache, although a real scan at 22:16:20 had found it, and wpa_supplicant selected ppp-rrr.
- **Why the entry goes missing:**
  - The entries of this access point come back from the firmware scan with RSSI 0 (see D9), and net80211's matcher rejects entries with RSSI below `STA_RSSI_MIN` (8, `ieee80211_scan_sta.c`).
  - Entries not seen in more than `STA_PURGE_SCANS` (2) scans are dropped.
  - Not verified: whether the cache-only "scans" of `SCAN_CHECK` also count for that aging.
- **There is no way to force a fresh scan through wpa_supplicant** while the cache is less than 60 s old: its own `SCAN` command also includes an SSID, so it gets `SCAN_CHECK` too.
- **Possible fix:** in `wpaConnectCmd`, before `REASSOCIATE`, run a real kernel scan without `SCAN_CHECK` (as `execCmdScan()` does) and wait for its scan-done event. Optionally, check that the target SSID is in the results before going on, and return `NOT AVAILABLE` if it isn't.

### D11. The first association attempt after leaving the current access point is aborted at once; the down/up workaround then kills dhclient
- **Observed at 22:16:20 (debug monitor):**
  - `Request to deauthenticate - bssid=3a:07:16:35:3c:f0 … reason=3 (DEAUTH_LEAVING)`
  - `Trying to associate with 3a:07:16:e6:87:50 (SSID='Freebox-2AE167' freq=5200 MHz)`
  - within the same millisecond, `Event DISASSOC (1) received` → `CTRL-EVENT-DISCONNECTED bssid=3a:07:16:e6:87:50 reason=0` → `BSSID 3a:07:16:e6:87:50 ignore list count incremented to 2, ignoring for 10 seconds`
  - wpa_supplicant then fell back to ppp-rrr.
- **The same "first attempt fails at once, the retry about 1 s later succeeds" pattern** is in syslog for every roam on 2026-12-05/06 (see D9). The `ioctl[SIOCS80211, op=20 …]: Can't assign requested address` line logged at the same time is `IEEE80211_IOC_DELKEY` (harmless key cleanup), not the cause.
- **Likely cause (not proven):** the disassociation event from leaving the *old* access point arrives after the new attempt has started. `driver_bsd` reports it as a disassociation, so wpa_supplicant aborts the *new* attempt and ignore-lists the target for 10 s.
- **Effect on `WPA_CONNECT`:**
  - `DISCONNECT` + `REASSOCIATE` is exactly the situation that triggers this.
  - When it hits, `REASSOCIATE` ends on another network, and `wpaConnectCmd` runs its "badly working drivers" workaround: interface down, then up (`Tool::setIfFlags`).
  - That makes dhclient exit (`Interface wlan0 is down, dhclient exiting`) and devd restart it. The IPv4 address is gone for a few seconds.
  - At 21:54 the workaround didn't help: the target was still ignore-listed, so wpa_supplicant joined ppp-rrr again → `NETID MISMATCH`.
  - At 22:16 it helped only by accident: the interface "up" led to a real scan, and the ignore entry had expired. wpa_supplicant joined Freebox-2AE167 → `SUCCESS`.
- **Possible fix:**
  - After `DISCONNECT`, wait until wpa_supplicant reports `CTRL-EVENT-DISCONNECTED` plus a short delay (about 1 s) before `REASSOCIATE`.
  - Instead of the interface down/up, wait for `CTRL-EVENT-CONNECTED` with the requested network id. If it doesn't come, or another network was joined, wait out the 10 s ignore period, rescan (D10) and retry once.
  - Use the interface down/up workaround, if at all, only when `wpa_state` never reaches `COMPLETED`, not when another network was joined (`NETID MISMATCH`).

### D12. The raised priority stays after `WPA_CONNECT`, so later scans can make wpa_supplicant switch networks on its own
- `wpaConnectCmd` gives the requested network priority 500 (`MAX_PRIORITY`) and the previously connected one 200 (`HIGH_PRIORITY`). Nothing resets this when the attempt fails.
- **Observed:**
  - After the failed attempt at 21:54, network 30 kept priority 500 (`wpa_cli get_network 30 priority` → `500`).
  - At 22:16:20 the user's "Scan Wifi" (a plain `WIFI_SCAN`) made Freebox-2AE167 visible again, and wpa_supplicant left ppp-rrr *by itself* to try it, because 500 > 200. No `WPA_CONNECT` was involved, and the user didn't expect a network change at that point.
- The priorities are runtime-only (the saved `wpa_supplicant.conf` entry for network 30 has no `priority`), so they are lost when wpa_supplicant restarts. Until then, every scan, from any tool, can cause such a switch.
- **To decide:**
  - Should a *failed* `WPA_CONNECT` restore the previous priorities?
  - Is raising priorities the right way to request a connection at all? Alternatives: `SELECT_NETWORK` was rejected because it disables all other networks. Others are a temporary BSSID/SSID pin removed after the connect, or reverting the priorities once the requested network is connected.
