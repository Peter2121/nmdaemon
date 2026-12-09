#ifndef ACTIVESCANRESULT_H
#define ACTIVESCANRESULT_H

enum class ActiveScanResult
{
    COMPLETED,       // the scan-done RTM_IEEE80211/RTM_IEEE80211_SCAN event for this interface was seen
    PROTOCOL_ERROR,  // unexpected PF_ROUTE message (RTM version mismatch) - should not happen
    FAILED           // ioctl refused, PF_ROUTE read failed/timed out, or the scan-done event never arrived within the iteration cap
};

#endif // ACTIVESCANRESULT_H
