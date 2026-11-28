#include <algorithm>
#include <audioinspector/report.hpp>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <nlohmann/json.hpp>
#include <system_error>
#include <unistd.h>

namespace ai = audioinspector;
using Json = nlohmann::json;
namespace {
volatile sig_atomic_t interrupted = 0;
void on_signal(int sig) { interrupted = sig; }
constexpr std::string_view usage = R"(audio-inspector 0.1.0
Usage: audio-inspector COMMAND [OPTIONS]

  status       Show subsystem availability and live clock settings
  devices      List ALSA playback endpoints, substreams and PipeWire devices
  streams      List application playback streams and negotiated formats
  graph        Show PipeWire clients, devices, nodes, ports and directed links
  path         Follow stream links to their observable destinations
  check        Explain diagnostic findings and supporting observations
  monitor      Follow graph and hardware changes until interrupted
  probe        Inspect constraints on one explicitly selected ALSA PCM
  report       Export a system, hardware, signal-path and diagnostic report

  --json                  Structured snapshot (all commands except monitor)
  --jsonl                 One event per line (monitor)
  --stream ID             Filter streams, path or check by PipeWire node ID
  --application NAME      Filter streams, path or check by application substring
  --device hw:C,D         Filter devices, path, check or select a PCM for probe
  --severity LEVEL        Filter check by info, warning or error
  --output FILE           Write report JSON to FILE using an atomic replacement
  --anonymize             Remove identifying labels and free-form properties
  --version, --help

Ordinary inspection is passive. Probe opens only the selected PCM in nonblocking
mode to query constraints. No command writes audio samples or restarts services.
)";
struct Options {
    std::string command = "status", file;
    ai::Filter filter;
    bool json{}, jsonl{}, anon{};
};
Options parse(int argc, char **argv) {
    Options o;
    if (argc > 1)
        o.command = argv[1];
    constexpr std::string_view commands[] = {"status", "devices", "streams", "graph", "path",
                                             "check",  "monitor", "report",  "probe"};
    if (std::find(std::begin(commands), std::end(commands), o.command) == std::end(commands))
        throw std::invalid_argument("Unknown command: " + o.command);
    auto allowed = [&](std::string_view flag, std::initializer_list<std::string_view> list) {
        if (std::find(list.begin(), list.end(), o.command) == list.end())
            throw std::invalid_argument(std::string(flag) + " is unavailable for " + o.command);
    };
    for (int i = 2; i < argc; ++i) {
        std::string key = argv[i];
        auto arg = [&]() -> std::string {
            if (++i == argc || !*argv[i] || std::string_view(argv[i]).starts_with("--"))
                throw std::invalid_argument("Missing value for " + key);
            return argv[i];
        };
        if (key == "--json")
            o.json = true;
        else if (key == "--jsonl") {
            allowed(key, {"monitor"});
            o.jsonl = true;
        } else if (key == "--anonymize")
            o.anon = true;
        else if (key == "--stream") {
            allowed(key, {"streams", "path", "check"});
            o.filter.stream = ai::number<ai::Id>(arg());
            if (!o.filter.stream)
                throw std::invalid_argument("Expected numeric stream ID");
        } else if (key == "--application") {
            allowed(key, {"streams", "path", "check"});
            o.filter.application = arg();
        } else if (key == "--device") {
            allowed(key, {"devices", "path", "check", "probe"});
            o.filter.device = arg();
        } else if (key == "--severity") {
            allowed(key, {"check"});
            auto level = arg();
            for (auto s : {ai::Severity::info, ai::Severity::warning, ai::Severity::error})
                if (ai::name(s) == level)
                    o.filter.severity = s;
            if (!o.filter.severity)
                throw std::invalid_argument("Invalid severity");
        } else if (key == "--output") {
            allowed(key, {"report"});
            o.file = arg();
            o.json = true;
        } else
            throw std::invalid_argument("Unknown option: " + key);
    }
    if (o.command == "monitor" && o.json)
        throw std::invalid_argument("Use --jsonl for monitor");
    return o;
}
std::pair<unsigned, unsigned> address(std::string_view v) {
    if (v.starts_with("hw:")) {
        v.remove_prefix(3);
        auto comma = v.find(',');
        if (comma != v.npos) {
            auto card = ai::number<unsigned>(v.substr(0, comma)),
                 device = ai::number<unsigned>(v.substr(comma + 1));
            if (card && device)
                return {*card, *device};
        }
    }
    throw std::invalid_argument("Expected --device hw:C,D with numeric card and device");
}
void save(const std::string &path, const std::string &bytes) {
    std::string tmp = path + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "Create report");
    size_t pos = 0;
    int error = 0;
    while (pos < bytes.size()) {
        auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            error = n < 0 ? errno : EIO;
            break;
        }
        pos += static_cast<size_t>(n);
    }
    if (!error && fsync(fd) < 0)
        error = errno;
    if (close(fd) < 0 && !error)
        error = errno;
    if (!error && rename(tmp.c_str(), path.c_str()) < 0)
        error = errno;
    if (error) {
        unlink(tmp.c_str());
        throw std::system_error(error, std::generic_category(), "Write report");
    }
}
std::string dump(const Json &j, int indent) {
    return j.dump(indent, ' ', false, Json::error_handler_t::replace) + "\n";
}
int execute(const Options &o) {
    bool colour = isatty(STDOUT_FILENO) && !getenv("NO_COLOR") &&
                  (!getenv("TERM") || std::string_view(getenv("TERM")) != "dumb");
    auto emit = [&](const Json &j) {
        auto bytes = o.json || o.jsonl ? dump(j, o.jsonl ? -1 : 2) : ai::render_text(j, colour);
        if (o.file.empty()) {
            std::cout << bytes;
            if (!std::cout)
                throw std::runtime_error("Output write failed");
        } else
            save(o.file, bytes);
    };
    if (!o.filter.device.empty() || o.command == "probe") {
        auto [card, device] = address(o.filter.device);
        if (o.command == "probe") {
            auto p = ai::probe(card, device);
            emit(ai::probe_record(p));
            return p.error.empty() ? 0 : 3;
        }
    }
    ai::Inspector inspector(o.command == "monitor");
    if (!inspector.wait_ready(std::chrono::seconds(6))) {
        std::cerr << "Audio discovery timed out\n";
        return 3;
    }
    if (o.command == "monitor") {
        uint64_t sequence = 0;
        while (!interrupted) {
            auto batch = inspector.events_after(sequence, std::chrono::seconds(1));
            if (batch.overrun && !batch.events.empty()) {
                auto marker = batch.events.front();
                marker.sequence--;
                marker.type = "history.overrun";
                marker.subject = "monitor";
                marker.detail.clear();
                emit(ai::event_record(marker, o.anon));
            }
            for (const auto &event : batch.events) {
                emit(ai::event_record(event, o.anon));
                sequence = event.sequence;
            }
            std::cout.flush();
        }
        return 128 + interrupted;
    }
    auto s = inspector.snapshot();
    emit(ai::report(s, o.command, o.filter, o.anon));
    bool needs_graph =
        o.command == "streams" || o.command == "graph" || o.command == "path" || o.command == "check";
    return (needs_graph ? s.graph.available : s.graph.available || s.hardware.available) ? 0 : 3;
}
} // namespace
int main(int argc, char **argv) {
    if (argc > 1 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "help")) {
        std::cout << usage;
        return 0;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--version") {
        std::cout << "audio-inspector 0.1.0\n";
        return 0;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    try {
        auto code = execute(parse(argc, argv));
        return interrupted ? 128 + interrupted : code;
    } catch (const std::invalid_argument &e) {
        std::cerr << e.what() << "\nSee audio-inspector --help\n";
        return 2;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
