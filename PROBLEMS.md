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

### D13. `WPA_LIST` with `"DETAILS": true` fails with `INTERNAL ERROR`; leftover `nmd_wpaw.*` sockets pile up in `/var/run`
Found on 2026-12-09: wificonfig requests the detailed list (`pc-networkmanager/src/wificonfig/wificonfigwidgetbase.cpp:1028`) and gets `{"ERROR":"INTERNAL ERROR","RESULT":"ERROR"}`. The tray is not affected; it uses `"DETAILS": false`.

**Log:**
```
nmdaemon.cpp:134   INFO| Received valid request: {"CMD":"WPA_LIST","DATA":{"DETAILS":true,"INTERFACE NAME":"wlan0"},"SCOPE":"WPA"}
nmworkerwpa.cpp:733 INFO| wpaCtrlCmd sending command: LIST_NETWORKS
nmworkerwpa.cpp:433  ERR| GetWpaNetworkParams cannot connect to client socket /var/run/nmd_wpaw.1725067 : Address already in use
nmdaemon.cpp:219    ERR| Exception in worker: std::exception
nmdaemon.cpp:224   INFO| Got result from worker: {"ERROR":"INTERNAL ERROR","RESULT":"ERROR"}
```
- Every detailed `WPA_LIST` in `/var/log/nmdaemon.log` has failed this way: 6 requests, 6 failures, from 2025-06-03 to 2026-12-09. With about 31 configured networks it fails practically every time.
- 60 stale `nmd_wpaw.*` sockets were in `/var/run`, all created at 10:55 by this request.

**How it works:** `getSuppParamsAsync()` (`src/nmworkerwpa.cpp:339`) starts one async task per configured network (`:362`). Each task, `GetWpaNetworkParams()` (`:419`), opens its own control socket to wpa_supplicant named `/var/run/nmd_wpaw.<random number>`.

**Defects:**
1. **Duplicate socket names → `Address already in use`.**
   - All tasks run at the same time and draw their numbers from one shared `std::mt19937` (`Tool::getRandomInt()`, `src/tool.h:63-64`, `src/tool.cpp:1477`).
   - `std::mt19937` isn't thread-safe: concurrent calls can return the same value (or corrupt the generator state), so two tasks bind the same path and the second `bind()` fails.
   - The range of 1,000,000 values doesn't help against that, and it was meant for one caller at a time.
2. **The socket that is bound is never removed, and the error names the wrong path.**
   - `GetWpaNetworkParams()` binds to `GetRandomSockCliAddr()` (`:430`, `:119`), which draws a *second* random number.
   - But it builds `cliSockAddr` from the *first* one (`rnd_suffix`, `:421`), and uses that for the error message (`:432`) and for `unlink()` (`:442`, `:484`).
   - So each task leaves its real socket file behind in `/var/run`, and `unlink()` removes a path that was never created.
3. **One failed network makes the whole command fail.**
   - The task's `WpaCommunicationException` is caught only around `when_all(...).get()` (`:373-377`), which doesn't rethrow the tasks' exceptions.
   - The later `rt.get()` (`:380`) rethrows outside any `try`, so the exception reaches the dispatcher (`src/nmdaemon.cpp:219`) and the reply is `INTERNAL ERROR` instead of the list.
4. **The log hides the reason.** `WpaCommunicationException::what()` (`src/nmworkerwpa.h:34`) is non-const, so it doesn't override `std::exception::what()`. The dispatcher's `catch(std::exception& e)` therefore logs just `std::exception`. Other exception classes with the same pattern have the same problem.

**Possible fixes:**
- **Unique socket names without a random generator,** for example `csaPrefix + std::to_string(getpid()) + "." + std::to_string(++counter)` with a `static std::atomic<unsigned long>` counter. Alternatively, protect `Tool::getRandomInt()` with a mutex or give each thread its own generator (`thread_local`); that removes the race but still allows rare collisions.
- **One path per call:** compute it once in `GetWpaNetworkParams()` and use it for `bind()`, the log and `unlink()`. Unlink it on every exit path after a successful bind, for example with a small RAII guard.
- **Per-task error handling:** wrap each `rt.get()` in `try/catch`. A network whose parameters can't be read is logged and returned without the details, and the rest of the list is still returned.
- **Exception messages:** declare `what()` as `const noexcept override` in `WpaCommunicationException` and the other exception classes with the same pattern.
- **Optional:** remove leftover `/var/run/nmd_wpaw.*` files when nmdaemon starts. Until then they can be removed by hand while nmdaemon is idle: `doas rm /var/run/nmd_wpaw.*`.

### D14. `WIFI_SCAN` (and the pre-connect scan of `WPA_CONNECT`) is a passive scan with iwlwifi
Found on 2026-12-09 while investigating why `Freebox-2AE167` (5 GHz) is often missing from scan results (pc-networkmanager investigation, see the FreeBSD bug-report draft in `pc-networkmanager/wifi-investigation/`).

- `Tool::runActiveScanAndWait()` (`src/tool.cpp:1074`) requests `IEEE80211_IOC_SCAN_ACTIVE`, but with **no SSID**: `sr.sr_nssid = 0` (`:1104`). It is used by `WIFI_SCAN` and, since the D10 fix, by `WPA_CONNECT` before `REASSOCIATE`.
- **Path to a passive scan:**
  - net80211 copies the empty SSID list into the scan state (`ieee80211_scan_copy_ssid()`).
  - With a scan-offload driver like iwlwifi through LinuxKPI, net80211 doesn't send probe requests itself. LinuxKPI passes the SSID list unchanged (`hw_req->req.n_ssids = ss->ss_nssid`, `sys/compat/linuxkpi/common/src/linux_80211.c:4893`).
  - iwlwifi treats `n_ssids == 0` as **forced passive** (`IWL_UMAC_SCAN_GEN_FLAGS_V2_FORCE_PASSIVE`, `sys/contrib/dev/iwlwifi/mvm/scan.c:2103`), following Linux's cfg80211 convention: an active broadcast scan needs one zero-length (wildcard) SSID.
  - Native net80211 drivers (iwx, iwm, ...) are not affected: net80211 sends broadcast probe requests itself unless `IEEE80211_IOC_SCAN_NOBCAST` is set.
- **Effect:** a passive scan finds an access point only if it beacons while the radio listens on its channel. iwlwifi listens 110 ms per channel, and 44 ms per fragment while associated. The Freebox beacons every 120 TU (about 123 ms), so a passive scan misses it about 1 time in 10 when not associated, and about 2 times in 3 while associated.
- **Fix:** request one wildcard SSID in `runActiveScanAndWait()`:
  ```cpp
  sr.sr_nssid = 1;
  sr.sr_ssid[0].len = 0;      // zero-length = wildcard SSID -> broadcast probe requests
  ```
  wpa_supplicant's own scans already do this, through `driver_bsd`. The real fix belongs in LinuxKPI (add the wildcard SSID itself when net80211 asks for an active scan without SSIDs); that is part of the FreeBSD bug-report draft.
- **Not the main cause of the missing networks.** On this machine, with iwlwifi, even wpa_supplicant's *active* scans delivered no frames at all (firmware scan without results; LinuxKPI/iwlwifi problem, see the bug-report draft). With the native `iwx(4)` driver on the same card, scans found ppp-rrr and Freebox-2AE167 every time.

### D15. After an association, scans with native net80211 drivers only cover the current band
Found on 2026-12-09 while testing the D14 fix with `iwx(4)`: associated on ppp-rrr (2.4 GHz), three `WIFI_SCAN` requests in a row scanned only channels 1-11 and never found `Freebox-2AE167` (5 GHz, channel 40). The kernel log (`wlandebug +scan`) showed `desired mode 11ng` and `scan set 1g, 6g, 11g, 7g, 2g, ... 10g`.

This isn't an nmdaemon bug: it comes from wpa_supplicant and net80211. nmdaemon can work around it, though.

- **Cause:**
  1. wpa_supplicant's `driver_bsd` calls `bsd_set_mediaopt(drv, IFM_OMASK, 0 /* STA */)` in `wpa_driver_bsd_scan()` (on every scan) and in `wpa_driver_bsd_associate()`. `bsd_set_mediaopt()` reads `ifm_current` with `SIOCGIFMEDIA`, changes the opmode bits and writes the whole word back with `SIOCSIFMEDIA` (`/usr/src/contrib/wpa/src/drivers/driver_bsd.c:251-262`). This is in base wpa_supplicant 2.11 and in the 2.12 port.
  2. While associated, net80211 reports the active media as the current one: `ieee80211_media_status()` sets `imr->ifm_current = imr->ifm_active` (`sys/net80211/ieee80211.c:2306`), e.g. `MCS mode 11ng`.
  3. Writing that word back goes through `ieee80211_media_change()`, which sets `vap->iv_des_mode = IEEE80211_MODE_11NG` (`ieee80211.c:2190-2200`).
  4. net80211's station scan builds its channel list from `iv_des_mode` (`makescanlist()`, `sys/net80211/ieee80211_scan_sta.c:570, 610-670`). From then on only the 2.4 GHz channels are scanned; after an association on 5 GHz, only 5 GHz.
- **Effect:**
  - Affects native net80211 drivers (iwx, iwm, ...). Once associated, neither wpa_supplicant's scans nor nmdaemon's `WIFI_SCAN` and pre-connect scan (D10) visit the other band again. Networks there only show while older entries stay in the scan cache, then disappear.
  - **iwlwifi is not affected:** LinuxKPI ignores net80211's channel list (`LKPI_80211_USE_SCANLIST` is not defined in `linux_80211.c`) and always requests all channels.
- **Reproduced:**

  | | desired mode | channels scanned | Freebox-2AE167 |
  |---|---|---|---|
  | after `ifconfig wlan0 media autoselect` | auto | 20 (2.4 + 5 GHz) | found |
  | after one `wpa_cli scan` | 11ng | 11 (2.4 GHz only) | not scanned |

  The association stayed up during the `media autoselect`.
- **Workaround in nmdaemon:** reset the desired mode to autoselect right before the scan request in `Tool::runActiveScanAndWait()` (`src/tool.cpp`), with the same socket. Needs `#include <net/if_media.h>`.
  ```cpp
  // D15: wpa_supplicant's driver_bsd writes the media word back on every scan
  // and association; while associated, net80211 reports the active media
  // (e.g. "MCS mode 11ng") as the current one, so the desired mode gets fixed
  // to the current band and net80211 scans only that band. Resetting it to
  // autoselect only changes vap->iv_des_mode (no reassociation).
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
  ```
- **Why it doesn't break the current connection:**
  - `ifmedia_ioctl()` (`sys/net/if_media.c:221`) only calls `ieee80211_media_change()`. That function only sets `iv_des_mode`, with no state-machine kick, reset or reassociation (see its `XXX kick state machine if up+running` comment).
  - AUTO is the value a new vap starts with, and it accepts more than 11ng everywhere `iv_des_mode` is used:
    - the scan list;
    - `match_bss()` (`ieee80211_scan_sta.c:1032`) and the 11b check (`:1140`);
    - desired-channel ioctls (`ieee80211_ioctl.c:2011, 2076, 2099`), which nmdaemon doesn't use.
  - wlan0 runs with `roaming MANUAL`, so wpa_supplicant, not net80211, decides about (re)association.
- **Caveats:**
  - **Temporary:** wpa_supplicant's next scan sets 11ng again. Only nmdaemon's own scans benefit. wpa_supplicant takes its results from the kernel cache, so after an nmdaemon scan it sees the other band too.
  - **More band switching:** wpa_supplicant will then switch to higher-priority networks on the other band, as configured (on 2026-12-09 it switched from ppp-rrr to moto-peter, priority 500 > 200, right after such a scan). This is the configured behaviour, but more visible than before.
  - **A fixed mode is lost:** a mode set on purpose (e.g. `ifconfig wlan0 mode 11a`) is overwritten. While associated, it can't be told apart from wpa_supplicant's write-back (both appear as `ifm_current = ifm_active`). wpa_supplicant overwrites it anyway. An `nmdaemon.conf` option could disable the reset.
  - **Harmless race:** if a wpa_supplicant scan writes 11ng between the reset and the scan request, that one scan covers only the current band.
  - **No effect with iwlwifi** (see above); harmless there.
- **Real fix (outside nmdaemon; not yet in the FreeBSD bug-report draft in `pc-networkmanager/wifi-investigation/`):**
  - wpa_supplicant: `bsd_set_mediaopt()` should skip `SIOCSIFMEDIA` when `(media & mask) == mode` already.
  - net80211: `ieee80211_media_status()` should not report `ifm_active` as `ifm_current`.

**Resolution (2026-12-09):** implemented as proposed, in `Tool::runActiveScanAndWait()` (`src/tool.cpp`), right before the `SIOCS80211` scan request. Before implementing, re-checked the mechanism against this machine's actual running stack rather than assuming the earlier source review (done against FreeBSD base's vendored wpa_supplicant) still applied: the real binary in use is `/usr/local/sbin/wpa_supplicant` (ports, v2.12), and the driver was confirmed as `iwx0` via `pciconf`, not `iwlwifi` - meaning D15 (not D14) is what the earlier WIFI_SCAN test in this conversation had actually reproduced (missing `Freebox-2AE167` while associated), not the iwlwifi firmware issue it was first attributed to. Verified live, before/after:
- Before the fix: `ifconfig wlan0` showed `media: IEEE 802.11 Wireless Ethernet MCS mode 11ng` while associated to `moto-peter`; a `WIFI_SCAN` only returned `moto-peter` and `ppp-rrr` (both 2.4 GHz) - `Freebox-2AE167` (5 GHz) never appeared.
- After the fix: the same `WIFI_SCAN` also returned `Freebox-2AE167` (channel 40). `wpa_state` stayed `COMPLETED` throughout with the same BSSID - no disconnect, no reassociation. No "cannot reset media" warning was logged (the reset needs root, which `nmdaemon` has). As documented above, the media word was back to `11ng` again shortly after (the "Temporary" caveat) - only `nmdaemon`'s own scans benefit, exactly as expected.

### D16. `WPA_CONNECT` answers `ERROR` while the connection is still in progress; the pre-connect scan (D10) doesn't scan after `DISCONNECT`
Found on 2026-12-09, 14:09:53. The tray sent `WPA_CONNECT` NETID 29 (moto-peter) with the iwx driver and got `{"RESULT":"ERROR"}`, yet wlan0 was connected to moto-peter a second later.

Timeline (`/var/log/nmdaemon.log`, `/var/log/messages`):

| Time | Source | Event |
|---|---|---|
| 14:09:53.5 | nmdaemon | `WPA_CONNECT` NETID 29: `ENABLE_NETWORK 29`; priorities 14→200, 29→500 |
| 14:09:56.5–57.1 | nmdaemon | `DISCONNECT`; wlan0 down (`reason=3 locally_generated=1`) |
| 14:09:57.1 | nmdaemon | Pre-connect scan (D10) "completes" in under 1 ms, then `ATTACH` and `REASSOCIATE` |
| 14:09:58.3 | wpa_supplicant | First scan: `BSS-REMOVED` for moto-peter **and** ppp-rrr (ppp-rrr is at -26 dBm) |
| 14:09:58–14:10:24 | wpa_supplicant | 6 scans, each ending in `NETWORK-NOT-FOUND` |
| 14:10:28.017 | nmdaemon | "Associated with" not received; `wpaConnectCmd did not receive CTRL-EVENT-CONNECTED, trying to connect`; returns `{"RESULT":"ERROR"}` |
| 14:10:28 | wpa_supplicant | `Detach monitor that cannot receive messages: /var/run/nmd_wpaw.18093.1`; associates with moto-peter; `CTRL-EVENT-CONNECTED` in the same second |
| 14:10:33 | dhclient | 10.54.226.245 |

#### D16a. The wait after `REASSOCIATE` ends in a plain `ERROR`
- `wpaCtrlCmd(COMMAND_REASSOCIATE, "Associated with", ifname)` waits at most `2*WAIT_CYCLES+1` = 101 × `WAIT_TIME` (300 ms), about 30 s (`src/nmworkerwpa.cpp:1295-1310`).
- When that wait times out, `wpaConnectCmd()` returns `JSON_RESULT_ERR` at once (`src/nmworkerwpa.cpp:920-924`). The log message says "trying to connect", but nothing more is tried.
- The status check after it never runs: `COMPLETED` → SUCCESS, D4c `NETID MISMATCH` / `TIMEOUT`, and the down/up workaround. It only runs when `REASSOCIATE` itself succeeded.
- wpa_supplicant doesn't give up on an enabled network: it keeps scanning every ~5 s and connects as soon as it sees the network. A connect therefore doesn't really fail after a fixed time; it completes later or never. Today the search took 31 s against a 30 s limit.
- **Effect:** the client shows a connect error, then the connection appears by itself (the tray's status polling picks it up).
- **Proposed fix:**
  1. Raise the wait moderately, e.g. 45-60 s. It must stay below the client's `WPA_CONNECT` read timeout (pc-networkmanager: `CONNECT_READ_WAIT_TIME_MSEC` = 90 s, `src/NMDaemonClient/nmdaemonclient.h:148`).
  2. When it expires, check `STATUS` and return an accurate result instead of plain `ERROR`:
     - `wpa_state=COMPLETED` with the requested id → SUCCESS;
     - `COMPLETED` with another id → `NETID MISMATCH`;
     - not connected yet → a **new, distinct result** (e.g. `"NOT CONNECTED YET"` / `"IN PROGRESS"`). Include the last `wpa_state` and whether `CTRL-EVENT-NETWORK-NOT-FOUND` was seen during the wait, if possible.
  3. Return a real failure only for a real reason: `AUTHENTICATION FAILED` for `CTRL-EVENT-SSID-TEMP-DISABLED ... reason=WRONG_KEY` or a 4-way handshake failure (the events are already received in this loop).
  4. **Not** plain `TIMEOUT`: pc-networkmanager's tray takes `TIMEOUT` on a secured network as a possible wrong key and asks for the password.
  5. Fix the misleading log message.
- **Client side (pc-networkmanager):** show the new result as "still connecting" instead of an error box, and let the status polling show the connection when it completes. This also fills the missing "connecting…" state noted in pc-networkmanager's FIX_PLAN.md.
- **Why not only a longer wait:** any fixed limit is a guess, and the client's connection to nmdaemon stays locked for the whole request, so the tray gets no status updates meanwhile.
- **Why not only a re-check in the client:** the client sees only the final JSON, not wpa_supplicant's events. It can't tell "still searching" from "wrong key", and every client would have to repeat the workaround.
- **Minor:** the wait loop reads at most one event per 300 ms (`recv(MSG_DONTWAIT)` followed by `sleep_for(WAIT_TIME)`). If wpa_supplicant sends events faster, for example many `CTRL-EVENT-BSS-ADDED` after a scan, nmdaemon falls behind: it sees "Associated with" late, and wpa_supplicant may detach the monitor because its socket buffer is full. Reading all pending messages in each iteration avoids this.

#### D16b. The pre-connect scan (D10 fix) doesn't scan when it runs after `DISCONNECT`
- In `wpaConnectCmd()`, `Tool::runActiveScanAndWait()` runs after `DISCONNECT` and before `REASSOCIATE` (`src/nmworkerwpa.cpp:901-918`). In the log above it "completed" in under 1 ms (DISCONNECT reply at 14:09:57.109, ATTACH at 14:09:57.109).
- **Why it can't work in this order:**
  - `DISCONNECT` → driver_bsd MLME disassoc → net80211 moves the vap to INIT (`sys/net80211/ieee80211_ioctl.c:1414`). Entering INIT **flushes the kernel scan cache** (`ieee80211_scan_flush()`, `sys/net80211/ieee80211_proto.c:2679`).
  - In INIT, `ieee80211_scanreq()` doesn't start a scan. It stores the parameters (`IEEE80211_FEXT_SCANREQ`) and requests the SCAN state asynchronously (`ieee80211_ioctl.c`, the `iv_state == IEEE80211_S_INIT` branch after line 2640).
  - `runActiveScanAndWait()` accepts **any** `RTM_IEEE80211`/`RTM_IEEE80211_SCAN` message for the interface (`src/tool.cpp`, the `do ... while` loop). A scan-done notification from another source (a cancelled or concurrent scan) ends the wait at once, and the result is reported as `COMPLETED`.
- **Effect:** the pre-connect scan provides no fresh results, and the kernel cache is empty after `DISCONNECT` anyway. wpa_supplicant has to find the network with its own scans after `REASSOCIATE`; that's where the 31 s were spent (see D16c).
- **Proposed fix (to be decided):**
  - Run the scan **before** `DISCONNECT`, while associated, so that it actually scans. It also gives wpa_supplicant's BSS table fresh entries. The kernel cache is still flushed by the later `DISCONNECT`.
  - Make `runActiveScanAndWait()` stricter: if the vap isn't in RUN/SCAN-capable state, wait for the state change; ignore a scan-done that arrives before the scan could have run (e.g. under 100 ms); log the duration of every scan.
  - Alternatively, drop `DISCONNECT` and only `REASSOCIATE` (or `SELECT_NETWORK`-like behaviour), so the cache isn't flushed. This needs testing with D11 (the stale-DISASSOC problem) in mind.

#### D16c. Open question: why wpa_supplicant's scans found nothing for 30 s
- The first scan after `REASSOCIATE` removed even ppp-rrr, the AP next to the PC, and the next 5 scans found neither moto-peter (2.4 GHz ch 1) nor ppp-rrr (2.4 GHz ch 6). D15 isn't involved: both networks are on 2.4 GHz, the band of the previous association.
- Not proven: kernel scan debug and wpa_supplicant debug were both off at 14:09.
- The same symptom occurred the same morning with iwlwifi: after `wpa_cli disable_network 30`, scans returned nothing while disconnected. So after a disassociation, scans come back empty for a while with **both** drivers. Both load the **same firmware**: `iwlwifi-QuZ-a0-jf-b0-77`, version `77.f39cc7f9.0` (iwx0 dmesg: `fw 77.f39cc7f9.0`). Hypothesis only; it also fits the FreeBSD bug-report draft in `pc-networkmanager/wifi-investigation/`.
- **To reproduce:** while wlan0 is connected, enable `doas wlandebug -i wlan0 +scan+state` and wpa_supplicant debug logging (`wpa_cli -i wlan0 log_level DEBUG`). Send `WPA_CONNECT` for another network in range, then restore both settings. wlan0 drops for up to a minute.
- Reproduced again live on 2026-12-09 while verifying D16a/D16b below: `CTRL-EVENT-NETWORK-NOT-FOUND` repeated every ~5.4s for 45+ seconds after a `WPA_CONNECT` to `ppp-rrr`, with wlan0 stuck in `wpa_state=SCANNING` well past nmdaemon's own new 45s wait window. Still an open question; not fixed, not made worse by D16a/D16b - those two just report this state accurately now instead of masking it as a bare `ERROR` or a falsely-instant `NETID MISMATCH`.

**Resolution (2026-12-09):**
- **D16a** - implemented. The `REASSOCIATE` wait is now a dedicated loop (not the generic `wpaCtrlCmd` wait helper) that: waits up to 150 cycles × 300ms (~45s, comfortably under pc-networkmanager's 90s `WPA_CONNECT` read timeout) instead of ~30s; drains every pending control-interface message each iteration instead of at most one; returns `AUTHENTICATION FAILED` immediately on a 4-way-handshake failure or a `CTRL-EVENT-SSID-TEMP-DISABLED ... reason=WRONG_KEY` for the requested network id (reusing the same event constants and `JSON_RESULT_AUTH_FAILED` already used by `wpaSelectCmd`); and, if the wait expires without an authentication failure, re-checks `STATUS` and returns the new `{"RESULT":"CONNECTING"}` when `wpa_state` hasn't reached `COMPLETED` yet, instead of a bare `ERROR` - leaving the existing `SUCCESS`/`NETID MISMATCH`/`TIMEOUT`/down-up-workaround logic (and D11, still open) untouched for the case where `STATUS` shows `COMPLETED`. The misleading "trying to connect" log line is replaced with an accurate one.
  - **One thing the live test caught and fixed before finalizing:** an early version also treated `"Association request to the driver failed"` as an immediate hard failure (`DRIVER REQUEST FAILED`), copying `wpaSelectCmd`'s own classification. Live testing showed this is exactly the transient, auto-retried glitch D11 documents - after seeing that event, wpa_supplicant kept retrying on its own for ~46s before falling back to a different network, while nmdaemon had already (wrongly) reported a hard failure after ~6s. Fixed by treating it the same as `CTRL-EVENT-NETWORK-NOT-FOUND`: logged, not fatal, since `WPA_CONNECT`'s whole model is "keep waiting, wpa_supplicant doesn't give up on an enabled network" - unlike `WPA_SELECT`'s one-shot semantics, which `wpaSelectCmd` is right to treat more strictly.
- **D16b** - implemented, using the "scan before `DISCONNECT`" option. `Tool::runActiveScanAndWait()` now runs right after the priorities are set and before `DISCONNECT`, while still associated to the old network - so it actually executes (previously, after `DISCONNECT`, net80211's `INIT` state made it a same-millisecond no-op that only stashed scan parameters for an async state transition, per `ieee80211_ioctl.c`'s own `ieee80211_scanreq()`).
- **Verified live together:** `WPA_CONNECT` to `ppp-rrr` (not in range at the time) showed the pre-connect scan actually taking real time before `DISCONNECT` (D16b), survived a transient `"Association request to the driver failed"` without aborting (D16a), logged dozens of drained `CTRL-EVENT-NETWORK-NOT-FOUND`/`CTRL-EVENT-SCAN-RESULTS` pairs over the full ~45s wait with no backlog, hit the new accurate timeout log message, and correctly returned `{"RESULT":"CONNECTING","DATA":{"wpa_state":"SCANNING",...}}` instead of a bare `ERROR` - exactly the D16a design goal. (The underlying slow-scan behavior itself is D16c, still open and unaffected by this fix.)

### D17. Switching `WPA_CONNECT` to a different network fails on the first association attempt: the kernel scan cache is emptied before wpa_supplicant associates
Found on 2026-12-09 while testing D16a/D16b with real connects (iwx driver; wlan0 on Freebox-2AE167, id 30, 5 GHz; target ppp-rrr, id 14, 2.4 GHz channel 11, in range, at about -26 dBm).

#### Test 1 (16:11:04): nmdaemon with D16a/D16b, still with `DISCONNECT`
- Result `NETID MISMATCH` after 25 s; wlan0 back on Freebox-2AE167.
- The pre-connect scan (D16b) really ran: 1.6 s, 16:11:07.1 to 16:11:08.7, before `DISCONNECT`.
- Sequence:

| Time | Event |
|---|---|
| 16:11:08.7–09.3 | `DISCONNECT` |
| 16:11:09.6 | `Trying to associate with 3a:07:16:e6:87:54 (SSID='ppp-rrr' freq=2462 MHz)`, then syslog `ioctl[SIOCS80211, op=21, val=0, arg_len=42]: No such file or directory` and `Association request to the driver failed` |
| 16:11:14.4 | `Authentication with 3a:07:16:e6:87:54 timed out.`; BSSID put on the ignore list (10 s, count 2) |
| 16:11:15–20.7 | 2 scans: `NETWORK-NOT-FOUND`; `BSS-REMOVED` for both ppp-rrr and Freebox (scans empty again, as in D16c) |
| 16:11:26.1 | Only Freebox-2AE167 found (`BSS-ADDED`); wpa_supplicant connects to it although its priority is lower (200) |
| 16:11:27–29 | nmdaemon: `COMPLETED` on id 30 → down/up workaround → `NETID MISMATCH` |

- op 21 = `IEEE80211_IOC_MLME` (`sys/net80211/ieee80211_ioctl.h:642`); here an MLME associate.

#### Cause, part 1: an MLME associate only works for a BSS that is in the kernel scan cache
- `setmlme_assoc_sta()` (`sys/net80211/ieee80211_ioctl.c:1570-1596`) looks the BSSID/SSID up with `ieee80211_scan_iterate(vap, mlmelookup, ...)`. If it isn't in the cache it returns `ENOENT`, without trying to find it with a scan.
- Entering INIT empties the scan cache: `ieee80211_newstate_cb()` calls `ieee80211_scan_flush(vap)` when `nstate == IEEE80211_S_INIT` (`sys/net80211/ieee80211_proto.c:2665-2680`).
- An MLME deauth or disassoc of a station moves it to INIT: `ieee80211_new_state(vap, IEEE80211_S_INIT, reason)` (`ieee80211_ioctl.c:1414`). wpa_supplicant's `DISCONNECT` → driver_bsd → MLME deauth/disassoc → INIT → cache emptied.
- wpa_supplicant keeps its own BSS table (still filled from the pre-connect scan) and picks the BSS from there. It doesn't know that the kernel cache is empty.

#### Modification applied (2026-12-09 16:56): `DISCONNECT` removed from `wpaConnectCmd()`
- `src/nmworkerwpa.cpp`, `wpaConnectCmd()`: the `wpaCtrlCmd(COMMAND_DISCONNECT, ...)` call and its two error checks (no answer / answer not `OK`) are removed. A "D17 fix" comment explains why. Backup: `src/nmworkerwpa.cpp.claude-20261209165613`.
- Order now: `ENABLE_NETWORK` → priorities (current 200, target 500) → pre-connect scan (D16b, while associated) → `ATTACH` + `REASSOCIATE` → event wait (D16a) → `STATUS`.
- Reasoning: with `reassociate` set, wpa_supplicant associates with the highest-priority network found even while connected (`wpa_supplicant_connect()`, `wpa_supplicant/events.c:2043`). `wpas_start_assoc_cb()` (`wpa_supplicant.c:4139`) doesn't deauthenticate; it clears keys, sets `ASSOCIATING` and calls `wpa_drv_associate()`. net80211 then joins the new BSS from RUN through `ieee80211_sta_join()`, without INIT.
- The separate `WPA_DISCONNECT` command (`nmworkerwpa.cpp:2029`) is unchanged.
- Built in `build/` (Release); `build/nmdaemon` backed up as `build/nmdaemon.claude-20261209165613`. Installed and restarted by the user at 17:08.

#### Test 2 (17:08:38): without `DISCONNECT`
- Result `CONNECTING` after 50 s (`wpa_state=SCANNING`); wlan0 not connected at the end. wpa_supplicant went back to Freebox-2AE167 on its own at 17:10:39, 2 minutes after the start; ppp-rrr was never joined.
- Sequence:

| Time | Event |
|---|---|
| 17:08:39–41.7 | `ENABLE_NETWORK 14`, `SET_NETWORK 30 priority 200`, `SET_NETWORK 14 priority 500` |
| 17:08:41.7–43.4 | pre-connect scan |
| 17:08:43 | `REASSOCIATE`; syslog, in this order: `Removed BSSID 3a:07:16:e6:87:54 from ignore list (clear)` (from `REASSOCIATE`); **`CTRL-EVENT-DISCONNECTED bssid=3a:07:16:e6:87:50 reason=3 locally_generated=1`**; `Trying to associate with 3a:07:16:e6:87:54 (SSID='ppp-rrr')`; `CTRL-EVENT-DISCONNECTED bssid=3a:07:16:e6:87:54 reason=0`; BSSID ignored for 10 s; `Trying to associate` again → `ioctl[SIOCS80211, op=21 ...]: No such file or directory` → `Association request to the driver failed`; link down |
| 17:08:48.2 | `Authentication ... timed out`; ignore count 2, then 3 → **ignored for 60 s** |
| 17:08:48–17:09:27 | 8 scans, each `NETWORK-NOT-FOUND`; at 17:08:54 `BSS-REMOVED` for both ppp-rrr and Freebox (D16c pattern) |
| 17:09:28.4 | nmdaemon: no `CTRL-EVENT-CONNECTED` within ~45 s → `STATUS` → `CONNECTING` (D16a working as designed) |
| 17:10:39 | wpa_supplicant connects to Freebox-2AE167 on its own |

#### Cause, part 2: wpa_supplicant deauthenticates itself when switching to another network
- `wpas_select_network_from_last_scan()` (`wpa_supplicant/events.c:2685-2690`, base 2.11):
  ```c
  if (ssid != wpa_s->current_ssid &&
      wpa_s->wpa_state >= WPA_AUTHENTICATING) {
          wpa_s->own_disconnect_req = 1;
          wpa_supplicant_deauthenticate(wpa_s, WLAN_REASON_DEAUTH_LEAVING);
  }
  ```
  So whenever the selected network is a **different configured network** from the current one, wpa_supplicant deauthenticates first (`reason=3 locally_generated=1` above), then associates.
- The deauth goes through driver_bsd as an MLME deauth → net80211 INIT → scan cache emptied, the same effect as the removed `DISCONNECT`. The state change runs asynchronously (net80211's state-machine task), so wpa_supplicant's immediate first associate races with it:
  - **first attempt:** cut off by the delayed INIT and its leave notification (`ieee80211_notify_node_leave()` → `RTM_IEEE80211_DISASSOC`, `sys/net80211/ieee80211_freebsd.c:851-865` → driver_bsd `EVENT_DISASSOC` without data, `driver_bsd.c:833-836`), seen as `DISCONNECTED ... reason=0`;
  - **second attempt:** the cache is empty now → `ENOENT`.
- The source read is base wpa_supplicant 2.11 (`/usr/src/contrib/wpa`). The running one is the 2.12 port, whose source isn't on disk. The ports patch for `driver_bsd.c` doesn't touch this. The deauth code is long-standing and very likely the same in 2.12, but that isn't verified.

#### Consequences
- With wpa_supplicant + driver_bsd + net80211, switching to a **different** configured network while connected fails on the first association attempt, whether nmdaemon sends `DISCONNECT` or not. Not affected: reconnecting to the same network, and connecting while not associated (no deauth, so the cache isn't emptied by it).
- After the failure the BSSID is ignored for 10 s, then 60 s, and the scans after the disassociation found nothing for a long time (D16c). The result is either a fallback to another network (`NETID MISMATCH`) or no connection (`CONNECTING`).
- This is very likely also the root cause of **D11** ("first association attempt aborted by a stale DISASSOC"): the stale event is the leave notification of wpa_supplicant's own deauth, and the cache it empties makes the retry fail.

#### Assessment of the modification
- It doesn't fix the switch: wpa_supplicant's own deauth has the same effect as the removed `DISCONNECT`.
- It's kept because it's better when the requested network isn't found: wpa_supplicant then selects the current network again (no `ssid != current_ssid`, so no deauth) and stays connected, instead of being disconnected by nmdaemon.

#### Possible fixes (not implemented)
- **A. Recovery in nmdaemon (workaround):** when `Association request to the driver failed` is seen during the `REASSOCIATE` wait:
  1. run a real scan to refill the kernel cache (the vap is no longer in RUN; see D16b for scan requests in INIT, which are only queued and need a stricter wait);
  2. clear wpa_supplicant's ignore list (`BSSID_IGNORE clear`; older versions: `BLACKLIST clear`);
  3. send `REASSOCIATE` again.

  wpa_supplicant is then not associated, so it doesn't deauthenticate again, and the MLME associate finds the BSS. Open risk: the empty scans after a disassociation (D16c) could also hit this scan. Needs testing.
- **B. FreeBSD (net80211), for the bug report:**
  - don't empty the scan cache when a station goes to INIT through an MLME deauth/disassoc (`ieee80211_proto.c:2679`, commented there as "XXX?");
  - or let `setmlme_assoc_sta()` look for a BSS missing from the cache with a scan for the requested SSID/BSSID (as `setmlme_assoc_adhoc()` already does with a scan request), instead of returning `ENOENT`.
- **C. wpa_supplicant (driver_bsd):** after its own deauth, wait for the state change (or trigger a scan) before the MLME associate. This would be a port patch; not investigated.

#### Minor
- wpa_supplicant logs `CTRL_IFACE: Detach monitor that cannot receive messages: /var/run/nmd_wpaw.<pid>.<n>` after every `WPA_CONNECT` (17:09:32 above). nmdaemon closes its event socket (the `ATTACH` socket of the D16a wait loop) without sending `DETACH` first. wpa_supplicant notices the closed socket at its next event and detaches it itself. Harmless, but sending `DETACH` before closing would avoid it.

**Resolution (2026-12-09): Option A implemented, in `wpaConnectCmd()`'s `REASSOCIATE` wait loop (`src/nmworkerwpa.cpp`).**
- On the first `RESULT_DRIVER_REQUEST_FAILED` ("Association request to the driver failed") event seen in the wait, guarded by a `recoveryAttempted` flag so it fires at most once per `WPA_CONNECT`:
  1. `Tool::runActiveScanAndWait(ifname)` - best-effort rescan to refill the kernel's scan cache (same primitive D16b already uses).
  2. send `BSSID_IGNORE clear` (new constant `COMMAND_BSSID_IGNORE_CLEAR`, `src/nmworkerwpa.h`) - verified against the real hostap source (`wpa_supplicant/ctrl_iface.c`, `wpa_supplicant_ctrl_iface_bssid_ignore()`: case-sensitive `os_strncmp(cmd, "clear", 5)`) and live against the running 2.12 build (`wpa_cli help` lists `bssid_ignore clear`).
  3. resend `REASSOCIATE`.
- All three are sent over the wait loop's own already-open, already-`ATTACH`ed `reassocSock`, not via a fresh `wpaCtrlCmd()` call - `cliSockAddr` is a single path fixed for the `NmWorkerWpa` instance's lifetime (set once in the constructor, not regenerated per call), and `reassocSock` keeps it bound for the whole wait, so a second socket bound to the same path would collide. If recovery doesn't help (another driver-failed event arrives afterward), it falls through to the pre-existing "keep waiting" handling instead of retrying again, same as before this change.
- Backups: `src/nmworkerwpa.h.claude-20261209194609`, `src/nmworkerwpa.cpp.claude-20261209194609`. Built clean.
- Not yet live-tested against D17's actual repro (switching to a different, in-range network while connected) - still needed to confirm the recovery path actually fires and lets the first association attempt succeed instead of falling back to `NETID MISMATCH`/`CONNECTING`.
- Options B and C remain unimplemented (kernel and wpa_supplicant/driver_bsd patches respectively - see the analysis above and the code-level follow-up: even a self-contained `driver_bsd.c`-only patch is capped by D16c's own unresolved slow-scan behavior and risks blocking wpa_supplicant's single-threaded event loop, including nmdaemon's own control-interface traffic, if done naively).

#### Retests of option A (2026-12-09, iwx, `wlandebug +scan+state`)
Kernel traces: `pc-networkmanager/wifi-investigation/traces/05-iwx-switch-freebox-to-ppp-rrr-scan-state-trace.txt` (test 3) and `04-iwx-switch-ppp-rrr-to-freebox-scan-state-trace.txt` (test 4).

**Test 3 (20:28:37, Freebox-2AE167 → ppp-rrr): `SUCCESS` after 11.8 s, but by luck.**
- The kernel trace confirms the race described above: `station deauth via MLME` → `RUN -> INIT` requested → wpa_supplicant's first `station assoc via MLME` → **`RUN -> AUTH (INIT) transition discarded`** → `sta_newstate: RUN -> INIT` → `ieee80211_scan_flush`. Second associate → `ENOENT` → "Association request to the driver failed" → recovery.
- **The recovery scan did nothing:** in INIT the request is stored; `INIT -> SCAN` → `ieee80211_check_scan()` → `cache hot` (the pre-connect scan ended less than 60 s before) → `sta_pick_bss: nopick; return 1` → scan "done" at once, with the just-emptied cache.
- What led to the connection: `BSSID_IGNORE clear` + the resent `REASSOCIATE`. After the 5 s authentication timeout, wpa_supplicant deauthenticated again (`SCAN -> INIT`, cache emptied again), and its next scan request was a real scan: its flags include `NOJOIN`, so with an empty cache `scan_end` returns 0 and `ieee80211_swscan_start_scan_locked()` starts a scan. That scan received **exactly one frame** (ppp-rrr's beacon), enough to associate: `SCAN -> AUTH -> ASSOC -> RUN`.

**Follow-up change (kept): `IEEE80211_IOC_SCAN_FLUSH` for the recovery scan.**
- `Tool::runActiveScanAndWait(ifname, bool flush = false)` (`src/tool.h`, `src/tool.cpp`). With `flush`, `IEEE80211_IOC_SCAN_FLUSH` is added. It's meant to skip the cache-hot shortcut in `ieee80211_swscan_check_scan()` (`(flags & IEEE80211_SCAN_FLUSH) == 0`).
- Only the D17 recovery scan in `wpaConnectCmd()` passes `flush = true` (the cache is already empty there). `WIFI_SCAN` and the pre-connect scan are unchanged.
- Each scan now logs its duration: `runActiveScanAndWait: scan of wlan0 [(flush)] done after N ms`. A real scan of 20 channels takes about 1.5 s; a few ms means net80211 answered from its cache.
- `#include <chrono>` added to `tool.cpp`.
- Backups: `src/tool.h`, `src/tool.cpp`, `src/nmworkerwpa.cpp`, `build/nmdaemon` `.claude-20261209203358`. Built clean (only the existing warning at `nmworkerwpa.cpp:366`). Installed and restarted by the user at 20:42.
- **It has no effect** (point 2 below), but it's kept: harmless, and correct once the kernel bug is fixed.

**Test 4 (20:42:48, ppp-rrr → Freebox-2AE167): `CONNECTING` after 50 s.**
- Same race, same `ENOENT`, recovery started at 20:42:53.1.
- The recovery scan: `ieee80211_scanreq: ... iv_state 0 (INIT) flags 0x10013` (the flush flag arrives), but again `cache hot` → `scan_end returned 1` → `done after 0 ms`.
- Then 8 real scans by wpa_supplicant (`start_scan_locked` … `scan_done`, 20 channels, `desired mode auto`): **0 beacons and 0 probe responses in each**. Each ends in `NETWORK-NOT-FOUND`.
- nmdaemon answered `CONNECTING` (20:43:38). wpa_supplicant connected to Freebox-2AE167 on its own at 20:43:56, 68 s after the start. That's within pc-networkmanager's 2-minute "connecting" window, so the tray reports it.

**Point 2: net80211 bug, scan flags truncated for a request made in INIT.**
- `ieee80211_scanreq()` stores a request made in INIT: `vap->iv_scanreq_flags = sr->sr_flags` (`sys/net80211/ieee80211_ioctl.c:2648`). But `iv_scanreq_flags` is a **`uint16_t`** (`sys/net80211/ieee80211_var.h:456`), while `sr_flags` is an `int` (`ieee80211_ioctl.h:789`).
- `IEEE80211_IOC_SCAN_FLUSH` (0x10000) and `IEEE80211_IOC_SCAN_CHECK` (0x20000) are therefore silently dropped: 0x10013 → 0x0013, wpa_supplicant's 0x20052 → 0x0052.
- `sta_newstate()` `INIT -> SCAN` then always runs the stored request through `ieee80211_check_scan()` (`sys/net80211/ieee80211_sta.c:286-293`). With `NOPICK` and a "hot" cache (last scan less than `iv_scanvalid` = 60 s ago), the scan ends at once without scanning, even though entering INIT has just emptied the cache.
- So from user space, a scan requested in INIT within 60 s of the last scan never really scans, whatever flags are used. The other users of `iv_scanreq_flags` (adhoc, hostap, mesh, tdma) are affected the same way.
- **Kernel fix:** make `iv_scanreq_flags` an `int` (or `uint32_t`). Possible nmdaemon workaround: send the scan request a second time once the vap is in SCAN. In SCAN state `ieee80211_scanreq()` calls `ieee80211_start_scan()` directly (no `SCAN_CHECK` flag), a real scan, as wpa_supplicant's requests show in test 4. But see point 3: such a scan finds (almost) nothing.

**Point 3: after a disassociation, the firmware's scans return (almost) nothing (D16c, now shown at kernel level).**
- Each scan after the disassociation goes to channel 1 (`scan_curchan_task: chan 44v -> 1g`), waits, and then iwx reports the scan complete (`IWX_SCAN_COMPLETE_UMAC` → `iwx_endscan()` → `ieee80211_scan_done()`). It ends with all 20 channels marked done (`ss_next=20, ss_last=20`) and no frames received.

| Run | Scan while associated (pre-connect) | Scans after the disassociation |
|---|---|---|
| Test 3 (to ppp-rrr) | 14 beacons/probe responses | 1 scan, **1** frame (enough by luck) |
| Test 4 (to Freebox) | 15 beacons/probe responses | 8 scans, **0** frames each |

- Same pattern as earlier with iwlwifi: after `wpa_cli disable_network 30` scans found nothing while disconnected, and LinuxKPI traces showed firmware scans completing with no frames. iwx and iwlwifi load the same firmware, `iwlwifi-QuZ-a0-jf-b0-77` / `77.f39cc7f9.0`, so a firmware or shared-driver-logic issue is likely. Not resolved. The iwx scan status messages (`notif->status`) only print with `dev.iwx.0.debug=0xffffffff` (`IWX_DEBUG_ANY`), which wasn't used because of the volume.

#### Conclusion
- Option A works only when a scan after the disassociation happens to receive the target's frames (test 3). Switching to a different network can't be made reliable from nmdaemon while points 2 and 3 and the cache flush on INIT remain.
- Needed FreeBSD fixes, all in the bug-report draft (`pc-networkmanager/wifi-investigation/freebsd-wireless-report-draft.txt`, points 5-7):
  - the cache flush on INIT / `ENOENT` in `setmlme_assoc_sta()`;
  - the `uint16_t iv_scanreq_flags` truncation;
  - the empty firmware scans after a disassociation.
- The tray's "connecting" state (pc-networkmanager, D16a client side) covers the user-visible part: it reports the connection when wpa_supplicant gets there later (test 4: 68 s).

#### Firmware update test (2026-12-09, 22:14-22:28, iwlwifi)
Newer builds of the card's firmware exist upstream (Intel's iwlwifi linux-firmware tree), newer than FreeBSD's `wifi-firmware-iwlwifi-kmod-22000-20260410`. Downloaded to `pc-networkmanager/wifi-investigation/firmware/`:

| Build | Version (`FW_VERSION` TLV) | Build string | SHA256 |
|---|---|---|---|
| 20260410 (package, was installed) | `77.f39cc7f9.0` | `release/core74::f39cc7f9` | `406aac6f…59fc1` |
| tag `iwlwifi-fw-2026-07-02` ("update cc/Qu/QuZ firmwares for core24.60-33 release") | `77.aa2dd297.0` | `release/core74::aa2dd297` | `8213aed1…075b8` |
| tag `iwlwifi-fw-2026-08-20` ("update cc/Qu/QuZ firmwares for core24.70-49 release") | `77.8dbafb52.0` | `release/core74::8dbafb52` | `d30d8265…aaad2` |

- Both drivers only accept API 77 for this card (iwlwifi `IWL_22000_UCODE_API_MIN` = `MAX` = 77; iwx `IWX_QUZ_A_JF_B_FW` = `iwlwifi-QuZ-a0-jf-b0-77.ucode`), and both load the same file, `/boot/firmware/iwlwifi-QuZ-a0-jf-b0-77.ucode`.
- The user installed the 2026-08-20 build and rebooted. The original is saved as `/boot/firmware/iwlwifi-QuZ-a0-jf-b0-77.ucode.20260410-f39cc7f9`. `dmesg`: `iwlwifi0: loaded firmware version 77.8dbafb52.0`. Regdomain now ETSI / FR (`create_args_wlan0="country FR"`).

**Test A, scans while associated (ppp-rrr):** 3 `wpa_cli scan` rounds, 68 s apart, each with **0 management frames** (`wlanstats`; 4 scans and 7 management frames since boot). Trace (`traces/06-iwlwifi-fw-8dbafb52-scan-associated.txt`): `General: flags=0xc2` → `Scan completed: ... status=completed, EBS=successful` (about 2 s) → `linuxkpi_ieee80211_scan_completed ... aborted 0`, and **0** beacons/probe responses delivered. Same as with the old firmware.

**Test B, `WPA_CONNECT` ppp-rrr → Freebox-2AE167 (iwlwifi, `wlandebug +scan+state`, LinuxKPI debug 0xc0):** `CONNECTING` after 51.8 s. Trace: `traces/07-iwlwifi-fw-8dbafb52-switch-ppp-rrr-to-freebox-ch108.txt`.
- Frames per scan: pre-connect scan (associated, 2855 ms) **0**; the following 7 scans 0, 0, **26** (all 2462 MHz = ppp-rrr's channel), 0, 0, 0, **1** (5540 MHz = Freebox).
- Since the pre-connect scan found nothing, wpa_supplicant first re-associated with **ppp-rrr**, the current network, and that attempt was cut off (`reason=0`, ignore list).
- It then tried Freebox-2AE167 on **5220 MHz (channel 44)**, a stale BSS entry: the box has moved. `Authentication ... timed out`.
- After the single beacon from 5540 MHz it tried **channel 108**. **`Authentication ... timed out`** again, and the BSSID was ignored for 120 s.
- After the test the priorities were restored in wpa_supplicant's memory (ppp-rrr 500, Freebox-2AE167 0); wlan0 reconnected to ppp-rrr at once.

**Results:**
- The newest firmware **doesn't change the empty scans** (point 3 above, and the iwlwifi case in the FreeBSD report). The cause isn't fixed in the firmware builds available, or it isn't in the firmware.
- **The Freebox now uses channel 108 (5540 MHz, VHT160)**, a DFS channel allowed in ETSI, not in FCC. With the old default `country US` the network wasn't visible at all, so `country FR` is required here.
- **Authentication on channel 108 failed with iwlwifi** (twice, 10 s timeouts). A suspected cause, not proven: the LinuxKPI regulatory hook `linuxkpi_regulatory_set_wiphy_regd_sync()` is a stub, so the DFS / no-IR flags the firmware reports may never reach the channels, and the firmware may refuse to transmit there. Not tested yet with iwx.
- The iwx test with the new firmware followed (below).

**iwx with firmware 77.8dbafb52.0 (22:31-22:37)**
- Driver switch without a reboot: `kldunload if_iwlwifi` returned without error but didn't unload. iwlwifi0 detached and re-attached at once (`iwlwifi0: detached` → `pci0: <network> at device 20.3 (no driver attached)` → iwlwifi0 again, same kld id). Forcing the driver worked: `doas devctl set driver -f pci0:0:20:3 iwx` → `iwx0: hw rev 0x350, fw 77.8dbafb52.0`. Back to iwlwifi: `doas devctl set driver -f pci0:0:20:3 iwlwifi`, or reboot (`rc.conf`: `wlans_iwlwifi0`).
- wlan0 associated to Freebox-2AE167 on **channel 44** (5220 MHz, VHT80); the box was on channel 108 an hour earlier with iwlwifi, so it changes channels.
- **Test A, scans while associated:** 3 `wpa_cli scan` rounds, **56, 57, 56 management frames**, the same as with the old firmware. Only Freebox-2AE167 was listed: after the 5 GHz association, wpa_supplicant's scans are locked to that band (D15).
- **Test B, two `WPA_CONNECT` switches** (`wlandebug +scan+state`; traces `pc-networkmanager/wifi-investigation/traces/08-iwx-fw-8dbafb52-switch-freebox-to-ppp-rrr.txt`, `09-iwx-fw-8dbafb52-switch-ppp-rrr-to-freebox.txt`):

| Switch | Result | Pre-connect scan (associated) | Scans after the disassociation |
|---|---|---|---|
| Freebox-2AE167 → ppp-rrr (22:36:03) | `SUCCESS`, 14.4 s | 3033 ms, 20 frames | 1 scan: **1** frame (ppp-rrr) |
| ppp-rrr → Freebox-2AE167 (22:36:28) | `SUCCESS`, 19.7 s | 3047 ms, 21 frames | **1** (ppp-rrr), then **1** (Freebox-2AE167) |

  - Both runs: `RUN -> AUTH (INIT) transition discarded` → `ENOENT` → "Association request to the driver failed" → recovery → recovery scan `(flush) done after 0 ms` (point 2: `cache hot` → `scan_end returned 1`) → authentication timeout after 5 s → wpa_supplicant's next scan.
  - Second run: the single scan after the disassociation saw only ppp-rrr, so wpa_supplicant connected there (22:36:42, id 14). nmdaemon saw `COMPLETED` on the wrong id and did the down/up workaround; after it, a scan caught one Freebox-2AE167 frame and wpa_supplicant connected there. Result `SUCCESS`, through the fallback path.
  - After the tests the priorities were restored in wpa_supplicant's memory (ppp-rrr 500, Freebox-2AE167 0).

**Results, both drivers:**
- Firmware `77.8dbafb52.0` (Intel's newest build for this card, tag `iwlwifi-fw-2026-08-20`) changes **neither** problem:
  - iwlwifi still gets 0 frames per scan while associated;
  - iwx still gets 0-1 frames per scan after a disassociation (old firmware: 0 or 1; new: 1, 1, 1 — no real difference; small sample).
- The `77.aa2dd297.0` build (tag `iwlwifi-fw-2026-07-02`) wasn't tested.
- The new firmware stays installed (no regression seen); the original is saved as `/boot/firmware/iwlwifi-QuZ-a0-jf-b0-77.ucode.20260410-f39cc7f9`. A reinstall or upgrade of `wifi-firmware-iwlwifi-kmod-22000` would bring the old file back, and `pkg check -s` reports the mismatch.
- With iwx, switching works only when a scan after the disassociation happens to catch a frame of the target (3 of 4 iwx runs today, sometimes via the fallback and down/up path); otherwise the result is `CONNECTING` and wpa_supplicant connects later (test 4: 68 s).
- Channel 108 wasn't tested with iwx: the box was on channel 44 during these tests.
