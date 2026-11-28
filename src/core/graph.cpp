#include <audioinspector/model.hpp>
#include <algorithm>
#include <cmath>
#include <set>
#include <tuple>

namespace audioinspector {
namespace {
using Adjacency = std::map<Id,std::map<Id,std::vector<Id>>>;

bool usable_link(const Snapshot& s, const Object& link) {
    if (!link.edge || link.state != "active") return false;
    const auto& e = *link.edge;
    auto owns = [&](Id port, Id node, std::string_view direction) {
        auto i = s.graph.objects.find(port);
        return i != s.graph.objects.end() && i->second.kind == Kind::port &&
            number<Id>(i->second.prop("node.id")) == node && i->second.prop("port.direction") == direction;
    };
    return owns(e.output_port, e.output_node, "out") && owns(e.input_port, e.input_node, "in");
}

void trace(const Snapshot& s, const Adjacency& adj, Path& p, std::vector<Path>& result, size_t& budget) {
    // A highly connected graph can contain exponentially many simple paths.
    if (budget == 0) return;
    --budget;
    auto finish = [&](std::string boundary) { auto last = p; last.boundary = std::move(boundary); result.push_back(std::move(last)); };
    if (budget == 0 || p.nodes.size() >= 64) { finish("traversal-limit"); return; }
    const Id id = p.nodes.back();
    auto it = s.graph.objects.find(id);
    if (it == s.graph.objects.end() || it->second.kind != Kind::node) { p.active=false; finish("missing-node"); return; }
    const auto& node = it->second;
    const bool active = p.active && node.state == "running";
    p.active = active;
    if (auto ep = destination(node,s.hardware)) {
        auto last = p; last.boundary = "alsa-pcm"; last.endpoint = ep->id();
        // A card/device match alone cannot select one of several substreams.
        auto sub = number<unsigned>(node.prop("alsa.subdevice"));
        for (const auto& candidate : ep->substreams)
            if (sub == candidate.index || (!sub && ep->substreams.size() == 1)) last.subdevice = candidate.index;
        result.push_back(std::move(last)); return;
    }
    auto media = node.prop("media.class");
    if (media.starts_with("Audio/Sink") && (node.prop("device.api") == "alsa" ||
        node.prop("device.api") == "bluez5" || node.prop("api.alsa.pcm.card") != "")) {
        finish(node.prop("device.api") == "bluez5" ? "bluetooth-transport" : "unmatched-alsa"); return;
    }
    auto next = adj.find(id);
    if (next == adj.end() || next->second.empty()) {
        finish(node.playback() ? "unconnected" : "opaque-destination"); return;
    }
    for (const auto& [to, links] : next->second) {
        if (!budget) break;
        bool cycle = std::find(p.nodes.begin(),p.nodes.end(),to) != p.nodes.end();
        p.nodes.push_back(to); p.hops.push_back({id,to,links});
        p.active = active && std::any_of(links.begin(),links.end(),[&](Id l){return usable_link(s,s.graph.objects.at(l));});
        if (cycle) { --budget; finish("cycle"); } else trace(s,adj,p,result,budget);
        p.nodes.pop_back(); p.hops.pop_back(); p.active = active;
    }
}
}

std::vector<Path> paths(const Snapshot& s) {
    Adjacency adj;
    for (const auto& [id,o] : s.graph.objects) if (o.kind == Kind::link && o.edge)
        adj[o.edge->output_node][o.edge->input_node].push_back(id);
    std::vector<Path> result;
    for (const auto& [id,o] : s.graph.objects) if (o.playback()) {
        size_t budget = 512;
        Path p; p.stream = id; p.nodes = {id}; p.active = true;
        trace(s,adj,p,result,budget);
        if (!budget && result.back().boundary != "traversal-limit") {
            p.boundary = "traversal-limit"; p.active = false; result.push_back(std::move(p));
        }
    }
    return result;
}

std::vector<Finding> diagnose(const Snapshot& s, const std::vector<Path>& routes) {
    std::vector<Finding> out;
    std::map<std::tuple<std::string,Id,Id,std::string>,size_t> seen;
    auto add = [&](Finding f) {
        auto [it,fresh]=seen.emplace(std::make_tuple(f.rule,f.stream.value_or(0),f.node.value_or(0),
            f.evidence.empty() ? "" : f.evidence.front()),out.size());
        if (fresh) out.push_back(std::move(f));
        else if (!f.affected_paths.empty()) out[it->second].affected_paths.push_back(std::move(f.affected_paths.front()));
    };
    if (!s.graph.available) add({"service.pipewire",Severity::warning,Confidence::observed,{},{},
        "PipeWire graph unavailable","The native connection did not produce a synchronized graph.",
        {s.graph.error},"Check the current user's runtime directory and PipeWire session."});
    if (auto it = s.graph.clock.find("clock.force-rate"); it != s.graph.clock.end() && number<unsigned>(it->second).value_or(0) > 0)
        add({"clock.forced-rate",Severity::info,Confidence::observed,{},{},"Graph rate is forced",
            "A forced rate restricts rate switching. Its effect depends on the active route.",
            {"settings clock.force-rate=" + it->second},"Review the session clock setting if rate switching is desired."});
    if (auto it=s.graph.clock.find("clock.allowed-rates"); it!=s.graph.clock.end()) {
        const auto start=it->second.find_first_not_of(" [");
        const auto end=it->second.find_last_not_of(" ]");
        if(start!=std::string::npos && number<unsigned>(std::string_view(it->second).substr(start,end-start+1)))
            add({"clock.single-allowed-rate",Severity::info,Confidence::observed,{},{},"Clock has one allowed rate",
                "The live settings list restricts automatic rate switching. A matching stream can still play at its negotiated rate.",
                {"settings clock.allowed-rates="+it->second},"Review the allowed rates if the hardware and material use multiple rates."});
    }
    std::map<Id,std::set<Id>> sources;
    // Only simultaneous stream outputs on the same input port establish convergence.
    for (const auto& [id,o] : s.graph.objects) if (usable_link(s,o)) {
        auto src = s.graph.objects.find(o.edge->output_node);
        if (src != s.graph.objects.end() && src->second.playback() && src->second.state == "running")
            sources[o.edge->input_port].insert(src->first);
    }
    for (const auto& p : routes) {
        if (!p.active || p.hops.empty()) continue;
        auto issue = [&](std::string rule, Id node, Confidence c, std::string title, std::string why,
                         std::string evidence, std::string action) {
            add({std::move(rule),Severity::warning,c,p.stream,node,std::move(title),std::move(why),
                {std::move(evidence)},std::move(action),{p.nodes}});
        };
        for (const auto& hop : p.hops) for (auto id : hop.links) {
            const auto& link = s.graph.objects.at(id);
            if (!usable_link(s,link)) continue;
            const auto& edge = *link.edge;
            if (sources[edge.input_port].size() > 1 && sources[edge.input_port].contains(p.stream))
                issue("signal.shared-input",hop.to,Confidence::inferred,"Streams converge on a shared input",
                    "Concurrent links deliver multiple running streams to one input port. Summing depends on its mixer and signal contents.",
                    "PipeWire input port " + std::to_string(edge.input_port) + " has " + std::to_string(sources[edge.input_port].size()) + " active stream sources",
                    "Inspect the other stream routed to this port.");
            const auto from = s.graph.objects.at(edge.output_port).prop("audio.channel");
            const auto to = s.graph.objects.at(edge.input_port).prop("audio.channel");
            if (!from.empty() && !to.empty() && from != to)
                issue("signal.channel-route",hop.to,Confidence::observed,"Port channel labels differ",
                      "This link connects differently labelled channel positions.",
                      "link " + std::to_string(id) + " " + from + " -> " + to,"Check whether this channel assignment is intentional.");
        }
        auto compare_rate = [&](Id node,unsigned a,unsigned b,std::string left,std::string right) {
            if (a != b) issue("signal.rate-change",node,Confidence::inferred,"Sample rates differ along the route",
                "The observed rate difference implies conversion for continuous playback. The converter location is unknown.",
                left + "=" + std::to_string(a) + " Hz, " + right + "=" + std::to_string(b) + " Hz",
                "Inspect the stream's negotiated rate, the graph clock and endpoint configuration.");
        };
        const Object* previous = nullptr;
        for (auto id : p.nodes) {
            const auto& node = s.graph.objects.at(id);
            if (previous && !node.format.encoding.empty()) {
                const auto& a=previous->format;
                const auto& b=node.format;
                auto bits=[](const Format& f)->unsigned {
                    if(f.encoding.starts_with("S24_32") || f.encoding.starts_with("U24_32")) return 24;
                    return f.container_bits.value_or(0);
                };
                bool integer_out=b.encoding.starts_with("S") || b.encoding.starts_with("U");
                bool integer_in=a.encoding.starts_with("S") || a.encoding.starts_with("U");
                if(integer_out && (a.encoding.starts_with("F") || (integer_in && bits(b) && bits(a)>bits(b))))
                    issue("signal.quantisation",id,Confidence::inferred,"Output format can require quantisation",
                        "Precision loss depends on the actual sample values. The source's effective bit depth is unknown.",
                        "node "+std::to_string(previous->id)+" "+a.encoding+" -> node "+std::to_string(id)+" "+b.encoding,
                        "Compare source precision with the negotiated formats and hardware parameters.");
            }
            if (node.format.rate) {
                if (previous) compare_rate(id,*previous->format.rate,*node.format.rate,"node " + std::to_string(previous->id),"node " + std::to_string(id));
                previous = &node;
            }
            if (node.gain.soft_mute.value_or(false) || std::any_of(node.gain.software.begin(),node.gain.software.end(),
                [](float v){return v >= 0 && v < 0.99999f;}))
                issue("signal.software-gain",id,Confidence::observed,"Software gain attenuates at least one channel",
                    "The node exposes a software mute or a below-unity linear software volume.",
                    "SPA Props softMute/softVolumes on node " + std::to_string(id),"Inspect per-channel software gain and mute.");
            if (node.prop("media.role") == "DSP" || node.prop("media.category") == "Filter" || node.prop("media.class") == "Audio/Filter")
                issue("signal.filter-stage",id,Confidence::inferred,"Route includes a filter stage",
                    "The active path traverses a node declaring a filter or DSP role. Its internal bypass state is unknown.",
                    "PipeWire filter properties on node " + std::to_string(id),"Inspect this filter's active preset and bypass controls.");
        }
        if (p.endpoint && p.subdevice && previous) {
            for (const auto& ep : s.hardware.endpoints) if (ep.id() == *p.endpoint)
                for (const auto& sub : ep.substreams) if (sub.index == *p.subdevice && sub.state == "RUNNING" && sub.format.rate)
                    compare_rate(p.nodes.back(),*previous->format.rate,*sub.format.rate,"node " + std::to_string(previous->id),ep.id() + " hw_params");
        }
    }
    for (const auto& ep : s.hardware.endpoints) for (const auto& sub : ep.substreams)
        if (sub.state == "XRUN") add({"reliability.pcm-xrun",Severity::warning,Confidence::observed,{},{},"Playback PCM is in XRUN",
            "The sampled ALSA status reports an underrun.",{ep.id() + " sub" + std::to_string(sub.index) + " status=XRUN"},
            "Inspect scheduling and buffer settings for this device."});
    return out;
}
}
