Notifications column legend: **None** = this command never publishes to subscribers and has no kernel-sourced counterpart either; **Command** = publishes its own event on success (see `doc/commands.md`'s "Subscriptions" section for the exact `DATA` shape); **Command + Kernel** = publishes its own event *and* an independent, kernel-sourced one fires for the same underlying change (both delivered - this is deliberate overlap, not a bug, see `doc/commands.md`); **Kernel only** = no command in this row publishes anything itself, but the named kernel-sourced event(s) can still arrive for this scope, caused by this command (or something external); **N/A** = not a subscribable event in the usual sense (read-only query, async-result channel, the SUBSCRIBE/UNSUBSCRIBE mechanism itself, or the command is not implemented).

Tests column: whether `src/tools/nmtest` (the standalone black-box test client, `src/tools/nmtest/nmtest.cpp`) currently exercises this command at all - YES/NO. A YES does not necessarily mean every sub-variant or data shape is covered, just that the command itself is run and checked by at least one test.

| SCOPE       | CMD                   | SYSTEM                    | IPv4             | IPv6             | Tests | Notifications |
| ------------| ----------------------| --------------------------| -----------------|------------------|-------|----------------|
| ALL         | SUBSCRIBE             | Works                     | *Not Applicable* | *Not Applicable* | YES    | N/A (registers a subscription) |
| ALL         | UNSUBSCRIBE           | Works                     | *Not Applicable* | *Not Applicable* | YES    | N/A (removes a subscription) |
| SYSTEM      | IF_ADD                | TUN,TAP,BRIDGE,EPAIR,LAGG | *Not Applicable* | *Not Applicable* | YES    | Command + Kernel (`IF_ARRIVED`) |
| SYSTEM      | IF_REMOVE             | TUN,TAP,BRIDGE,EPAIR,LAGG | *Not Applicable* | *Not Applicable* | YES    | Command + Kernel (`IF_DEPARTED`) |
| SYSTEM      | IF_ENABLE             | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command + Kernel (`IF_INFO_CHANGED`) |
| SYSTEM      | IF_DISABLE            | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command + Kernel (`IF_INFO_CHANGED`) |
| SYSTEM      | IF_LIST               | Works                     | Works            | Works            | YES    | None |
| SYSTEM      | RCCONF_READ           | Works                     | Works            | Data Ignored     | NO     | None |
| SYSTEM      | RCCONF_WRITE          | Works                     | Works            | Data Ignored     | NO     | Command (re-fetched via the same call `RCCONF_READ` uses, right after writing) |
| SYSTEM      | JAIL_LIST             | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| SYSTEM      | RESOLVCONF_READ       | Works                     | Works            | Works            | NO     | None |
| SYSTEM      | RESOLVCONF_WRITE      | Works                     | Works            | Works            | NO     | Command (re-fetched via the same call `RESOLVCONF_READ` uses, right after writing) |
| INTERFACE   | IF_GET                | Works                     | Works            | Works            | YES    | None |
| INTERFACE   | IF_EDIT               | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command + Kernel (`IF_INFO_CHANGED`; the `NAME` field also causes `IF_ARRIVED`+`IF_DEPARTED`, same as `IF_RENAME`) |
| INTERFACE   | IF_RENAME             | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command + Kernel (`IF_ARRIVED`+`IF_DEPARTED`) |
| INTERFACE   | IP\_ADDR_SET          | Works                     | Works            | Not Implemented  | YES    | Command + Kernel (`IF_ADDR_ADDED`/`IF_ADDR_REMOVED`) |
| INTERFACE   | IP4\_ADDR_GET         | Works                     | Works            | *Not Applicable* | YES    | None |
| INTERFACE   | IP6\_ADDR_GET         | Implemented               | *Not Applicable* | Untested         | NO     | None |
| INTERFACE   | IP4\_DHCP_ENABLE      | Works                     | Works            | *Not Applicable* | NO     | Command (+ an eventual, indirect kernel `IF_ADDR_ADDED` once `dhclient` actually assigns a lease - not immediate, not guaranteed within any fixed window) |
| INTERFACE   | IP6\_DHCP_ENABLE      | Not Implemented           | *Not Applicable* | Not Implemented  | NO     | N/A (not implemented) |
| INTERFACE   | IP4\_DHCP_DISABLE     | Works                     | Works            | *Not Applicable* | NO     | Command |
| INTERFACE   | IP6\_DHCP_DISABLE     | Not Implemented           | *Not Applicable* | Not Implemented  | NO     | N/A (not implemented) |
| INTERFACE   | IP4\_GET\_DHCP_STATUS | Works                     | Works            | *Not Applicable* | YES    | None |
| INTERFACE   | IP6\_GET\_DHCP_STATUS | Not Implemented           | *Not Applicable* | Not Implemented  | NO     | N/A (not implemented) |
| INTERFACE   | IP\_ADDR_ADD          | Works                     | Works            | Not Implemented  | YES    | Command + Kernel (`IF_ADDR_ADDED`) |
| INTERFACE   | IP\_ADDR_REMOVE       | Works                     | Works            | Not Implemented  | YES    | Command + Kernel (`IF_ADDR_REMOVED`) |
| INTERFACE   | MTU_GET               | Works                     | Works            | Works            | YES    | None |
| INTERFACE   | MTU_SET               | Works                     | Works            | Works            | YES    | Command + Kernel (`IF_INFO_CHANGED`) |
| INTERFACE   | MAC\_ADDR_GET         | Works                     | *Not Applicable* | *Not Applicable* | YES    | None |
| INTERFACE   | MAC\_ADDR_SET         | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command (no *direct* kernel message - an occasional, timing-dependent link-state bounce can still cause a kernel `IF_INFO_CHANGED`, but it's not guaranteed, so not relied on) |
| ROUTE       | RT_GET                | Works                     | Works            | Works            | YES    | None |
| ROUTE       | RT\_DEF_GET           | Works                     | Works            | *Not Applicable* | YES    | None |
| ROUTE       | RT\_DEF6_GET          | Works                     | *Not Applicable* | Untested         | NO     | None |
| ROUTE       | RT_SET                | Works                     | Works            | Untested         | YES    | Command + Kernel (`RT_ADDED`, or `RT_CHANGED` if the route already existed - `setStaticRoute()`'s own `EEXIST`→`RTM_CHANGE` fallback) |
| ROUTE       | RT\_DEF_SET           | Works                     | Works            | Untested         | YES    | Command + Kernel (`RT_ADDED`, or `RT_CHANGED` on the same `EEXIST` fallback as `RT_SET`) |
| ROUTE       | RT_DEL                | Works                     | Works            | Untested         | YES    | Command + Kernel (`RT_REMOVED`) |
| ROUTE       | RT\_DEF_DEL           | Works                     | Works            | *Not Applicable* | YES    | Command + Kernel (`RT_REMOVED`) |
| ROUTE       | RT_LIST               | Works                     | Works            | *Not Applicable* | YES    | None |
| ROUTE       | RT_LIST6              | Works                     | *Not Applicable* | Works            | NO     | None |
| WPA         | WPA\_LIST_IF          | Works                     | *Not Applicable* | *Not Applicable* | YES    | None |
| WPA         | WPA_LIST              | Works                     | *Not Applicable* | *Not Applicable* | YES    | None |
| WPA         | WPA_LIST_ASYNC        | Works                     | *Not Applicable* | *Not Applicable* | NO     | N/A (delivers its own async result, not a subscription event) |
| WPA         | WPA_LIST_RESULTS      | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA_SCAN              | Works                     | *Not Applicable* | *Not Applicable* | NO     | None (a scan completing fires WIFI scope's own kernel-sourced `WIFI_SCAN_DONE`, independent of this command/scope) |
| WPA         | WPA\_SCAN_ASYNC       | Works                     | *Not Applicable* | *Not Applicable* | NO     | N/A (delivers its own async result, not a subscription event) |
| WPA         | WPA\_SCAN_RESULTS     | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA_STATUS            | Works                     | *Not Applicable* | *Not Applicable* | YES    | None |
| WPA         | WPA_SETPSK            | Works                     | *Not Applicable* | *Not Applicable* | NO     | Command (re-fetched `DETAILS:false` network entry - never includes the `psk` field itself, so nothing secret is published) |
| WPA         | WPA_SETPARAM          | Works                     | *Not Applicable* | *Not Applicable* | NO     | Command |
| WPA         | WPA\_CONNECT          | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA\_CONNECT_ASYNC    | Works                     | *Not Applicable* | *Not Applicable* | NO     | N/A (delivers its own async result, not a subscription event) |
| WPA         | WPA_DISCONNECT        | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA_REASSOC           | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA_SELECT            | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA\_SET_BSSID        | Works                     | *Not Applicable* | *Not Applicable* | NO     | Command |
| WPA         | WPA_ADD               | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command |
| WPA         | WPA_REMOVE            | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command (echo of the removed network's identity - nothing left to re-fetch) |
| WPA         | WPA_ENABLE            | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command |
| WPA         | WPA_DISABLE           | Works                     | *Not Applicable* | *Not Applicable* | YES    | Command |
| WPA         | WPA_RESET             | Works                     | *Not Applicable* | *Not Applicable* | NO     | None |
| WPA         | WPA_SAVE              | Works                     | *Not Applicable* | *Not Applicable* | NO     | Command (echo of `{"INTERFACE NAME"}` only - saves the whole runtime config, not one network) |
| WIFI        | WIFI_SCAN             | Works                     | *Not Applicable* | *Not Applicable* | NO     | Kernel only (own scan completing fires kernel-sourced `WIFI_SCAN_DONE`; any station join/leave/assoc/etc. elsewhere on the radio fires the other `WIFI_*` kernel events too, regardless of this command) |
| WIFI        | WIFI\_SCAN\_RESULTS   | Works                     | *Not Applicable* | *Not Applicable* | NO     | Kernel only (see WIFI_SCAN) |
| WIFI        | WIFI\_STATUS          | Works                     | *Not Applicable* | *Not Applicable* | YES    | Kernel only (see WIFI_SCAN) |
