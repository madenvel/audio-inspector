#pragma once
#include <audioinspector/model.hpp>
#include <chrono>
#include <memory>

namespace audioinspector {
// Each copy owns all strings, ports and parameter values from one committed graph revision.
class Inspector {
  public:
    explicit Inspector(bool monitor = false);
    ~Inspector();
    Inspector(const Inspector &) = delete;
    Inspector &operator=(const Inspector &) = delete;
    Snapshot snapshot() const;
    bool wait_ready(std::chrono::milliseconds timeout) const;
    struct Batch {
        std::vector<Event> events;
        bool overrun{};
    };
    Batch events_after(std::uint64_t sequence, std::chrono::milliseconds timeout) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
struct Probe {
    std::string endpoint, error;
    std::vector<unsigned> tested_rates;
    std::vector<std::string> formats;
    std::optional<unsigned> min_channels, max_channels;
};
Probe probe(unsigned card, unsigned device);
} // namespace audioinspector
