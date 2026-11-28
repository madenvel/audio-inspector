#include "graph_internal.hpp"
#include <algorithm>

namespace audioinspector {

bool usable_link(const Snapshot &s, const Object &link) {
    if (!link.edge || link.state != "active")
        return false;
    const auto &e = *link.edge;
    auto owns = [&](Id port, Id node, std::string_view direction) {
        auto i = s.graph.objects.find(port);
        return i != s.graph.objects.end() && i->second.kind == Kind::port &&
               number<Id>(i->second.prop("node.id")) == node &&
               i->second.prop("port.direction") == direction;
    };
    return owns(e.output_port, e.output_node, "out") && owns(e.input_port, e.input_node, "in");
}

namespace {
using Adjacency = std::map<Id, std::map<Id, std::vector<Id>>>;
void trace(const Snapshot &s, const Adjacency &adj, Path &p, std::vector<Path> &result, size_t &budget) {
    // A highly connected graph can contain exponentially many simple paths.
    if (budget == 0)
        return;
    --budget;
    auto finish = [&](std::string boundary) {
        auto last = p;
        last.boundary = std::move(boundary);
        result.push_back(std::move(last));
    };
    if (budget == 0 || p.nodes.size() >= 64) {
        p.active = false;
        finish("traversal-limit");
        return;
    }
    const Id id = p.nodes.back();
    auto it = s.graph.objects.find(id);
    if (it == s.graph.objects.end() || it->second.kind != Kind::node) {
        p.active = false;
        finish("missing-node");
        return;
    }
    const auto &node = it->second;
    const bool active = p.active && node.state == "running";
    p.active = active;
    if (auto ep = destination(node, s.hardware)) {
        auto last = p;
        last.boundary = "alsa-pcm";
        last.endpoint = ep->id();
        // A card/device match alone cannot select one of several substreams.
        auto sub = number<unsigned>(node.prop("alsa.subdevice"));
        for (const auto &candidate : ep->substreams)
            if (sub == candidate.index || (!sub && ep->substreams.size() == 1))
                last.subdevice = candidate.index;
        result.push_back(std::move(last));
        return;
    }
    auto media = node.prop("media.class");
    if (media.starts_with("Audio/Sink") &&
        (node.prop("device.api") == "alsa" || node.prop("device.api") == "bluez5" ||
         node.prop("api.alsa.pcm.card") != "")) {
        finish(node.prop("device.api") == "bluez5" ? "bluetooth-transport" : "unmatched-alsa");
        return;
    }
    auto next = adj.find(id);
    if (next == adj.end() || next->second.empty()) {
        if (node.playback())
            p.active = false;
        finish(node.playback() ? "unconnected" : "opaque-destination");
        return;
    }
    for (const auto &[to, links] : next->second) {
        if (!budget)
            break;
        bool cycle = std::find(p.nodes.begin(), p.nodes.end(), to) != p.nodes.end();
        p.nodes.push_back(to);
        p.hops.push_back({id, to, links});
        p.active = active && std::any_of(links.begin(), links.end(),
                                         [&](Id l) { return usable_link(s, s.graph.objects.at(l)); });
        if (cycle) {
            --budget;
            finish("cycle");
        } else
            trace(s, adj, p, result, budget);
        p.nodes.pop_back();
        p.hops.pop_back();
        p.active = active;
    }
}
} // namespace

std::vector<Path> paths(const Snapshot &s) {
    Adjacency adj;
    for (const auto &[id, o] : s.graph.objects)
        if (o.kind == Kind::link && o.edge)
            adj[o.edge->output_node][o.edge->input_node].push_back(id);
    std::vector<Path> result;
    for (const auto &[id, o] : s.graph.objects)
        if (o.playback()) {
            size_t budget = 512;
            Path p;
            p.stream = id;
            p.nodes = {id};
            p.active = true;
            trace(s, adj, p, result, budget);
            if (!budget && result.back().boundary != "traversal-limit") {
                p.boundary = "traversal-limit";
                p.active = false;
                result.push_back(std::move(p));
            }
        }
    return result;
}

} // namespace audioinspector
