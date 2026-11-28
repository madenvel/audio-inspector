#include "../backends/backend.hpp"
#include <audioinspector/inspector.hpp>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <sys/eventfd.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace audioinspector {
struct Inspector::Impl {
    mutable std::mutex lock;
    mutable std::condition_variable changed;
    Snapshot state;
    std::deque<Event> history;
    uint64_t sequence{};
    bool ready{}, monitoring;
    struct Wake {
        int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        Wake() {
            if (fd < 0)
                throw std::system_error(errno, std::generic_category(), "eventfd");
        }
        ~Wake() { close(fd); }
    } wake;
    std::thread worker;
    explicit Impl(bool monitor) : monitoring(monitor), worker([this] { run(); }) {}
    ~Impl() {
        eventfd_t one = 1;
        while (eventfd_write(wake.fd, one) < 0 && errno == EINTR) {
        }
        worker.join();
    }
    void record(std::string type, std::string subject, std::string detail = {}) {
        using namespace std::chrono;
        if (history.size() == 256)
            history.pop_front();
        history.push_back({++sequence,
                           duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count(),
                           std::move(type), std::move(subject), std::move(detail)});
    }
    void hardware() {
        auto h = inspect_hardware();
        std::scoped_lock guard(lock);
        if (state.hardware != h) {
            if (ready) {
                for (const auto &ep : h.endpoints) {
                    const Endpoint *old = nullptr;
                    for (const auto &e : state.hardware.endpoints)
                        if (e.id() == ep.id())
                            old = &e;
                    if (!old || *old != ep)
                        record(old ? "pcm.changed" : "pcm.added", ep.id());
                }
                for (const auto &old : state.hardware.endpoints) {
                    bool exists = false;
                    for (const auto &e : h.endpoints)
                        if (e.id() == old.id())
                            exists = true;
                    if (!exists)
                        record("pcm.removed", old.id());
                }
            }
            state.hardware = std::move(h);
            ++state.generation;
            changed.notify_all();
        }
    }
    void publish(const Graph &graph) {
        std::scoped_lock guard(lock);
        const auto &old = state.graph;
        if (!ready || old.available != graph.available || old.error != graph.error)
            record(graph.available ? "pipewire.connected" : "pipewire.unavailable", "pipewire",
                   graph.error);
        else if (old.available && graph.available) {
            for (const auto &[id, o] : graph.objects) {
                auto it = old.objects.find(id);
                auto subject = std::string(name(o.kind)) + " " + std::to_string(id);
                if (it == old.objects.end()) {
                    record("object.added", subject, o.label());
                    continue;
                }
                const auto &was = it->second;
                if (was == o)
                    continue;
                if (was.prop("object.serial") != o.prop("object.serial") || was.kind != o.kind) {
                    record("object.removed", std::string(name(was.kind)) + " " + std::to_string(id),
                           was.label());
                    record("object.added", subject, o.label());
                    continue;
                }
                if (was.state != o.state)
                    record("state.changed", subject, o.state);
                if (was.format != o.format)
                    record("format.changed", subject, o.format.encoding);
                if (was.gain != o.gain)
                    record("gain.changed", subject);
                if (was.edge != o.edge)
                    record("route.changed", subject);
                if (was.props != o.props)
                    record("properties.changed", subject);
            }
            for (const auto &[id, o] : old.objects)
                if (!graph.objects.contains(id))
                    record("object.removed", std::string(name(o.kind)) + " " + std::to_string(id),
                           o.label());
            if (old.clock != graph.clock)
                record("clock.changed", "settings");
        }
        state.graph = graph;
        ++state.generation;
        ready = true;
        changed.notify_all();
    }
    void run() {
        try {
            hardware();
            inspect_pipewire(
                {wake.fd, monitoring, [this](const Graph &g) { publish(g); }, [this] { hardware(); }});
        } catch (const std::exception &e) {
            Graph failure;
            failure.error = e.what();
            publish(failure);
        }
    }
};
Inspector::Inspector(bool monitor) : impl_(std::make_unique<Impl>(monitor)) {}
Inspector::~Inspector() = default;
Snapshot Inspector::snapshot() const {
    std::scoped_lock guard(impl_->lock);
    return impl_->state;
}
bool Inspector::wait_ready(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(impl_->lock);
    return impl_->changed.wait_for(lock, timeout, [&] { return impl_->ready; });
}
Inspector::Batch Inspector::events_after(uint64_t seq, std::chrono::milliseconds timeout) const {
    std::unique_lock lock(impl_->lock);
    impl_->changed.wait_for(lock, timeout, [&] { return impl_->sequence > seq; });
    Batch b;
    if (!impl_->history.empty())
        b.overrun = seq < impl_->history.front().sequence - 1;
    for (const auto &event : impl_->history)
        if (event.sequence > seq)
            b.events.push_back(event);
    return b;
}
} // namespace audioinspector
