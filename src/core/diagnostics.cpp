#include "graph_internal.hpp"
#include <algorithm>
#include <set>
#include <tuple>
namespace audioinspector {
namespace {
struct Precision {
    unsigned bits{};
    bool floating{};
};
Precision precision(std::string_view encoding) {
    // ALSA S24_LE and SPA S24_32LE both carry 24 integer bits.
    if (encoding.starts_with("FLOAT64") || encoding.starts_with("F64"))
        return {53, true};
    if (encoding.starts_with("FLOAT") || encoding.starts_with("F32"))
        return {24, true};
    if (!encoding.starts_with("S") && !encoding.starts_with("U"))
        return {};
    encoding.remove_prefix(1);
    return {number<unsigned>(encoding.substr(0, encoding.find_first_not_of("0123456789"))).value_or(0),
            false};
}
bool requires_quantisation(std::string_view from, std::string_view to) {
    auto a = precision(from), b = precision(to);
    return a.bits && b.bits && (a.bits > b.bits || (a.floating && !b.floating));
}
} // namespace
std::vector<Finding> diagnose(const Snapshot &s, const std::vector<Path> &routes) {
    std::vector<Finding> out;
    std::map<std::tuple<std::string, Id, Id, std::string>, size_t> seen;
    auto add = [&](Finding f) {
        auto [it, fresh] = seen.emplace(std::make_tuple(f.rule, f.stream.value_or(0), f.node.value_or(0),
                                                        f.evidence.empty() ? "" : f.evidence.front()),
                                        out.size());
        if (fresh)
            out.push_back(std::move(f));
        else if (!f.affected_paths.empty())
            out[it->second].affected_paths.push_back(std::move(f.affected_paths.front()));
    };
    if (!s.graph.available)
        add({"service.pipewire",
             Severity::warning,
             Confidence::observed,
             {},
             {},
             "PipeWire graph unavailable",
             "The native connection did not produce a synchronized graph.",
             {s.graph.error},
             "Check the current user's runtime directory and PipeWire session."});
    if (auto it = s.graph.clock.find("clock.force-rate");
        it != s.graph.clock.end() && number<unsigned>(it->second).value_or(0) > 0)
        add({"clock.forced-rate",
             Severity::info,
             Confidence::observed,
             {},
             {},
             "Graph rate is forced",
             "A forced rate restricts rate switching. Its effect depends on the active route.",
             {"settings clock.force-rate=" + it->second},
             "Review the session clock setting if rate switching is desired."});
    if (auto it = s.graph.clock.find("clock.allowed-rates"); it != s.graph.clock.end()) {
        const auto start = it->second.find_first_not_of(" [");
        const auto end = it->second.find_last_not_of(" ]");
        if (start != std::string::npos &&
            number<unsigned>(std::string_view(it->second).substr(start, end - start + 1)))
            add({"clock.single-allowed-rate",
                 Severity::info,
                 Confidence::observed,
                 {},
                 {},
                 "Clock has one allowed rate",
                 "The live settings list restricts automatic rate switching. A matching stream can "
                 "still play at its negotiated rate.",
                 {"settings clock.allowed-rates=" + it->second},
                 "Review the allowed rates if the hardware and material use multiple rates."});
    }
    std::map<Id, std::set<Id>> sources;
    // Only simultaneous stream outputs on the same input port establish convergence.
    for (const auto &[id, o] : s.graph.objects)
        if (usable_link(s, o)) {
            auto src = s.graph.objects.find(o.edge->output_node);
            if (src != s.graph.objects.end() && src->second.playback() && src->second.state == "running")
                sources[o.edge->input_port].insert(src->first);
        }
    for (const auto &p : routes) {
        if (!p.active || p.hops.empty())
            continue;
        auto issue = [&](std::string rule, Id node, Confidence c, std::string title, std::string why,
                         std::string evidence, std::string action) {
            add({std::move(rule),
                 Severity::warning,
                 c,
                 p.stream,
                 node,
                 std::move(title),
                 std::move(why),
                 {std::move(evidence)},
                 std::move(action),
                 {p.nodes}});
        };
        for (const auto &hop : p.hops)
            for (auto id : hop.links) {
                const auto &link = s.graph.objects.at(id);
                if (!usable_link(s, link))
                    continue;
                const auto &edge = *link.edge;
                if (sources[edge.input_port].size() > 1 && sources[edge.input_port].contains(p.stream))
                    issue("signal.shared-input", hop.to, Confidence::inferred,
                          "Streams converge on a shared input",
                          "Concurrent links deliver multiple running streams to one input port. Summing "
                          "depends on its mixer and signal contents.",
                          "PipeWire input port " + std::to_string(edge.input_port) + " has " +
                              std::to_string(sources[edge.input_port].size()) + " active stream sources",
                          "Inspect the other stream routed to this port.");
                const auto from = s.graph.objects.at(edge.output_port).prop("audio.channel");
                const auto to = s.graph.objects.at(edge.input_port).prop("audio.channel");
                if (!from.empty() && !to.empty() && from != to)
                    issue("signal.channel-route", hop.to, Confidence::observed,
                          "Port channel labels differ",
                          "This link connects differently labelled channel positions.",
                          "link " + std::to_string(id) + " " + from + " -> " + to,
                          "Check whether this channel assignment is intentional.");
            }
        auto compare_rate = [&](Id node, unsigned a, unsigned b, std::string left, std::string right) {
            if (a != b)
                issue(
                    "signal.rate-change", node, Confidence::inferred,
                    "Sample rates differ along the route",
                    "The observed rate difference implies conversion for continuous playback. The "
                    "converter location is unknown.",
                    left + "=" + std::to_string(a) + " Hz, " + right + "=" + std::to_string(b) + " Hz",
                    "Inspect the stream's negotiated rate, the graph clock and endpoint configuration.");
        };
        auto compare_precision = [&](Id node, const Format &a, const Format &b, std::string left,
                                     std::string right) {
            if (requires_quantisation(a.encoding, b.encoding))
                issue("signal.quantisation", node, Confidence::inferred,
                      "Output format can require quantisation",
                      "Precision loss depends on the actual sample values. The source's effective bit "
                      "depth is unknown.",
                      left + " " + a.encoding + " -> " + right + " " + b.encoding,
                      "Compare source precision with the negotiated formats and hardware parameters.");
        };
        const Object *previous = nullptr, *previous_format = nullptr;
        for (auto id : p.nodes) {
            const auto &node = s.graph.objects.at(id);
            if (!node.format.encoding.empty()) {
                if (previous_format)
                    compare_precision(id, previous_format->format, node.format,
                                      "node " + std::to_string(previous_format->id),
                                      "node " + std::to_string(id));
                previous_format = &node;
            }
            if (node.format.rate) {
                if (previous)
                    compare_rate(id, *previous->format.rate, *node.format.rate,
                                 "node " + std::to_string(previous->id), "node " + std::to_string(id));
                previous = &node;
            }
            if (node.prop("device.api") == "bluez5") {
                auto codec = node.prop("api.bluez5.codec");
                constexpr std::string_view lossy[] = {"sbc",     "sbc_xq", "aac", "aptx",
                                                      "aptx_hd", "ldac",   "lc3"};
                if (std::find(std::begin(lossy), std::end(lossy), codec) != std::end(lossy))
                    issue(
                        "signal.compressed-transport", id, Confidence::inferred,
                        "Active Bluetooth route uses a lossy codec",
                        "The running transport node reports a codec with lossy coding.",
                        "PipeWire node " + std::to_string(id) + " api.bluez5.codec=" + codec,
                        "Use a lossless digital output if the measurement requires preserving samples.");
            }
            if (node.gain.soft_mute.value_or(false) ||
                std::any_of(node.gain.software.begin(), node.gain.software.end(),
                            [](float v) { return v >= 0 && v != 1.0f; }))
                issue("signal.software-gain", id, Confidence::observed,
                      "Software gain changes at least one channel",
                      "The node exposes a software mute or a non-unity linear software volume.",
                      "SPA Props softMute/softVolumes on node " + std::to_string(id),
                      "Inspect per-channel software gain and mute.");
            if (node.prop("media.role") == "DSP" || node.prop("media.category") == "Filter" ||
                node.prop("media.class") == "Audio/Filter")
                issue("signal.filter-stage", id, Confidence::inferred, "Route includes a filter stage",
                      "The active path traverses a node declaring a filter or DSP role. Its internal "
                      "bypass state is unknown.",
                      "PipeWire filter properties on node " + std::to_string(id),
                      "Inspect this filter's active preset and bypass controls.");
        }
        if (p.endpoint && p.subdevice) {
            for (const auto &ep : s.hardware.endpoints)
                if (ep.id() == *p.endpoint)
                    for (const auto &sub : ep.substreams)
                        if (sub.index == *p.subdevice && sub.state == "RUNNING") {
                            if (previous_format)
                                compare_precision(p.nodes.back(), previous_format->format, sub.format,
                                                  "node " + std::to_string(previous_format->id),
                                                  ep.id() + " hw_params");
                            if (previous && sub.format.rate)
                                compare_rate(p.nodes.back(), *previous->format.rate, *sub.format.rate,
                                             "node " + std::to_string(previous->id),
                                             ep.id() + " hw_params");
                        }
        }
    }
    for (const auto &ep : s.hardware.endpoints)
        for (const auto &sub : ep.substreams)
            if (sub.state == "XRUN")
                add({"reliability.pcm-xrun",
                     Severity::warning,
                     Confidence::observed,
                     {},
                     {},
                     "Playback PCM is in XRUN",
                     "The sampled ALSA status reports an underrun.",
                     {ep.id() + " sub" + std::to_string(sub.index) + " status=XRUN"},
                     "Inspect scheduling and buffer settings for this device.",
                     {},
                     ep.id()});
    return out;
}
} // namespace audioinspector
