#include "graph_internal.hpp"
#include <algorithm>
#include <audioinspector/report.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <sys/utsname.h>

namespace audioinspector {
using Json = nlohmann::json;
namespace {
template <class T> Json value(const std::optional<T> &v) { return v ? Json(*v) : Json(nullptr); }
Json maybe(std::string_view v) { return v.empty() ? Json(nullptr) : Json(v); }
Json format(const Format &f) {
    return {{"encoding", maybe(f.encoding)},
            {"rate_hz", value(f.rate)},
            {"channels", value(f.channels)},
            {"positions", f.positions},
            {"container_bits", value(f.container_bits)},
            {"effective_bits", nullptr}};
}
std::string label(const Object &o, bool anon) {
    return anon ? std::string(name(o.kind)) + " " + std::to_string(o.id) : o.label();
}
Properties disclose(const Object &o, bool anon) {
    if (!anon)
        return o.props;
    Properties props;
    for (auto key : {"client.id", "device.id", "node.id", "alsa.card", "alsa.device", "alsa.subdevice",
                     "api.alsa.pcm.card", "api.alsa.pcm.device"})
        if (number<Id>(o.prop(key)))
            props[key] = o.prop(key);
    // String-valued registry properties are controlled by clients.
    return props;
}
Json object(const Object &o, bool anon) {
    Json result = {{"id", o.id},
                   {"kind", name(o.kind)},
                   {"label", label(o, anon)},
                   {"properties", disclose(o, anon)},
                   {"state", maybe(o.state)},
                   {"format", format(o.format)},
                   {"evidence", "Observed"}};
    if (o.kind == Kind::node)
        result["gain"] = {{"volume", value(o.gain.volume)},
                          {"mute", value(o.gain.mute)},
                          {"channel_volumes", o.gain.channels},
                          {"soft_volumes", o.gain.software},
                          {"soft_mute", value(o.gain.soft_mute)}};
    if (o.edge)
        result["edge"] = {{"from_node", o.edge->output_node},
                          {"from_port", o.edge->output_port},
                          {"to_node", o.edge->input_node},
                          {"to_port", o.edge->input_port}};
    return result;
}
Json substream(const Substream &sub, bool anon) {
    return {{"index", sub.index},
            {"state", maybe(sub.state)},
            {"format", format(sub.format)},
            {"buffer_frames", value(sub.buffer)},
            {"period_frames", value(sub.period)},
            {"owner_pid", anon ? Json(nullptr) : value(sub.owner_pid)},
            {"evidence", "Observed"},
            {"source", "ALSA procfs hw_params and status"}};
}
Json endpoint(const Endpoint &ep, bool anon) {
    Json subs = Json::array();
    for (const auto &sub : ep.substreams)
        subs.push_back(substream(sub, anon));
    return {{"id", ep.id()},
            {"label", anon ? ep.id() : ep.label},
            {"card", ep.card},
            {"device", ep.device},
            {"card_id", anon ? Json(nullptr) : maybe(ep.card_id)},
            {"substreams", subs}};
}
std::string stage_type(const Object &o) {
    if (o.playback())
        return "playback-stream";
    if (o.prop("device.api") == "alsa")
        return "alsa-adapter";
    if (o.prop("device.api") == "bluez5")
        return "bluetooth";
    if (o.prop("media.role") == "DSP" || o.prop("media.category") == "Filter" ||
        o.prop("media.class") == "Audio/Filter")
        return "filter";
    if (o.prop("node.virtual") == "true")
        return "virtual-node";
    if (o.prop("media.class").starts_with("Audio/Sink"))
        return "sink";
    return "node";
}
bool matches_stream(const Object &o, const Filter &f) {
    return (!f.stream || o.id == *f.stream) &&
           (f.application.empty() ||
            o.prop("application.name").find(f.application) != std::string::npos);
}
bool applies(const Finding &f, const Path &p) {
    return f.stream == p.stream && std::find(f.affected_paths.begin(), f.affected_paths.end(),
                                             p.nodes) != f.affected_paths.end();
}
Json route(const Snapshot &s, const Path &p, const std::vector<Finding> &findings, bool anon) {
    Json stages = Json::array(), hops = Json::array();
    bool complete = p.active && p.boundary == "alsa-pcm";
    for (auto id : p.nodes) {
        auto it = s.graph.objects.find(id);
        if (it == s.graph.objects.end()) {
            stages.push_back({{"id", id}, {"type", "unknown"}, {"evidence", "Unknown"}});
            complete = false;
            continue;
        }
        auto v = object(it->second, anon);
        v["type"] = stage_type(it->second);
        stages.push_back(std::move(v));
        if (!it->second.format.rate || it->second.format.encoding.empty() ||
            it->second.gain.software.empty() || it->second.gain.mute.value_or(false))
            complete = false;
    }
    for (const auto &hop : p.hops) {
        Json links = Json::array();
        for (auto id : hop.links) {
            const auto &link = s.graph.objects.at(id);
            if (!usable_link(s, link))
                complete = false;
            links.push_back(object(link, anon));
        }
        hops.push_back({{"from", hop.from}, {"to", hop.to}, {"links", links}});
    }
    Json hw = nullptr;
    if (p.endpoint && p.subdevice)
        for (const auto &e : s.hardware.endpoints)
            if (e.id() == *p.endpoint)
                for (const auto &sub : e.substreams)
                    if (sub.index == *p.subdevice) {
                        hw = substream(sub, anon);
                        if (sub.state != "RUNNING" || !sub.format.rate)
                            complete = false;
                    }
    complete = complete && !hw.is_null();
    bool detected = false, possible = false;
    for (const auto &f : findings)
        if (applies(f, p)) {
            if (f.rule == "signal.rate-change" || f.rule == "signal.software-gain" ||
                f.rule == "signal.compressed-transport")
                detected = true;
            else if (f.rule.starts_with("signal."))
                possible = true;
        }
    return {{"stream", p.stream},
            {"active", p.active},
            {"boundary", p.boundary},
            {"stages", stages},
            {"hops", hops},
            {"alsa_endpoint", value(p.endpoint)},
            {"alsa_subdevice", value(p.subdevice)},
            {"hardware", hw},
            {"assessment", detected   ? "detected-modifications"
                           : possible ? "potential-modifications"
                           : complete ? "no-detected-modifications"
                                      : "insufficient-evidence"},
            {"sample_verification", "Unknown"},
            {"routing_evidence", "PipeWire link endpoints; internal channel routing is opaque"}};
}
Json finding(const Finding &f, bool anon) {
    auto observations = f.evidence;
    if (anon && (f.rule == "service.pipewire" || f.rule == "signal.channel-route"))
        observations = {"See the affected interface and object identifiers."};
    return {{"id", f.rule},
            {"severity", name(f.severity)},
            {"confidence", name(f.confidence)},
            {"stream", value(f.stream)},
            {"node", value(f.node)},
            {"endpoint", value(f.endpoint)},
            {"description", f.description},
            {"explanation", f.explanation},
            {"observations", observations},
            {"suggested_resolution", f.resolution},
            {"automatic_correction", false}};
}
Json platform(bool anon) {
    utsname u{};
    uname(&u);
    std::ifstream f("/etc/os-release");
    std::string os;
    for (std::string line; std::getline(f, line);)
        if (line.starts_with("PRETTY_NAME=")) {
            os = line.substr(12);
            if (os.size() > 1 && os.front() == '"' && os.back() == '"')
                os = os.substr(1, os.size() - 2);
        }
    return {{"distribution", anon ? Json(nullptr) : maybe(os)},
            {"kernel", anon ? Json(nullptr) : maybe(u.release)},
            {"architecture", u.machine}};
}
} // namespace

Json report(const Snapshot &s, std::string_view view, const Filter &f, bool anon) {
    const bool full = view == "report";
    Json result = {{"schema_version", 1},
                   {"command", view},
                   {"generation", s.generation},
                   {"anonymized", anon},
                   {"capabilities",
                    {{"pipewire", s.graph.available},
                     {"pipewire_version", anon ? Json(nullptr) : maybe(s.graph.version)},
                     {"pipewire_error",
                      anon && !s.graph.error.empty() ? Json("Unavailable") : maybe(s.graph.error)},
                     {"alsa", s.hardware.available},
                     {"alsa_version", maybe(s.hardware.version)},
                     {"pipewire_issues", anon ? Json::array() : Json(s.graph.issues)},
                     {"alsa_issues", anon ? Json::array() : Json(s.hardware.issues)},
                     {"issue_count", s.hardware.issues.size() + s.graph.issues.size()},
                     {"profiler", false},
                     {"digital_loopback_verification", false},
                     {"bluez_dbus", false},
                     {"libpulse", false}}}};
    auto routes = paths(s);
    auto findings = diagnose(s, routes);
    if (full || view == "status") {
        result["system"] = platform(anon);
        Properties clock;
        for (const auto &[k, v] : s.graph.clock)
            if (!anon || ((k == "clock.rate" || k == "clock.allowed-rates" || k == "clock.force-rate" ||
                           k == "clock.quantum" || k == "clock.force-quantum" ||
                           k == "clock.min-quantum" || k == "clock.max-quantum") &&
                          v.find_first_not_of("0123456789[] ,") == v.npos))
                clock[k] = v;
        result["clock"] = clock;
        result["summary"] = {
            {"playback_streams", std::count_if(s.graph.objects.begin(), s.graph.objects.end(),
                                               [](const auto &pair) { return pair.second.playback(); })},
            {"alsa_endpoints", s.hardware.endpoints.size()},
            {"paths", routes.size()},
            {"findings", findings.size()}};
    }
    if (full || view == "streams") {
        auto &a = result["streams"] = Json::array();
        for (const auto &[id, o] : s.graph.objects)
            if (o.playback() && matches_stream(o, f))
                a.push_back(object(o, anon));
    }
    if (full || view == "devices") {
        auto &a = result["devices"] = Json::array();
        for (const auto &ep : s.hardware.endpoints)
            if (f.device.empty() || f.device == ep.id())
                a.push_back(endpoint(ep, anon));
        auto &pw = result["pipewire_devices"] = Json::array();
        for (const auto &[id, o] : s.graph.objects)
            if (o.kind == Kind::device && o.prop("media.class").starts_with("Audio/") &&
                f.device.empty())
                pw.push_back(object(o, anon));
    }
    if (full || view == "graph") {
        auto &a = result["objects"] = Json::array();
        for (const auto &[id, o] : s.graph.objects)
            a.push_back(object(o, anon));
    }
    auto relevant = [&](const Path &p) {
        return matches_stream(s.graph.objects.at(p.stream), f) &&
               (f.device.empty() || p.endpoint == f.device);
    };
    if (full || view == "path") {
        auto &a = result["paths"] = Json::array();
        for (const auto &p : routes)
            if (relevant(p))
                a.push_back(route(s, p, findings, anon));
        auto &pcm = result["open_pcms"] = Json::array();
        if (!f.stream && f.application.empty())
            for (const auto &e : s.hardware.endpoints)
                if (f.device.empty() || f.device == e.id())
                    for (const auto &sub : e.substreams)
                        if (!sub.format.encoding.empty()) {
                            auto v = substream(sub, anon);
                            v["endpoint"] = e.id();
                            v["upstream"] = "Unknown";
                            pcm.push_back(v);
                        }
    }
    if (full || view == "check") {
        auto &a = result["findings"] = Json::array();
        for (const auto &x : findings) {
            if (f.severity && *f.severity != x.severity)
                continue;
            if ((f.stream || !f.application.empty() || !f.device.empty()) &&
                !(x.endpoint == f.device && !f.stream && f.application.empty())) {
                if (!std::any_of(routes.begin(), routes.end(),
                                 [&](const auto &p) { return relevant(p) && applies(x, p); }))
                    continue;
            }
            a.push_back(finding(x, anon));
        }
    }
    return result;
}
Json event_record(const Event &e, bool anon) {
    return {{"schema_version", 1},
            {"command", "monitor"},
            {"sequence", e.sequence},
            {"unix_ms", e.unix_ms},
            {"event", e.type},
            {"subject", e.subject},
            {"detail", anon ? Json(nullptr) : maybe(e.detail)}};
}
Json probe_record(const Probe &p) {
    return {{"schema_version", 1},
            {"command", "probe"},
            {"endpoint", p.endpoint},
            {"error", maybe(p.error)},
            {"tested_supported_rates_hz", p.tested_rates},
            {"formats", p.formats},
            {"min_channels", value(p.min_channels)},
            {"max_channels", value(p.max_channels)}};
}
namespace {
std::string display(const Json &j) {
    if (j.is_null())
        return "unknown";
    if (!j.is_string())
        return j.dump();
    auto quoted = j.dump(-1, ' ', false, Json::error_handler_t::replace);
    return quoted.substr(1, quoted.size() - 2);
}
std::string format_text(const Json &v) {
    return display(v["encoding"]) + " / " + display(v["rate_hz"]) + " Hz / " + display(v["channels"]) +
           " ch";
}
} // namespace
std::string render_text(const Json &r, bool colour) {
    std::ostringstream out;
    if (r["command"] == "monitor") {
        out << r["sequence"] << "  " << display(r["event"]) << "  " << display(r["subject"]);
        if (!r["detail"].is_null())
            out << "  " << display(r["detail"]);
        out << '\n';
        return out.str();
    }
    if (r["command"] == "probe") {
        out << display(r["endpoint"]) << "  hardware constraints\n";
        if (!r["error"].is_null())
            out << "  " << display(r["error"]) << '\n';
        else
            out << "  Tested rates (Hz) " << r["tested_supported_rates_hz"] << "\n  Formats "
                << r["formats"] << "\n  Channels " << r["min_channels"] << "–" << r["max_channels"]
                << '\n';
        return out.str();
    }
    const auto &c = r["capabilities"];
    out << "PipeWire "
        << (c["pipewire"] == true ? display(c["pipewire_version"]) : display(c["pipewire_error"]))
        << "  |  ALSA " << (c["alsa"] == true ? display(c["alsa_version"]) : "unavailable") << '\n';
    for (auto key : {"pipewire_issues", "alsa_issues"})
        for (const auto &issue : c[key])
            out << "  " << display(issue) << '\n';
    if (r.contains("system"))
        out << display(r["system"]["distribution"]) << "  kernel " << display(r["system"]["kernel"])
            << "  " << display(r["system"]["architecture"]) << '\n';
    if (r.contains("summary")) {
        auto s = r["summary"];
        out << s["playback_streams"] << " playback streams, " << s["alsa_endpoints"] << " ALSA outputs, "
            << s["paths"] << " paths, " << s["findings"] << " findings\n";
    }
    if (r.contains("clock"))
        for (const auto &[k, v] : r["clock"].items())
            out << "  " << k << " = " << display(v) << '\n';
    for (auto key :
         {"devices", "pipewire_devices", "streams", "objects", "paths", "open_pcms", "findings"})
        if (r.contains(key)) {
            out << '\n' << key << " (" << r[key].size() << ")\n";
            for (const auto &v : r[key]) {
                if (v.contains("stages")) {
                    for (size_t i = 0; i < v["stages"].size(); ++i) {
                        const auto &n = v["stages"][i];
                        if (i)
                            out << " -> ";
                        out << display(n.value("label", std::string("unknown"))) << " [" << n["id"]
                            << "]";
                        if (n.contains("format") && !n["format"]["rate_hz"].is_null())
                            out << " " << format_text(n["format"]);
                    }
                    if (!v["alsa_endpoint"].is_null())
                        out << " -> " << display(v["alsa_endpoint"]);
                    out << "\n  " << display(v["boundary"]) << ", "
                        << (v["active"] == true ? "active" : "inactive or incomplete") << ", "
                        << display(v["assessment"]) << "; sample verification unknown\n";
                    for (const auto &h : v["hops"])
                        for (const auto &l : h["links"])
                            out << "  link " << l["id"] << ": port " << l["edge"]["from_port"] << " -> "
                                << l["edge"]["to_port"] << " (" << display(l["state"]) << ")\n";
                    if (!v["hardware"].is_null())
                        out << "  ALSA hw_params: " << format_text(v["hardware"]["format"]) << "\n";
                } else if (v.contains("observations")) {
                    auto highlight = colour && v["severity"] == "warning";
                    out << (highlight ? "\033[33m" : "") << display(v["severity"])
                        << (highlight ? "\033[0m" : "") << " [" << display(v["confidence"]) << "] "
                        << display(v["id"]) << "  " << display(v["description"]) << '\n';
                    out << "  " << display(v["explanation"]) << '\n';
                    for (const auto &e : v["observations"])
                        out << "  " << display(e) << '\n';
                    out << "  " << display(v["suggested_resolution"]) << '\n';
                } else if (v.contains("substreams")) {
                    out << display(v["id"]) << "  " << display(v["label"]) << '\n';
                    for (const auto &sub : v["substreams"])
                        out << "  sub" << sub["index"] << " " << display(sub["state"]) << "  "
                            << format_text(sub["format"]) << "\n";
                } else if (v.contains("endpoint")) {
                    out << display(v["endpoint"]) << " sub" << v["index"] << "  " << display(v["state"])
                        << "  " << format_text(v["format"]) << "  period " << display(v["period_frames"])
                        << " / buffer " << display(v["buffer_frames"]) << " frames\n";
                } else {
                    out << display(v["kind"]) << " " << v["id"] << "  " << display(v["label"]) << "  "
                        << display(v["state"]);
                    if (!v["format"]["encoding"].is_null())
                        out << "  " << format_text(v["format"]);
                    if (v.contains("edge"))
                        out << "  " << v["edge"]["from_node"] << "/" << v["edge"]["from_port"] << " -> "
                            << v["edge"]["to_node"] << "/" << v["edge"]["to_port"];
                    out << '\n';
                }
            }
        }
    return out.str();
}
} // namespace audioinspector
