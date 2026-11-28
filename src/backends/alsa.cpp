#include "backend.hpp"
#include <algorithm>
#include <fstream>
#include <sstream>
#ifdef HAS_ALSA
#include <alsa/asoundlib.h>
#endif

namespace audioinspector {
namespace fs = std::filesystem;
namespace {
std::string trim(std::string s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    return a == s.npos ? "" : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}
Properties fields(std::istream &file) {
    Properties values;
    for (std::string line; std::getline(file, line);) {
        auto colon = line.find(':');
        if (colon != line.npos)
            values[trim(line.substr(0, colon))] = trim(line.substr(colon + 1));
        else if (line == "closed")
            values["state"] = line;
    }
    return values;
}
std::optional<unsigned> index_of(const fs::path &path, std::string_view prefix,
                                 std::string_view suffix = {}) {
    std::string name = path.filename();
    std::string_view s(name);
    if (!s.starts_with(prefix) || !s.ends_with(suffix) || s.size() <= prefix.size() + suffix.size())
        return {};
    return number<unsigned>(s.substr(prefix.size(), s.size() - prefix.size() - suffix.size()));
}
std::vector<fs::path> entries(const fs::path &directory, Hardware &h) {
    std::error_code ec;
    std::vector<fs::path> result;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec))
        result.push_back(it->path());
    if (ec)
        h.issues.push_back(directory.filename().string() + ": " + ec.message());
    return result;
}
Substream read_sub(const fs::path &path, unsigned index, Hardware &h) {
    Substream sub;
    sub.index = index;
    std::ifstream hw(path / "hw_params"), status(path / "status");
    if (!hw || !status)
        h.issues.push_back(path.parent_path().parent_path().filename().string() + "/" +
                           path.parent_path().filename().string() + "/" + path.filename().string() +
                           ": PCM parameters or status inaccessible");
    auto params = fields(hw);
    auto state = fields(status);
    sub.state = state["state"];
    sub.owner_pid = number<unsigned>(state["owner_pid"]);
    sub.format.encoding = params["format"];
    auto rate = params["rate"];
    sub.format.rate = number<unsigned>(rate.substr(0, rate.find(' ')));
    sub.format.channels = number<unsigned>(params["channels"]);
    sub.period = number<unsigned>(params["period_size"]);
    sub.buffer = number<unsigned>(params["buffer_size"]);
#ifdef HAS_ALSA
    if (!sub.format.encoding.empty()) {
        auto format = snd_pcm_format_value(sub.format.encoding.c_str());
        int width = snd_pcm_format_physical_width(format);
        if (width > 0)
            sub.format.container_bits = width;
    }
#endif
    return sub;
}
} // namespace
Hardware read_proc(const fs::path &root) {
    Hardware h;
    std::error_code ec;
    h.available = fs::is_directory(root, ec);
    for (const auto &cardpath : entries(root, h))
        if (auto card = index_of(cardpath, "card")) {
            std::string card_id;
            std::getline(std::ifstream(cardpath / "id"), card_id);
            for (const auto &pcmpath : entries(cardpath, h))
                if (auto dev = index_of(pcmpath, "pcm", "p")) {
                    std::ifstream info(pcmpath / "info");
                    auto data = fields(info);
                    Endpoint ep{
                        *card, *dev, card_id, data["name"].empty() ? data["id"] : data["name"], {}};
                    for (const auto &subpath : entries(pcmpath, h))
                        if (auto index = index_of(subpath, "sub"))
                            ep.substreams.push_back(read_sub(subpath, *index, h));
                    std::sort(ep.substreams.begin(), ep.substreams.end(),
                              [](const auto &a, const auto &b) { return a.index < b.index; });
                    h.endpoints.push_back(std::move(ep));
                }
        }
    std::sort(h.endpoints.begin(), h.endpoints.end(), [](const auto &a, const auto &b) {
        return std::tie(a.card, a.device) < std::tie(b.card, b.device);
    });
    return h;
}

Hardware inspect_hardware() {
#ifdef HAS_ALSA
    auto h = read_proc("/proc/asound");
    h.version = snd_asoundlib_version();
    int card = -1;
    for (int ret; (ret = snd_card_next(&card)) >= 0 && card >= 0;) {
        const std::string hw = "hw:" + std::to_string(card);
        snd_ctl_t *ctl{};
        ret = snd_ctl_open(&ctl, hw.c_str(), SND_CTL_READONLY | SND_CTL_NONBLOCK);
        if (ret < 0) {
            h.issues.push_back(hw + ": " + snd_strerror(ret));
            continue;
        }
        std::unique_ptr<snd_ctl_t, decltype(&snd_ctl_close)> guard(ctl, snd_ctl_close);
        h.available = true;
        snd_pcm_info_t *info;
        snd_pcm_info_alloca(&info);
        int dev = -1;
        while (snd_ctl_pcm_next_device(ctl, &dev) >= 0 && dev >= 0) {
            snd_pcm_info_set_device(info, dev);
            snd_pcm_info_set_subdevice(info, 0);
            snd_pcm_info_set_stream(info, SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl, info) < 0)
                continue;
            auto it = std::find_if(h.endpoints.begin(), h.endpoints.end(), [&](const auto &e) {
                return e.card == static_cast<unsigned>(card) && e.device == static_cast<unsigned>(dev);
            });
            if (it == h.endpoints.end())
                h.endpoints.push_back({static_cast<unsigned>(card),
                                       static_cast<unsigned>(dev),
                                       {},
                                       snd_pcm_info_get_name(info),
                                       {}});
        }
    }
    return h;
#else
    Hardware h;
    h.issues = {"ALSA backend disabled at build time"};
    return h;
#endif
}

Probe probe(unsigned card, unsigned device) {
    Probe result;
    result.endpoint = "hw:" + std::to_string(card) + "," + std::to_string(device);
#ifdef HAS_ALSA
    snd_pcm_t *pcm{};
    int ret = snd_pcm_open(&pcm, result.endpoint.c_str(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    if (ret < 0) {
        result.error = snd_strerror(ret);
        return result;
    }
    std::unique_ptr<snd_pcm_t, decltype(&snd_pcm_close)> guard(pcm, snd_pcm_close);
    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    if ((ret = snd_pcm_hw_params_any(pcm, params)) < 0) {
        result.error = snd_strerror(ret);
        return result;
    }
    for (unsigned r : {8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200, 96000, 176400,
                       192000, 352800, 384000, 705600, 768000})
        if (snd_pcm_hw_params_test_rate(pcm, params, r, 0) == 0)
            result.tested_rates.push_back(r);
    for (int i = 0; i <= SND_PCM_FORMAT_LAST; ++i) {
        auto f = static_cast<snd_pcm_format_t>(i);
        auto label = snd_pcm_format_name(f);
        if (label && snd_pcm_hw_params_test_format(pcm, params, f) == 0)
            result.formats.emplace_back(label);
    }
    unsigned count{};
    if (snd_pcm_hw_params_get_channels_min(params, &count) == 0)
        result.min_channels = count;
    if (snd_pcm_hw_params_get_channels_max(params, &count) == 0)
        result.max_channels = count;
#else
    result.error = "ALSA backend disabled at build time";
#endif
    return result;
}
} // namespace audioinspector
