#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace wireview {
// The STM32 virtual COM VID/PID is shared by unrelated products. Probe a port
// that opened but did not identify as a WireView less and less often.
// Used only by the monitoring worker, so no locking is needed.
class ProbeBackoff {
public:
    bool ready(const std::string& id, std::uint64_t now) const {
        const auto entry = rejected_.find(id);
        return entry == rejected_.end() || now >= entry->second.next_probe;
    }
    void rejected(const std::string& id, std::uint64_t now) {
        // A device that has already identified as a WireView is never delayed.
        if (known_.count(id)) return;
        auto& entry = rejected_[id];
        // The worker already waits about three seconds after the first failure.
        const std::uint64_t delay = entry.failures == 0 ? 0 : entry.failures == 1 ? 30000 : 300000;
        if (entry.failures < 2) ++entry.failures;
        entry.next_probe = now + delay;
    }
    void identified(const std::string& id) {
        known_.insert(id);
        rejected_.erase(id);
    }
    // Forget unplugged devices, so reconnecting one allows an immediate probe.
    void retain(const std::vector<std::string>& present) {
        for (auto entry = rejected_.begin(); entry != rejected_.end();) {
            if (std::find(present.begin(), present.end(), entry->first) == present.end())
                entry = rejected_.erase(entry);
            else ++entry;
        }
    }
    void clear() { rejected_.clear(); }
private:
    struct Entry { unsigned failures = 0; std::uint64_t next_probe = 0; };
    std::map<std::string, Entry> rejected_;
    std::set<std::string> known_;
};

// The protocol has no CRC, so a corrupt frame could show a false fault. Real
// faults persist: publish a bit only when two consecutive frames contain it.
class FaultFilter {
public:
    std::uint16_t confirm(std::uint16_t raw) {
        const auto confirmed = std::uint16_t(raw & previous_);
        previous_ = raw;
        return confirmed;
    }
    void reset() { previous_ = 0; }
private:
    std::uint16_t previous_ = 0;
};

// Retry one failed read. The protocol has no framing, so the line must first
// become quiet: a late tail must not be joined to the next response.
template<class Read, class Drain, class Cancelled>
bool read_with_retry(Read read, Drain drain, Cancelled cancelled) {
    if (read()) return true;
    return !cancelled() && drain() && !cancelled() && read();
}
}
