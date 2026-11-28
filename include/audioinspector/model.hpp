#pragma once
#include <charconv>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace audioinspector {
using Id = std::uint32_t;
using Properties = std::map<std::string, std::string>;
enum class Kind { client, device, node, port, link };
enum class Confidence { observed, inferred, unknown, verified };
enum class Severity { info, warning, error };
std::string_view name(Kind);
std::string_view name(Confidence);
std::string_view name(Severity);
template <class T> std::optional<T> number(std::string_view s) {
    T n{};
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (error == std::errc{} && end == s.data() + s.size() && !s.empty())
        return n;
    return {};
}
struct Format {
    std::string encoding;
    std::optional<unsigned> rate, channels, container_bits;
    std::vector<std::string> positions;
    bool operator==(const Format &) const = default;
};
struct Gain {
    std::optional<float> volume;
    std::optional<bool> mute, soft_mute;
    std::vector<float> channels, software;
    bool operator==(const Gain &) const = default;
};
struct Edge {
    Id output_node, output_port, input_node, input_port;
    bool operator==(const Edge &) const = default;
};
struct Object {
    Id id{};
    Kind kind{};
    Properties props;
    std::string state;
    Format format;
    Gain gain;
    std::optional<Edge> edge;
    std::string prop(const std::string &key) const;
    std::string label() const;
    bool playback() const;
    bool operator==(const Object &) const = default;
};
struct Substream {
    unsigned index{};
    std::string state;
    Format format;
    std::optional<unsigned> period, buffer, owner_pid;
    bool operator==(const Substream &) const = default;
};
struct Endpoint {
    unsigned card{}, device{};
    std::string card_id, label;
    std::vector<Substream> substreams;
    std::string id() const;
    bool operator==(const Endpoint &) const = default;
};
struct Hardware {
    bool available{};
    std::string version;
    std::vector<Endpoint> endpoints;
    std::vector<std::string> issues;
    bool operator==(const Hardware &) const = default;
};
struct Graph {
    bool available{};
    std::string version, error;
    std::map<Id, Object> objects;
    Properties clock;
    std::vector<std::string> issues;
};
struct Snapshot {
    std::uint64_t generation{};
    Graph graph;
    Hardware hardware;
};
struct Event {
    std::uint64_t sequence{};
    std::int64_t unix_ms{};
    std::string type, subject, detail;
};
struct Hop {
    Id from{}, to{};
    std::vector<Id> links;
};
struct Path {
    Id stream{};
    std::vector<Id> nodes;
    std::vector<Hop> hops;
    std::string boundary;
    std::optional<std::string> endpoint;
    std::optional<unsigned> subdevice;
    bool active{};
};
struct Finding {
    std::string rule;
    Severity severity{};
    Confidence confidence{};
    std::optional<Id> stream, node;
    std::string description, explanation;
    std::vector<std::string> evidence;
    std::string resolution;
    std::vector<std::vector<Id>> affected_paths{};
    std::optional<std::string> endpoint{};
};
const Endpoint *destination(const Object &, const Hardware &);
std::vector<Path> paths(const Snapshot &);
std::vector<Finding> diagnose(const Snapshot &, const std::vector<Path> &);
} // namespace audioinspector
