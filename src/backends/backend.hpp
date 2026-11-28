#pragma once
#include <audioinspector/inspector.hpp>
#include <filesystem>
#include <functional>

namespace audioinspector {
Hardware inspect_hardware();
Hardware read_proc(const std::filesystem::path &root);
struct Receiver {
    int stop_fd;
    bool monitor;
    std::function<void(const Graph &)> graph;
    std::function<void()> refresh_hardware;
};
void inspect_pipewire(const Receiver &);
} // namespace audioinspector
