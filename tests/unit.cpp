#include "../src/backends/backend.hpp"
#include <algorithm>
#include <audioinspector/report.hpp>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <set>
using namespace audioinspector;
namespace {
void require(bool condition, const std::string &what) {
    if (!condition)
        throw std::runtime_error(what);
}
Snapshot fixture() {
    Snapshot s;
    auto dir = std::filesystem::path(FIXTURES);
    s.hardware = read_proc(dir / "alsa");
    s.graph.available = true;
    auto data = nlohmann::json::parse(std::ifstream(dir / "stereo.json"));
    for (const auto &item : data["objects"]) {
        Object o;
        o.id = item[0];
        o.kind = item[1] == "node" ? Kind::node : Kind::port;
        o.state = item[2];
        o.props = item[3].get<Properties>();
        if (o.kind == Kind::node) {
            o.format = {"S16LE", 48000, 2, 16, {"FL", "FR"}};
            o.gain.software = {1, 1};
        }
        s.graph.objects.emplace(o.id, o);
    }
    for (const auto &item : data["links"]) {
        Object o;
        o.id = item[0];
        o.kind = Kind::link;
        o.state = "active";
        o.edge = Edge{item[1], item[2], item[3], item[4]};
        s.graph.objects.emplace(o.id, o);
    }
    return s;
}
struct Builder {
    Snapshot s = fixture();
    Id next = 20;
    Id node(Properties props) {
        Object o;
        o.id = next++;
        o.kind = Kind::node;
        o.state = "running";
        o.props = std::move(props);
        o.format = {"S16LE", 48000, 2, 16, {"FL", "FR"}};
        o.gain.software = {1, 1};
        s.graph.objects.emplace(o.id, o);
        return o.id;
    }
    Id port(Id parent, std::string dir) {
        Object o;
        o.id = next++;
        o.kind = Kind::port;
        o.props = {
            {"node.id", std::to_string(parent)}, {"port.direction", dir}, {"audio.channel", "FL"}};
        s.graph.objects.emplace(o.id, o);
        return o.id;
    }
    Id link(Id from, Id to, std::optional<Id> input = {}) {
        Id a = port(from, "out");
        Id b = input ? *input : port(to, "in");
        Object l;
        l.kind = Kind::link;
        l.id = next++;
        l.state = "active";
        l.edge = Edge{from, a, to, b};
        s.graph.objects.emplace(l.id, l);
        return l.id;
    }
    bool has(std::string_view id) const {
        auto f = diagnose(s, paths(s));
        return std::any_of(f.begin(), f.end(), [&](const auto &item) { return item.rule == id; });
    }
};
void baseline() {
    Builder b;
    auto p = paths(b.s);
    require(p.size() == 1 && p[0].active && p[0].nodes == std::vector<Id>{1, 2}, "one active route");
    require(p[0].hops[0].links == std::vector<Id>{7, 8} && p[0].endpoint == "hw:2,4" &&
                p[0].subdevice == 0,
            "stereo links and exact ALSA association");
    require(!b.has("signal.rate-change"), "matching rates");
    auto &sub = b.s.hardware.endpoints.at(0).substreams.at(0);
    require(sub.period == 1024 && sub.buffer == 32768 && sub.format.rate == 48000 &&
                sub.owner_pid == 1234,
            "kernel hw_params and status parsed");
    b.s.graph.objects.at(2).props.erase("alsa.subdevice");
    require(!paths(b.s)[0].subdevice, "ambiguous hardware subdevice");
    b.s.graph.objects.at(2).props["api.alsa.pcm.card"] = "0";
    require(!paths(b.s)[0].endpoint, "conflicting card observations");
    b.s.graph.objects.clear();
    auto data = report(b.s, "path");
    require(data["paths"].empty() && data["open_pcms"].size() == 1 &&
                data["open_pcms"][0]["upstream"] == "Unknown",
            "ALSA-only PCM remains visible");
}
void rates_and_gain() {
    Builder b;
    auto &sink = b.s.graph.objects[2];
    auto &source = b.s.graph.objects[1];
    source.format.rate = 44100;
    require(b.has("signal.rate-change"), "unequal rates");
    source.format.rate.reset();
    require(!b.has("signal.rate-change"), "unknown rate");
    sink.gain.channels = {0.1f, 0.1f};
    require(!b.has("signal.software-gain"), "hardware-backed gain");
    sink.gain.software = {0.5f, 1.f};
    require(b.has("signal.software-gain"), "one attenuated channel");
    sink.format.encoding = "S32LE";
    sink.format.container_bits = 32;
    require(!b.has("signal.quantisation"), "lossless widening");
    source.format = {"S24_32LE", 96000, 2, 32, {}};
    sink.format = {"S16LE", 96000, 2, 16, {}};
    require(b.has("signal.quantisation"), "precision reduction");
    require(b.has("signal.rate-change"), "hardware and negotiated rates differ");
    source.format = {"S24_32LE", 48000, 2, 32, {}};
    sink.format = {"S24LE", 48000, 2, 24, {}};
    require(!b.has("signal.quantisation"), "packed versus padded 24 bit");
    b.s.hardware.endpoints[0].substreams[0].format.encoding = "S16_LE";
    require(b.has("signal.quantisation"), "narrowing at the kernel boundary");
    b.s.graph.clock["clock.force-rate"] = "96000";
    require(b.has("clock.forced-rate"), "forced clock");
    b.s.hardware.endpoints[0].substreams[0].state = "XRUN";
    require(b.has("reliability.pcm-xrun"), "observed xrun");
}
void convergence() {
    Builder b;
    auto stream = b.node({{"media.class", "Stream/Output/Audio"}});
    auto other = b.node({{"media.class", "Audio/Sink"}});
    b.link(stream, other);
    require(paths(b.s).size() == 2 && !b.has("signal.shared-input"), "independent streams");
    auto adjacent = b.link(stream, 2, 6);
    require(b.has("signal.shared-input") && !b.has("signal.rate-change"), "equal-rate shared input");
    b.s.graph.objects[adjacent].state = "paused";
    require(!b.has("signal.shared-input"), "paused input link");
    b.s.graph.objects[adjacent].state = "active";
    b.s.graph.objects[stream].state = "idle";
    require(!b.has("signal.shared-input"), "idle source");
    b.s.graph.objects[stream].state = "running";
    b.s.graph.objects[adjacent].edge->input_port = 999;
    require(!b.has("signal.shared-input"), "missing input port");
    b.s.graph.objects[5].props["audio.channel"] = "FR";
    require(b.has("signal.channel-route"), "channel remap");
}
void topology() {
    Builder b;
    auto dsp = b.node({{"media.class", "Audio/Filter"}, {"node.name", "Effects fixture"}});
    require(!b.has("signal.filter-stage"), "unrouted DSP");
    auto virtual_sink = b.node({{"media.class", "Audio/Sink"}, {"node.virtual", "true"}});
    b.link(1, virtual_sink);
    b.link(virtual_sink, dsp);
    auto bt = b.node({{"media.class", "Audio/Sink"}, {"device.api", "bluez5"}});
    b.link(dsp, bt);
    auto p = paths(b.s);
    require(p.size() == 2 && p[1].boundary == "bluetooth-transport" && b.has("signal.filter-stage"),
            "active DSP branch and Bluetooth boundary");
    auto data = report(b.s, "path");
    require(data["paths"][0]["assessment"] == "no-detected-modifications" &&
                data["paths"][1]["assessment"] == "potential-modifications",
            "branch-local assessment");
    b.s.graph.objects[bt].props["api.bluez5.codecs"] = "sbc";
    require(!b.has("signal.compressed-transport"),
            "advertised codec does not identify active transport");
    b.s.graph.objects[bt].props["api.bluez5.codec"] = "sbc";
    require(b.has("signal.compressed-transport"), "negotiated lossy transport");
    b.link(dsp, virtual_sink);
    p = paths(b.s);
    require(std::any_of(p.begin(), p.end(), [](const auto &p) { return p.boundary == "cycle"; }),
            "loopback cycle terminates");
    b.s.graph.objects.erase(bt);
    p = paths(b.s);
    require(std::any_of(p.begin(), p.end(),
                        [](const auto &p) { return p.boundary == "missing-node" && !p.active; }),
            "removed peer");
    (void)report(b.s, "report");
    b.s.graph.objects.erase(7);
    b.s.graph.objects.erase(8);
    b.s.graph.objects[1].state = "suspended";
    require(!b.has("signal.filter-stage"), "suspended stream");
    b.s.graph.objects.clear();
    require(paths(b.s).empty(), "empty graph after disconnect");
}
void boundaries() {
    Builder b;
    b.s.graph.objects.erase(7);
    b.s.graph.objects.erase(8);
    auto path = report(b.s, "path")["paths"][0];
    require(path["boundary"] == "unconnected" && path["sample_verification"] == "Unknown",
            "disconnected path");
    b.s.graph.available = false;
    b.s.graph.error = "Permission denied: /home/sensitive";
    require(b.has("service.pipewire"), "missing service/permission");
    b.s.graph.objects[1].props["node.name"] = "BlueZ_AA:BB:CC:DD:EE:FF";
    b.s.graph.objects[1].props["application.name"] = "/home/sensitive";
    b.s.graph.clock["clock.rate"] = "sensitive";
    auto privacy = report(b.s, "report", {}, true).dump();
    require(privacy.find("sensitive") == privacy.npos && privacy.find("AA:BB") == privacy.npos &&
                privacy.find("FixtureDAC") == privacy.npos,
            "anonymization");
    auto absent = read_proc(std::filesystem::path(FIXTURES) / "absent");
    require(!absent.available && !absent.issues.empty(), "missing procfs capability");
    b.s.hardware.endpoints[0].substreams[0].format.channels = 8;
    require(report(b.s, "devices")["devices"][0]["substreams"][0]["format"]["channels"] == 8,
            "HDMI multichannel observation");
}
} // namespace
int main() {
    try {
        baseline();
        rates_and_gain();
        convergence();
        topology();
        boundaries();
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
