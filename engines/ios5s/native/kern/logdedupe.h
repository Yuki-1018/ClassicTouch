#pragma once
// Rate-limit repetitive diagnostic logs: guest daemons polling a missing service
// (backboardd IOAcceleratorES, 307k lines / 44MB in one device boot) made the log
// file itself a bottleneck. Log the first few of each key, then every 20000th.
#include <map>
#include <mutex>
#include <string>
namespace kern {
inline bool log_dedupe(const std::string& key) {
    static std::mutex mu;
    static std::map<std::string, unsigned> counts;
    std::lock_guard<std::mutex> lk(mu);
    unsigned n = ++counts[key];
    return n <= 3 || n % 20000 == 0;
}
}  // namespace kern
