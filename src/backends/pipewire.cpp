#include "backend.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <poll.h>
#ifdef HAS_PIPEWIRE
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/debug/types.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/type-info.h>
#include <spa/param/props.h>
#include <spa/utils/result.h>
#endif

namespace audioinspector {
namespace {
using namespace std::chrono;
bool stopping(int fd, int timeout) {
    pollfd p{fd, POLLIN, 0};
    int result;
    do {
        result = poll(&p, 1, timeout);
    } while (result < 0 && errno == EINTR);
    return result != 0;
}
#ifdef HAS_PIPEWIRE
Properties properties(const spa_dict *dict) {
    // Exclude arbitrary client environment, paths, serials and metadata blobs.
    Properties p;
    if (dict)
        for (auto key : {"object.serial",     "media.class",
                         "media.role",        "media.category",
                         "media.name",        "application.name",
                         "node.name",         "node.description",
                         "node.nick",         "node.virtual",
                         "node.latency",      "node.rate",
                         "factory.name",      "device.id",
                         "device.name",       "device.description",
                         "device.api",        "client.id",
                         "port.name",         "port.direction",
                         "port.monitor",      "node.id",
                         "audio.channel",     "api.alsa.pcm.stream",
                         "api.alsa.pcm.card", "api.alsa.pcm.device",
                         "alsa.card",         "alsa.device",
                         "alsa.subdevice",    "alsa.resolution_bits",
                         "api.bluez5.codec",  "api.bluez5.profile",
                         "link.input.node",   "link.output.node",
                         "link.input.port",   "link.output.port"})
            if (auto v = spa_dict_lookup(dict, key))
                p.emplace(key, v);
    return p;
}
std::string type_label(const spa_type_info *table, uint32_t id) {
    auto s = spa_debug_type_find_short_name(table, id);
    return s ? s : "";
}
Format read_format(const spa_pod *pod) {
    Format f;
    uint32_t type{}, sub{};
    if (!pod || spa_format_parse(pod, &type, &sub) < 0 || type != SPA_MEDIA_TYPE_audio)
        return f;
    if (sub == SPA_MEDIA_SUBTYPE_raw || sub == SPA_MEDIA_SUBTYPE_dsp) {
        spa_audio_info_raw raw{};
        if (spa_format_audio_raw_parse(pod, &raw) < 0)
            return f;
        if (raw.format)
            f.encoding = type_label(spa_type_audio_format, raw.format);
        if (raw.rate)
            f.rate = raw.rate;
        if (raw.channels)
            f.channels = raw.channels;
        if (!(raw.flags & SPA_AUDIO_FLAG_UNPOSITIONED) && raw.channels <= SPA_AUDIO_MAX_CHANNELS)
            for (unsigned i = 0; i < raw.channels; ++i)
                f.positions.push_back(type_label(spa_type_audio_channel, raw.position[i]));
        // SPA names distinguish packed S24 from S24_32. Float container width
        // does not describe the effective precision of the source material.
        for (auto [prefix, bits] : {std::pair{"S24_32", 32},
                                    {"U24_32", 32},
                                    {"S32", 32},
                                    {"U32", 32},
                                    {"F32", 32},
                                    {"S24", 24},
                                    {"U24", 24},
                                    {"S16", 16},
                                    {"U16", 16},
                                    {"F64", 64},
                                    {"S8", 8},
                                    {"U8", 8}})
            if (f.encoding.starts_with(prefix)) {
                f.container_bits = bits;
                break;
            }
    } else
        f.encoding = type_label(spa_type_media_subtype, sub);
    return f;
}
void read_gain(Gain &gain, const spa_pod *pod) {
    if (!pod || !spa_pod_is_object(pod))
        return;
    const spa_pod_prop *prop;
    SPA_POD_OBJECT_FOREACH(reinterpret_cast<const spa_pod_object *>(pod), prop) {
        const auto *val = &prop->value;
        bool b{};
        float v{};
        switch (prop->key) {
        case SPA_PROP_mute:
            if (spa_pod_get_bool(val, &b) == 0)
                gain.mute = b;
            break;
        case SPA_PROP_softMute:
            if (spa_pod_get_bool(val, &b) == 0)
                gain.soft_mute = b;
            break;
        case SPA_PROP_volume:
            if (spa_pod_get_float(val, &v) == 0)
                gain.volume = v;
            break;
        case SPA_PROP_channelVolumes:
        case SPA_PROP_softVolumes: {
            std::array<float, SPA_AUDIO_MAX_CHANNELS> values{};
            auto n = spa_pod_copy_array(val, SPA_TYPE_Float, values.data(), values.size());
            auto &levels = prop->key == SPA_PROP_softVolumes ? gain.software : gain.channels;
            levels.assign(values.begin(), values.begin() + n);
            break;
        }
        default:
            break;
        }
    }
}
struct Session;
struct Binding {
    Session &session;
    Id id;
    pw_proxy *proxy;
    spa_hook listener{};
    Properties registry_props;
    std::map<uint32_t, int> pending, flags;
    Binding(Session &s, Id i, void *p, const spa_dict *props)
        : session(s), id(i), proxy(static_cast<pw_proxy *>(p)), registry_props(properties(props)) {}
    ~Binding() {
        spa_hook_remove(&listener);
        pw_proxy_destroy(proxy);
    }
    Object &object();
    void update(const spa_dict *props) {
        auto all = properties(props);
        all.insert(registry_props.begin(), registry_props.end());
        object().props = std::move(all);
    }
    void parameters(const spa_param_info *, unsigned);
};
struct Session {
    const Receiver &sink;
    pw_main_loop *mainloop{pw_main_loop_new(nullptr)};
    pw_loop *loop{mainloop ? pw_main_loop_get_loop(mainloop) : nullptr};
    pw_context *context{};
    pw_core *core{};
    pw_registry *registry{};
    spa_source *wake{};
    spa_hook core_listener{}, registry_listener{};
    Graph graph;
    std::map<Id, std::unique_ptr<Binding>> bindings;
    std::optional<Id> settings;
    int fence{}, request{};
    bool waiting{}, needs_sync{}, dirty{}, stopped{};
    explicit Session(const Receiver &r) : sink(r) {}
    ~Session() {
        bindings.clear();
        if (registry) {
            spa_hook_remove(&registry_listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy *>(registry));
        }
        if (core) {
            spa_hook_remove(&core_listener);
            pw_core_disconnect(core);
        }
        if (context)
            pw_context_destroy(context);
        if (wake)
            pw_loop_destroy_source(loop, wake);
        if (mainloop)
            pw_main_loop_destroy(mainloop);
    }
    void sync() {
        needs_sync = true;
        dirty = true;
    }
    void flush_sync() {
        if (!needs_sync)
            return;
        fence = pw_core_sync(core, PW_ID_CORE, fence);
        if (fence < 0)
            graph.error = "PipeWire synchronization failed";
        waiting = true;
        needs_sync = false;
    }
    void issue(std::string msg) {
        if (graph.issues.size() < 64 &&
            std::find(graph.issues.begin(), graph.issues.end(), msg) == graph.issues.end())
            graph.issues.push_back(std::move(msg));
        dirty = true;
    }
    void global(Id, uint32_t, const char *, uint32_t, const spa_dict *);
    bool run();
};
Object &Binding::object() {
    session.dirty = true;
    return session.graph.objects.at(id);
}
void Binding::parameters(const spa_param_info *params, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        const auto &p = params[i];
        if (p.id != SPA_PARAM_Format && p.id != SPA_PARAM_Props)
            continue;
        if (auto old = flags.find(p.id); old != flags.end() && old->second == static_cast<int>(p.flags))
            continue;
        flags[p.id] = p.flags;
        pending.erase(p.id);
        if (p.id == SPA_PARAM_Format)
            object().format = {};
        else
            object().gain = {};
        if (!(p.flags & SPA_PARAM_INFO_READ))
            continue;
        auto seq = ++session.request;
        int res = object().kind == Kind::node ? pw_node_enum_params(reinterpret_cast<pw_node *>(proxy),
                                                                    seq, p.id, 0, UINT32_MAX, nullptr)
                                              : pw_port_enum_params(reinterpret_cast<pw_port *>(proxy),
                                                                    seq, p.id, 0, UINT32_MAX, nullptr);
        if (res < 0)
            session.issue("Parameter enumeration failed on object " + std::to_string(id));
        else {
            pending[p.id] = SPA_RESULT_IS_ASYNC(res) ? res : seq;
            session.sync();
        }
    }
}
void param(void *data, int seq, uint32_t id, uint32_t, uint32_t, const spa_pod *value) {
    auto &b = *static_cast<Binding *>(data);
    auto it = b.pending.find(id);
    if (it == b.pending.end() || it->second != seq)
        return;
    if (id == SPA_PARAM_Format)
        b.object().format = read_format(value);
    if (id == SPA_PARAM_Props)
        read_gain(b.object().gain, value);
}
const pw_node_events node_events = [] {
    pw_node_events e{};
    e.version = PW_VERSION_NODE_EVENTS;
    e.info = [](void *d, const pw_node_info *i) {
        auto &b = *static_cast<Binding *>(d);
        if (i->change_mask & PW_NODE_CHANGE_MASK_STATE)
            b.object().state = pw_node_state_as_string(i->state);
        if (i->change_mask & PW_NODE_CHANGE_MASK_PROPS)
            b.update(i->props);
        if (i->change_mask & PW_NODE_CHANGE_MASK_PARAMS)
            b.parameters(i->params, i->n_params);
    };
    e.param = param;
    return e;
}();
const pw_port_events port_events = [] {
    pw_port_events e{};
    e.version = PW_VERSION_PORT_EVENTS;
    e.info = [](void *d, const pw_port_info *i) {
        auto &b = *static_cast<Binding *>(d);
        if (i->change_mask & PW_PORT_CHANGE_MASK_PROPS)
            b.update(i->props);
        b.object().props["port.direction"] = i->direction == PW_DIRECTION_OUTPUT ? "out" : "in";
        if (i->change_mask & PW_PORT_CHANGE_MASK_PARAMS)
            b.parameters(i->params, i->n_params);
    };
    e.param = param;
    return e;
}();
const pw_link_events link_events = [] {
    pw_link_events e{};
    e.version = PW_VERSION_LINK_EVENTS;
    e.info = [](void *d, const pw_link_info *i) {
        auto &o = static_cast<Binding *>(d)->object();
        o.edge = Edge{i->output_node_id, i->output_port_id, i->input_node_id, i->input_port_id};
        if (i->change_mask & PW_LINK_CHANGE_MASK_STATE)
            o.state = pw_link_state_as_string(i->state);
        if (i->change_mask & PW_LINK_CHANGE_MASK_FORMAT)
            o.format = read_format(i->format);
    };
    return e;
}();
const pw_client_events client_events = [] {
    pw_client_events e{};
    e.version = PW_VERSION_CLIENT_EVENTS;
    e.info = [](void *d, const pw_client_info *i) {
        if (i->change_mask & PW_CLIENT_CHANGE_MASK_PROPS)
            static_cast<Binding *>(d)->update(i->props);
    };
    return e;
}();
const pw_device_events device_events = [] {
    pw_device_events e{};
    e.version = PW_VERSION_DEVICE_EVENTS;
    e.info = [](void *d, const pw_device_info *i) {
        if (i->change_mask & PW_DEVICE_CHANGE_MASK_PROPS)
            static_cast<Binding *>(d)->update(i->props);
    };
    return e;
}();
const pw_metadata_events metadata_events{
    PW_VERSION_METADATA_EVENTS,
    [](void *d, uint32_t subject, const char *key, const char *, const char *value) {
        auto &s = static_cast<Binding *>(d)->session;
        if (subject != PW_ID_CORE)
            return 0;
        if (!key)
            s.graph.clock.clear();
        else if (!std::string_view(key).starts_with("clock."))
            return 0;
        else if (value)
            s.graph.clock[key] = value;
        else
            s.graph.clock.erase(key);
        s.dirty = true;
        return 0;
    }};
void Session::global(Id id, uint32_t permissions, const char *type, uint32_t advertised,
                     const spa_dict *props) {
    const std::string_view t(type);
    std::optional<Kind> kind;
    uint32_t version{};
    if (t == PW_TYPE_INTERFACE_Node) {
        kind = Kind::node;
        version = PW_VERSION_NODE;
    } else if (t == PW_TYPE_INTERFACE_Port) {
        kind = Kind::port;
        version = PW_VERSION_PORT;
    } else if (t == PW_TYPE_INTERFACE_Link) {
        kind = Kind::link;
        version = PW_VERSION_LINK;
    } else if (t == PW_TYPE_INTERFACE_Client) {
        kind = Kind::client;
        version = PW_VERSION_CLIENT;
    } else if (t == PW_TYPE_INTERFACE_Device) {
        kind = Kind::device;
        version = PW_VERSION_DEVICE;
    } else if (t == PW_TYPE_INTERFACE_Metadata && props) {
        auto label = spa_dict_lookup(props, "metadata.name");
        if (!label || strcmp(label, "settings") != 0)
            return;
        settings = id;
        version = PW_VERSION_METADATA;
    } else
        return;
    if (kind) {
        Object o;
        o.id = id;
        o.kind = *kind;
        o.props = properties(props);
        graph.objects[id] = std::move(o);
    }
    dirty = true;
    if (!(permissions & PW_PERM_R)) {
        issue("Object " + std::to_string(id) + " lacks read permission");
        return;
    }
    void *proxy = pw_registry_bind(registry, id, type, std::min(advertised, version), 0);
    if (!proxy) {
        issue("Cannot bind object " + std::to_string(id));
        return;
    }
    auto &b = bindings[id];
    b = std::make_unique<Binding>(*this, id, proxy, props);
    if (!kind)
        pw_metadata_add_listener(static_cast<pw_metadata *>(proxy), &b->listener, &metadata_events,
                                 b.get());
    else
        switch (*kind) {
        case Kind::node:
            pw_node_add_listener(static_cast<pw_node *>(proxy), &b->listener, &node_events, b.get());
            break;
        case Kind::port:
            pw_port_add_listener(static_cast<pw_port *>(proxy), &b->listener, &port_events, b.get());
            break;
        case Kind::link:
            pw_link_add_listener(static_cast<pw_link *>(proxy), &b->listener, &link_events, b.get());
            break;
        case Kind::client:
            pw_client_add_listener(static_cast<pw_client *>(proxy), &b->listener, &client_events,
                                   b.get());
            break;
        case Kind::device:
            pw_device_add_listener(static_cast<pw_device *>(proxy), &b->listener, &device_events,
                                   b.get());
            break;
        }
    sync();
}
const pw_registry_events registry_events{
    PW_VERSION_REGISTRY_EVENTS,
    [](void *d, Id id, uint32_t perm, const char *type, uint32_t ver, const spa_dict *props) {
        static_cast<Session *>(d)->global(id, perm, type, ver, props);
    },
    [](void *d, Id id) {
        auto &s = *static_cast<Session *>(d);
        s.bindings.erase(id);
        s.graph.objects.erase(id);
        if (s.settings == id) {
            s.settings.reset();
            s.graph.clock.clear();
        }
        s.dirty = true;
    }};
const pw_core_events core_events = [] {
    pw_core_events e{};
    e.version = PW_VERSION_CORE_EVENTS;
    e.info = [](void *d, const pw_core_info *i) {
        auto &s = *static_cast<Session *>(d);
        s.graph.version = i->version ? i->version : "";
        s.dirty = true;
    };
    e.done = [](void *d, Id id, int seq) {
        auto &s = *static_cast<Session *>(d);
        if (id == PW_ID_CORE && seq == s.fence)
            s.waiting = false;
    };
    e.error = [](void *d, Id id, int, int res, const char *msg) {
        auto &s = *static_cast<Session *>(d);
        // A failed bind can arrive on the core when a short-lived global disappears.
        if (id == PW_ID_CORE && (res == -EPIPE || res == -ECONNRESET || res == -ENOTCONN))
            s.graph.error = msg ? msg : "PipeWire disconnected";
        else
            s.issue("PipeWire object request failed: " + std::string(strerror(-res)));
    };
    return e;
}();
bool Session::run() {
    if (loop) {
        wake = pw_loop_add_io(
            loop, sink.stop_fd, SPA_IO_IN, false,
            [](void *d, int, uint32_t) { static_cast<Session *>(d)->stopped = true; }, this);
        context = pw_context_new(loop, nullptr, 0);
    }
    if (context && wake)
        core = pw_context_connect(context, nullptr, 0);
    if (core) {
        pw_core_add_listener(core, &core_listener, &core_events, this);
        registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    }
    if (!registry) {
        graph.error = "Cannot connect to PipeWire: " + std::string(strerror(errno));
        return false;
    }
    pw_registry_add_listener(registry, &registry_listener, &registry_events, this);
    sync();
    flush_sync();
    auto next_hw = steady_clock::now() + seconds(3);
    auto deadline = steady_clock::now() + seconds(4);
    pw_loop_enter(loop);
    while (!stopped && graph.error.empty()) {
        int timeout = -1;
        if (!graph.available || sink.monitor) {
            auto until = graph.available ? next_hw : std::min(deadline, next_hw);
            timeout = static_cast<int>(
                std::max<int64_t>(0, duration_cast<milliseconds>(until - steady_clock::now()).count()));
        }
        auto result = pw_loop_iterate(loop, timeout);
        if (result < 0 && result != -EINTR)
            graph.error = strerror(-result);
        flush_sync();
        if (!waiting && dirty && graph.error.empty()) {
            graph.available = true;
            sink.graph(graph);
            dirty = false;
        }
        auto now = steady_clock::now();
        if (!graph.available && now >= deadline)
            graph.error = "PipeWire discovery timed out";
        if (now >= next_hw) {
            if (sink.monitor)
                sink.refresh_hardware();
            next_hw = now + seconds(3);
        }
    }
    pw_loop_leave(loop);
    return stopped;
}
#endif
} // namespace
void inspect_pipewire(const Receiver &sink) {
#ifdef HAS_PIPEWIRE
    struct Runtime {
        Runtime() { pw_init(nullptr, nullptr); }
        ~Runtime() { pw_deinit(); }
    };
    static Runtime runtime;
    do {
        Graph lost;
        {
            Session session(sink);
            if (session.run())
                return;
            lost.error = session.graph.error;
        }
        sink.graph(lost);
        if (!sink.monitor || stopping(sink.stop_fd, 1500))
            return;
        sink.refresh_hardware();
    } while (true);
#else
    Graph graph;
    graph.error = "PipeWire backend disabled at build time";
    sink.graph(graph);
    while (sink.monitor && !stopping(sink.stop_fd, 3000))
        sink.refresh_hardware();
#endif
}
} // namespace audioinspector
