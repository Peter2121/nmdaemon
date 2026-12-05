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

### D9. `WIFI_SCAN` disconnects an associated interface
Found on 2026-12-05 while testing the pc-networkmanager client (its periodic refresh used to send `WIFI_SCAN` every 60–180 s).

- **Observed:** wlan0 (iwlwifi) was associated to `ppp-rrr` / `3a:07:16:e6:87:54`, `wpa_state=COMPLETED`, and stable for 60 s with no scans. After one `WIFI_SCAN` (took 5.2 s):
  - `ifconfig wlan0` showed `status: no carrier`, `wpa_cli status` showed `wpa_state=SCANNING`.
  - `WIFI_STATUS` sent right after the scan returned `{"BSSID":"","SSID":""}`.
  - The station then re-associated to a *different* access point of the same network (`3a:07:16:35:3c:f0`).
- With the old client this happened on every periodic refresh. It produced the "bouncing" status seen in NetworkTray: an empty `WIFI_STATUS`, `IF_LIST` `STATUS` alternating between `ASSOCIATED` and `NO_CARRIER`, and the BSSID changing between refreshes.
- **Cause:** `execCmdScan()` (`src/nmworkerieee80211.cpp`) requests a foreground scan: `sr_flags = IEEE80211_IOC_SCAN_ACTIVE | IEEE80211_IOC_SCAN_NOPICK | IEEE80211_IOC_SCAN_ONCE`, with `IEEE80211_IOC_SCAN_BGSCAN` commented out. On a station in RUN state, net80211 leaves RUN for a foreground scan, and wpa_supplicant then reselects a network.
- **Possible fix:** when the interface is associated, either:
  - use `IEEE80211_IOC_SCAN_BGSCAN`, if the driver supports background scanning (`IEEE80211_C_BGSCAN`; `ifconfig -v wlan0` shows `-bgscan` here); or
  - return the cached results (`execCmdScanResults()`) instead of starting a foreground scan, or start it only when the client asks for it explicitly (for example a `"FORCE": true` field).

  Another option is to let wpa_supplicant do the scan (`WPA_SCAN`), since it already knows how to scan while associated.
- **Client-side workaround (pc-networkmanager phase 2, problem N3):** the periodic refresh now uses `WIFI_SCAN_RESULTS`. `WIFI_SCAN` is sent only on an explicit user action ("Scan Wifi", wificonfig "Rescan").
