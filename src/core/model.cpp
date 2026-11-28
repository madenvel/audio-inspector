#include <audioinspector/model.hpp>

namespace audioinspector {
std::string_view name(Kind k) {
    switch (k) {
    case Kind::client:
        return "client";
    case Kind::device:
        return "device";
    case Kind::node:
        return "node";
    case Kind::port:
        return "port";
    case Kind::link:
        return "link";
    }
    return "unknown";
}
std::string_view name(Confidence c) {
    switch (c) {
    case Confidence::observed:
        return "Observed";
    case Confidence::inferred:
        return "Inferred";
    case Confidence::unknown:
        return "Unknown";
    case Confidence::verified:
        return "Verified";
    }
    return "Unknown";
}
std::string_view name(Severity s) {
    switch (s) {
    case Severity::info:
        return "info";
    case Severity::warning:
        return "warning";
    case Severity::error:
        return "error";
    }
    return "unknown";
}
std::string Object::prop(const std::string &key) const {
    auto it = props.find(key);
    return it == props.end() ? "" : it->second;
}
std::string Object::label() const {
    for (auto key : {"application.name", "node.description", "node.nick", "media.name", "node.name",
                     "device.description", "device.name", "port.name"}) {
        if (auto value = prop(key); !value.empty())
            return value;
    }
    return std::string(name(kind)) + " " + std::to_string(id);
}
bool Object::playback() const {
    return kind == Kind::node && prop("media.class") == "Stream/Output/Audio";
}
std::string Endpoint::id() const { return "hw:" + std::to_string(card) + "," + std::to_string(device); }
const Endpoint *destination(const Object &n, const Hardware &h) {
    if (!n.prop("media.class").starts_with("Audio/Sink") || n.prop("api.alsa.pcm.stream") == "capture")
        return nullptr;
    auto card = number<unsigned>(n.prop("api.alsa.pcm.card"));
    auto alternate_card = number<unsigned>(n.prop("alsa.card"));
    auto device = number<unsigned>(n.prop("api.alsa.pcm.device"));
    auto alternate_device = number<unsigned>(n.prop("alsa.device"));
    if ((card && alternate_card && card != alternate_card) ||
        (device && alternate_device && device != alternate_device))
        return nullptr;
    if (!card)
        card = alternate_card;
    if (!device)
        device = alternate_device;
    for (const auto &ep : h.endpoints)
        if (card == ep.card && device == ep.device)
            return &ep;
    return nullptr;
}
} // namespace audioinspector
