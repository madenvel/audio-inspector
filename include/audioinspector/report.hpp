#pragma once
#include <audioinspector/inspector.hpp>
#include <nlohmann/json_fwd.hpp>

namespace audioinspector {
struct Filter {
    std::optional<Id> stream;
    std::string application, device;
    std::optional<Severity> severity;
};
nlohmann::json report(const Snapshot &, std::string_view view, const Filter & = {},
                      bool anonymize = false);
nlohmann::json event_record(const Event &, bool anonymize = false);
nlohmann::json probe_record(const Probe &);
std::string render_text(const nlohmann::json &, bool colour = false);
} // namespace audioinspector
