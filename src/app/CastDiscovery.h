#pragma once
// Casting (app/Casting), finding devices on the LAN. Read-only: nothing here changes a device.
//
//   - SSDP: an M-SEARCH for MediaRenderer:1 and Sonos' ZonePlayer:1 from every IPv4 interface (multicast out of that
//     interface, answers come back unicast), then each answering device's description (HTTP GET) for its name, model
//     and control URLs;
//   - mDNS: one `_googlecast._tcp.local` PTR question per interface, sent from an ephemeral port, so responders answer
//     by unicast (RFC 6762 §6.7): no need to share port 5353 with other responders on the PC.
//
// Blocking (a worker calls it); standalone (no app headers).
#include "app/CastProtocol.h"

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace st::app::cast {

struct ScanOptions {
    int durationMs = 3000;                 // how long to listen for answers
    bool ssdp = true;
    bool mdns = true;
    std::vector<std::string> interfaces;   // IPv4 addresses to send from (empty = every adapter that is up)
};

// Every device found, each once (by id). `onDevice` (on the calling thread) gets each as soon as it is known.
std::vector<Device> discover(const ScanOptions& options, const std::function<void(const Device&)>& onDevice = {},
                             const std::atomic<bool>* cancel = nullptr);

// A UPnP renderer from its description URL; nullopt with `error` set when it isn't one / doesn't answer.
std::optional<Device> describe(const std::string& location, std::string* error = nullptr);

} // namespace st::app::cast
