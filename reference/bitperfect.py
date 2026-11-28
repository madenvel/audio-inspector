#!/usr/bin/env python3
"""
bitperfect.py — diagnose (and optionally fix) PipeWire bit-perfect playback.

Commands:
    bitperfect.py            same as 'check'
    bitperfect.py check      audit the running setup; for every link in the
                             chain, report whether it is bit-perfect and where
                             you should expect a discrepancy
    bitperfect.py fix        apply every correction the script can make:
                               * write PipeWire drop-in configs so the graph
                                 clock follows the source sample rate
                               * raise resampler quality to 10 and disable
                                 channel mixing (upmix / LFE / normalisation)
                               * restart the PipeWire user services
                             and print advice for everything it cannot fix
    bitperfect.py fix --set-volume   also raise the default sink to 100% (!!);
                             off by default because it can be dangerously LOUD
    bitperfect.py fix --dedicated-sink
                             also create a dedicated Audio/Sink bound straight
                             to the DAC with resample.disable = true and the
                             widest native format pinned — no resampler in the
                             path at all. You must select it as your output
                             afterwards. Best for a fixed USB DAC.
    bitperfect.py off        remove the drop-in configs and restart PipeWire

Raising the volume to 100% is opt-in (--set-volume) because it can be LOUD.
If you use it, turn your amplifier or headphone gain down first; the script
warns you and shows the previous level.
"""

import argparse
import datetime
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time

# ---------------------------------------------------------------- constants

ASOUND_ROOT = os.environ.get("BITPERFECT_ASOUND_ROOT", "/proc/asound")
PW_DIR = os.path.join(
    os.environ.get("XDG_CONFIG_HOME", os.path.expanduser("~/.config")), "pipewire"
)
MAIN_CONF = os.path.join(PW_DIR, "pipewire.conf.d", "99-bitperfect.conf")
CLIENT_CONF = os.path.join(PW_DIR, "client.conf.d", "99-bitperfect.conf")
PULSE_CONF = os.path.join(PW_DIR, "pipewire-pulse.conf.d", "99-bitperfect.conf")
DEDICATED_SINK_CONF = os.path.join(PW_DIR, "pipewire.conf.d", "50-bitperfect-dac.conf")
SHARED_CONFIGS = (MAIN_CONF, CLIENT_CONF, PULSE_CONF)
ALL_CONFIGS = SHARED_CONFIGS + (DEDICATED_SINK_CONF,)
FALLBACK_RATES = [44100, 48000, 88200, 96000, 176400, 192000]
FALLBACK_BIN_DIRS = ("/usr/bin", "/usr/local/bin", "/bin", "/usr/sbin", "/sbin")
COMMON_AUDIO_RATES = [32000, 44100, 48000, 88200, 96000, 176400, 192000]
# Widest first: sending a source into a wider container is lossless zero-padding,
# but the reverse (a source wider than the sink) truncates — so pin the widest
# the DAC accepts. S24_3LE (packed) and S24_LE (24-in-32) are bit-identical at
# the DAC; the order only trades a little USB bandwidth.
FORMAT_PREFERENCE = ["S32_LE", "S24_3LE", "S24_LE", "S16_LE"]

OK, WARN, FAIL, SKIP, INFO = "PASS", "WARNING", "FAIL", "SKIP", "INFO"
SKIPPED = []

ANSI_RESET = "\033[0m"
LEVEL_COLORS = {
    OK: "\033[32m",    # green
    WARN: "\033[33m",  # yellow
    FAIL: "\033[31m",  # red
    SKIP: "\033[90m",  # gray
}


def color_enabled():
    return (
        sys.stdout.isatty()
        and os.environ.get("NO_COLOR") is None
        and os.environ.get("TERM", "") != "dumb"
    )


def colorize_level(level, text):
    if not color_enabled():
        return text
    color = LEVEL_COLORS.get(level)
    return f"{color}{text}{ANSI_RESET}" if color else text


def report(level, title, detail=""):
    if level == SKIP:
        SKIPPED.append(title)
    label = f"{level:<7}"
    print(f"[{colorize_level(level, label)}] {title}")
    for line in detail.splitlines():
        print(f"        {line}")


# ------------------------------------------------------------ shell helpers

def resolve_executable(name):
    """Resolve an executable path even in reduced-PATH launch contexts."""
    exe = shutil.which(name)
    if exe is not None:
        return exe
    for bin_dir in FALLBACK_BIN_DIRS:
        candidate = os.path.join(bin_dir, name)
        if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return candidate
    return None


def run(cmd, timeout=10):
    """Run a command, return stdout or None if unavailable/failed."""
    exe = resolve_executable(cmd[0])
    if exe is None:
        return None
    resolved_cmd = [exe, *cmd[1:]]
    try:
        p = subprocess.run(
            resolved_cmd, capture_output=True, text=True, timeout=timeout, check=False
        )
        return p.stdout if p.returncode == 0 else None
    except (OSError, subprocess.TimeoutExpired):
        return None


def run_capture(cmd, timeout=10):
    """Run command and always return (returncode, merged_output), or (None, '')."""
    exe = resolve_executable(cmd[0])
    if exe is None:
        return None, ""
    resolved_cmd = [exe, *cmd[1:]]
    try:
        p = subprocess.run(
            resolved_cmd, capture_output=True, text=True, timeout=timeout, check=False
        )
        return p.returncode, (p.stdout or "") + (p.stderr or "")
    except (OSError, subprocess.TimeoutExpired):
        return None, ""


# ---------------------------------------------------------- data collection

def dac_rates():
    """Union of sample rates advertised in /proc/asound stream/codec files."""
    rates = set()

    def parse_rate_values(line):
        # Rate lists are usually on the right side of ':'.
        payload = line.split(":", 1)[1] if ":" in line else line
        return [int(n) for n in re.findall(r"\b\d{4,6}\b", payload)]

    stream_paths = glob.glob(os.path.join(ASOUND_ROOT, "card*", "stream*"))
    for path in stream_paths:
        try:
            text = open(path).read()
        except OSError:
            continue

        for line in text.splitlines():
            if re.match(r"\s*Rates:\s*", line):
                rates.update(parse_rate_values(line))

    codec_paths = glob.glob(os.path.join(ASOUND_ROOT, "card*", "codec#*"))
    for path in codec_paths:
        try:
            text = open(path).read()
        except OSError:
            continue

        for line in text.splitlines():
            if re.match(r"\s*rates\s*\[0x[0-9a-fA-F]+\]\s*:", line):
                rates.update(parse_rate_values(line))

    return sorted(rates)


def playback_pcm_endpoints():
    """Enumerate ALSA playback endpoints from /proc/asound/pcm."""
    pcm_file = os.path.join(ASOUND_ROOT, "pcm")
    try:
        text = open(pcm_file).read()
    except OSError:
        return []

    endpoints = []
    for line in text.splitlines():
        if "playback" not in line.lower():
            continue
        m = re.match(r"^(\d+)-(\d+):\s*([^:]+)\s*:\s*(.*?)\s*:", line)
        if not m:
            continue
        endpoints.append(
            {
                "card": int(m.group(1)),
                "device": int(m.group(2)),
                "id": m.group(3).strip(),
                "name": m.group(4).strip(),
            }
        )
    return endpoints


def parse_rate_payload(payload):
    payload = payload.strip()
    range_m = re.match(r"\[(\d+)\s+(\d+)\]", payload)
    if range_m:
        lo, hi = int(range_m.group(1)), int(range_m.group(2))
        rates = [r for r in COMMON_AUDIO_RATES if lo <= r <= hi]
        return rates, f"{lo}-{hi} Hz (range)"

    nums = [int(n) for n in re.findall(r"\b\d{4,6}\b", payload)]
    nums = sorted(set(nums))
    if nums:
        return nums, ", ".join(map(str, nums)) + " Hz"
    return [], "unknown"


def parse_format_payload(payload):
    """PCM sample formats from an aplay 'FORMAT:' line, e.g. S16_LE S32_LE."""
    return re.findall(r"\b[SU]\d{1,2}_[0-9A-Z_]+\b", payload)


def pick_output_format(formats):
    """Widest linear-PCM format the DAC supports (see FORMAT_PREFERENCE), or None."""
    for fmt in FORMAT_PREFERENCE:
        if fmt in formats:
            return fmt
    return formats[0] if formats else None


def probe_hw_params(dev, timeout=6):
    """Dump a device's ALSA hw params WITHOUT streaming audio to it.

    aplay prints --dump-hw-params (from snd_pcm_hw_params_any) and then goes on
    to *play its input*. Feeding an endless source like /dev/zero makes it push
    silence to the device until the timeout kills it — one full timeout per free
    endpoint (e.g. every HDMI output), which is the multi-second "freeze", and on
    a live DAC it is actually audible. Instead we hand aplay a few KB on stdin:
    it dumps the params, plays the tiny buffer, hits EOF and exits immediately.
    """
    exe = resolve_executable("aplay")
    if exe is None:
        return None, ""
    cmd = [exe, "-D", dev, "--dump-hw-params",
           "-f", "S16_LE", "-c", "2", "-r", "48000", "-q", "-"]
    try:
        p = subprocess.run(cmd, input=b"\x00" * 8192, capture_output=True,
                           timeout=timeout, check=False)
    except (OSError, subprocess.TimeoutExpired):
        return None, ""
    out = (p.stdout or b"") + (p.stderr or b"")
    return p.returncode, out.decode("utf-8", "replace")


def probe_native_playback_rates():
    """Return ALSA playback endpoints with native rates from aplay hw-param probing."""
    endpoints = []
    for ep in playback_pcm_endpoints():
        dev = f"hw:{ep['card']},{ep['device']}"
        rc, out = probe_hw_params(dev)
        if rc is None or not out:
            continue
        m = re.search(r"^RATE:\s*(.+)$", out, flags=re.MULTILINE)
        if not m:
            continue
        rates, rate_text = parse_rate_payload(m.group(1))
        fmt_m = re.search(r"^FORMAT:\s*(.+)$", out, flags=re.MULTILINE)
        formats = parse_format_payload(fmt_m.group(1)) if fmt_m else []
        ep = dict(ep)
        ep.update({"rates": rates, "rate_text": rate_text, "formats": formats})
        endpoints.append(ep)
    return endpoints


def preferred_playback_endpoint(endpoints):
    """Pick the most likely primary output endpoint for fix/check decisions."""
    if not endpoints:
        return None

    def score(ep):
        text = f"{ep.get('id', '')} {ep.get('name', '')}".lower()
        s = 0
        if "analog" in text:
            s += 20
        if "speaker" in text or "headphone" in text:
            s += 10
        if "deepbuffer" in text:
            s -= 15
        if "hdmi" in text or "displayport" in text or "dp" in text:
            s -= 20
        return s

    return max(endpoints, key=score)


def graph_settings():
    """clock.* values from the live pw-metadata settings, or None."""
    out = run(["pw-metadata", "-n", "settings"])
    if out is None:
        return None
    settings = {}
    for key in ("clock.rate", "clock.allowed-rates", "clock.force-rate"):
        m = re.search(rf"key:'{re.escape(key)}'\s+value:'([^']*)'", out)
        if m:
            nums = [int(n) for n in re.findall(r"\d+", m.group(1))]
            settings[key] = nums if "allowed" in key else (nums[0] if nums else None)
    return settings


def pw_graph():
    """Parsed pw-dump JSON, or None."""
    out = run(["pw-dump"], timeout=20)
    if out is None:
        return None
    try:
        return json.loads(out)
    except json.JSONDecodeError:
        return None


def nodes_of(graph, media_class, state=None):
    found = []
    for obj in graph or []:
        info = obj.get("info") or {}
        props = info.get("props") or {}
        if props.get("media.class") != media_class:
            continue
        if state and info.get("state") != state:
            continue
        fmt = ((info.get("params") or {}).get("Format") or [{}])[0]
        found.append(
            {
                "name": props.get("node.name", "?"),
                "app": props.get("application.name")
                or props.get("node.description")
                or props.get("media.name")
                or "?",
                "rate": fmt.get("rate"),
                "state": info.get("state"),
            }
        )
    return found


def default_sink_volume():
    """(volume_float, muted) for the default sink, or None."""
    out = run(["wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"])
    if out is None:
        return None
    m = re.search(r"Volume:\s*([0-9.]+)", out)
    if not m:
        return None
    return float(m.group(1)), "MUTED" in out


def live_hw_params():
    """{path: text} for every currently-open ALSA playback substream."""
    params = {}
    for path in glob.glob(os.path.join(ASOUND_ROOT, "card*", "pcm*p", "sub*", "hw_params")):
        try:
            text = open(path).read().strip()
        except OSError:
            continue
        if text and text != "closed":
            params[path] = text
    return params


# ----------------------------------------------------------------- checks

def check_clock(fixable):
    endpoints = probe_native_playback_rates()
    target = preferred_playback_endpoint(endpoints)

    if endpoints:
        for ep in endpoints:
            name = ep["name"] or ep["id"]
            report(INFO, f"Native ALSA rates for hw:{ep['card']},{ep['device']} ({name}): {ep['rate_text']}")
    else:
        report(WARN, "Could not probe native ALSA playback rates",
               "aplay or /proc/asound/pcm may be unavailable. Falling back to /proc advertisement.")

    dac = target["rates"] if target and target.get("rates") else dac_rates()
    if not dac:
        report(WARN, "Could not determine native playback rates",
               "Using generic fallback rates for graph checks.")
        dac = FALLBACK_RATES

    st = graph_settings()
    if st is None:
        report(SKIP, "pw-metadata not available — cannot read live clock settings")
        return
    allowed = st.get("clock.allowed-rates") or []
    forced = st.get("clock.force-rate")

    if forced:
        report(WARN, f"clock.force-rate is pinned to {forced} Hz",
               "Rate switching is disabled; every other rate gets resampled.")
    if len(allowed) <= 1:
        only = allowed[0] if allowed else st.get("clock.rate", 48000)
        if len(dac) <= 1 and only == dac[0]:
            report(OK, f"Single-rate hardware and graph are both fixed at {only} Hz",
                   "This output path does not support rate switching; this is expected.")
        else:
            report(FAIL, f"Graph clock is fixed at {only} Hz (allowed-rates not set)",
                   f"Expect a discrepancy for everything not at {only} Hz:\n"
                   f"e.g. CD-quality 44.1 kHz music will be resampled to {only} Hz.\n"
                   "Fix: set default.clock.allowed-rates to your hardware-supported rates.")
            fixable.append("clock")
    else:
        missing = [r for r in dac if r not in allowed]
        if missing:
            report(WARN, f"Rate switching on, but DAC rates missing from allowed list: "
                   f"{', '.join(map(str, missing))}",
                   "Sources at those rates will be resampled.")
            fixable.append("clock")
        else:
            report(OK, f"Rate switching enabled for: {', '.join(map(str, allowed))}",
                   "Single streams at these rates pass through without resampling.")


def check_volume(fixable):
    vol = default_sink_volume()
    if vol is None:
        report(SKIP, "Could not read sink volume via wpctl",
               "wpctl may be missing from this process PATH, or get-volume\n"
               "failed (for example, no default audio sink is set).")
        return
    v, muted = vol
    if abs(v - 1.0) > 0.001:
        report(FAIL, f"Default sink volume is {v:.0%}, not 100%",
               "PipeWire processes in float32; any attenuation rewrites every\n"
               "sample, so the DAC never sees the original bits.\n"
               "Expect a discrepancy on ALL playback until volume is 100%.")
        fixable.append("volume")
    else:
        report(OK, "Sink volume is 100% — samples are not attenuated")
    if muted:
        report(INFO, "Sink is currently muted")


def check_filters(advice):
    if run(["pgrep", "-x", "easyeffects"]) is not None:
        report(FAIL, "EasyEffects is running",
               "All audio routed through its DSP chain is modified by design.\n"
               "Expect a discrepancy whenever its virtual sink is in the path.\n"
               "Advice: quit EasyEffects (or enable its global bypass) while\n"
               "doing bit-perfect listening.")
        advice.append("Quit EasyEffects or use its bypass during listening.")


def check_streams(graph, advice):
    if graph is None:
        report(SKIP, "pw-dump not available — cannot inspect live streams")
        return
    streams = nodes_of(graph, "Stream/Output/Audio", state="running")
    sinks = [s for s in nodes_of(graph, "Audio/Sink") if s["rate"]]

    for s in sinks:
        if "bluez" in s["name"]:
            report(FAIL, f"Default output path includes Bluetooth ({s['name']})",
                   "Bluetooth audio is lossy-compressed (SBC/AAC/aptX/LDAC).\n"
                   "Bit-perfect over Bluetooth is not possible; use USB/S-PDIF.")
            advice.append("Bit-perfect is impossible over Bluetooth — use a wired DAC.")

    if len(streams) > 1:
        names = ", ".join(f"{s['app']} @ {s['rate'] or '?'} Hz" for s in streams)
        report(WARN, f"{len(streams)} streams playing simultaneously: {names}",
               "Mixing forces a single graph rate, so at least one stream is\n"
               "being resampled and all are being summed. Expect discrepancies\n"
               "until only one stream plays (notifications count!).")
        advice.append("Play one stream at a time; mute notification sounds.")
    elif len(streams) == 1:
        s = streams[0]
        sink_rate = sinks[0]["rate"] if sinks else None
        if s["rate"] and sink_rate and s["rate"] != sink_rate:
            report(FAIL, f"Live mismatch: {s['app']} plays at {s['rate']} Hz but the "
                   f"device runs at {sink_rate} Hz",
                   "This stream is being resampled RIGHT NOW.")
        elif s["rate"]:
            report(OK, f"Single stream ({s['app']}) at {s['rate']} Hz matches the device")


def check_hardware():
    hw = live_hw_params()
    if not hw:
        report(INFO, "No open ALSA playback stream — play audio and re-run to see\n"
               "what format the DAC is actually receiving.")
        return
    for path, text in hw.items():
        rate = re.search(r"rate:\s*(\d+)", text)
        fmt = re.search(r"format:\s*(\S+)", text)
        detail = f"format={fmt.group(1) if fmt else '?'}  rate={rate.group(1) if rate else '?'} Hz"
        report(INFO, f"Hardware is being fed: {detail}", f"({path})\n"
               "Note: 16-bit sources in an S24/S32 hardware format are still\n"
               "bit-perfect — zero-padding depth is lossless. Only a RATE that\n"
               "differs from the source indicates resampling.")


def check_config_files():
    present = [p for p in ALL_CONFIGS if os.path.exists(p)]
    if present:
        report(INFO, "bitperfect drop-in configs installed:",
               "\n".join(present))
    else:
        report(INFO, "No bitperfect drop-in configs installed (stock configuration)")


def cmd_check(_args):
    print("=== PipeWire bit-perfect audit ===\n")
    fixable, advice = [], []
    graph = pw_graph()
    check_config_files()
    check_clock(fixable)
    check_volume(fixable)
    check_filters(advice)
    check_streams(graph, advice)
    check_hardware()

    print("\n--- summary ---")
    if SKIPPED:
        print(f"Incomplete audit: {len(SKIPPED)} check(s) skipped (missing tools?).")
    if not fixable and not advice:
        if not SKIPPED:
            print("No discrepancies found that this tool can detect. For final proof,")
            print("play a 44.1 kHz file and confirm the hardware rate above reads 44100.")
    else:
        if fixable:
            print("Auto-fixable (run: bitperfect.py fix):", ", ".join(sorted(set(fixable))))
        for a in dict.fromkeys(advice):
            print("Advice:", a)
    return 0


# ------------------------------------------------------------------- fix

def write_configs(rates):
    default_rate = 44100 if 44100 in rates else rates[0]
    stamp = datetime.datetime.now().isoformat(timespec="seconds")
    for p in (MAIN_CONF, CLIENT_CONF, PULSE_CONF):
        os.makedirs(os.path.dirname(p), exist_ok=True)
    allow_switching = len(rates) > 1
    with open(MAIN_CONF, "w") as f:
        body = [
            f"# Generated by bitperfect.py on {stamp} — remove with: bitperfect.py off",
            "context.properties = {",
            f"    default.clock.rate          = {default_rate}",
        ]
        if allow_switching:
            body.append(f"    default.clock.allowed-rates = [ {' '.join(map(str, rates))} ]")
        body.append("}")
        f.write("\n".join(body) + "\n")
    stream = (
        "# Generated by bitperfect.py — remove with: bitperfect.py off\n"
        "stream.properties = {\n"
        "    # Safety net for the rare forced resample (a rate not in\n"
        "    # allowed-rates, or two different-rate streams being mixed).\n"
        "    resample.quality     = 10\n"
        "    # Never touch a stereo->stereo channel map: no upmix, no LFE\n"
        "    # synthesis, no loudness normalisation.\n"
        "    channelmix.normalize = false\n"
        "    channelmix.upmix     = false\n"
        "    channelmix.mix-lfe   = false\n"
        "}\n"
    )
    for p in (CLIENT_CONF, PULSE_CONF):
        with open(p, "w") as f:
            f.write(stream)
    return default_rate, allow_switching


def write_dedicated_sink_config(target, fmt):
    """Write a dedicated Audio/Sink adapter with the resampler removed.

    The shared, auto-created ALSA sink keeps a resampler node in the path and
    only avoids using it when the source rate already matches the graph. This
    node instead sets resample.disable = true: there is physically no rate or
    format conversion between PipeWire and the DAC. The trade-off is that a
    stream at a rate the DAC does not support cannot be converted and will fail
    to link, which is why it is opt-in. Returns (alsa_device, description).
    """
    os.makedirs(os.path.dirname(DEDICATED_SINK_CONF), exist_ok=True)
    stamp = datetime.datetime.now().isoformat(timespec="seconds")
    dev = f"hw:{target['card']},{target['device']}"
    desc = (target.get("name") or target.get("id") or "DAC").strip() or "DAC"
    lines = [
        f"# Generated by bitperfect.py on {stamp} — remove with: bitperfect.py off",
        "# Dedicated bit-perfect sink: no resampler in the path. After the",
        f'# restart, select "{desc} (Bit-Perfect)" as your output device.',
        "context.objects = [",
        "    {",
        "        factory = adapter",
        "        args = {",
        "            factory.name            = api.alsa.pcm.sink",
        '            node.name               = "bitperfect_dac"',
        f'            node.description        = "{desc} (Bit-Perfect)"',
        '            media.class             = "Audio/Sink"',
        f'            api.alsa.path           = "{dev}"',
        "            api.alsa.headroom       = 0",
        "            audio.channels          = 2",
    ]
    if fmt:
        lines.append(f'            audio.format            = "{fmt}"')
    lines += [
        "            node.suspend-on-idle    = false",
        "            priority.driver         = 9000",
        "            priority.session        = 9000",
        "            resample.disable        = true",
        "            monitor.channel-volumes = false",
        "        }",
        "    }",
        "]",
    ]
    with open(DEDICATED_SINK_CONF, "w") as f:
        f.write("\n".join(lines) + "\n")
    return dev, desc


def restart_pipewire():
    ok = run(["systemctl", "--user", "restart",
              "pipewire.service", "pipewire-pulse.service", "wireplumber.service"])
    print("PipeWire services restarted." if ok is not None
          else "Could not restart services — run manually:\n"
               "  systemctl --user restart pipewire pipewire-pulse wireplumber")


def wait_for_default_sink(timeout=5.0, interval=0.25):
    """Poll until the default sink answers wpctl, returning (volume, muted).

    systemctl returns as soon as the daemon is active, but WirePlumber needs a
    moment to (re)create the default sink after a restart; volume reads or sets
    issued in that window fail. Give it up to `timeout` seconds. Returns None if
    the sink never became available (or wpctl is missing).
    """
    deadline = time.monotonic() + timeout
    while True:
        vol = default_sink_volume()
        if vol is not None:
            return vol
        if time.monotonic() >= deadline:
            return None
        time.sleep(interval)


def planned_fix_actions(set_volume, dedicated, rates, source, fmt):
    if len(rates) > 1:
        rate_action = (
            "Set PipeWire allowed-rates to ALSA-supported values from "
            f"{source}: {', '.join(map(str, rates))}"
        )
    else:
        rate_action = (
            "Set PipeWire fixed clock rate to the only ALSA-supported value "
            f"from {source}: {rates[0]}"
        )

    actions = [
        rate_action,
        "Set resampler quality to 10 and disable channel mixing in the "
        "client and pipewire-pulse configs",
    ]
    if dedicated:
        fmt_note = f", format {fmt}" if fmt else ""
        actions.append(
            f"Create a dedicated resample-free Audio/Sink bound to {source}"
            f"{fmt_note} (you select it as output afterwards)"
        )
    actions.append("Restart user services: pipewire, pipewire-pulse, wireplumber")
    if set_volume:
        actions.append("Set default sink volume to 100% via wpctl (--set-volume; LOUD)")
    else:
        actions.append("Leave default sink volume unchanged "
                       "(default; pass --set-volume to raise it to 100%)")
    return actions


def confirm_fix(args, rates, source, fmt):
    actions = planned_fix_actions(args.set_volume, args.dedicated_sink, rates, source, fmt)
    print("Planned changes:")
    for idx, action in enumerate(actions, start=1):
        print(f"  {idx}. {action}")

    if args.yes:
        print("\nAuto-confirmed with --yes. Proceeding.")
        return True

    if not sys.stdin.isatty():
        print("\nNon-interactive session detected. Re-run with --yes to proceed.")
        return False

    answer = input("\nProceed with these changes? [y/N]: ").strip().lower()
    return answer in ("y", "yes")


def cmd_fix(args):
    print("=== Applying bit-perfect fixes ===\n")
    endpoints = probe_native_playback_rates()
    target = preferred_playback_endpoint(endpoints)
    if target and target.get("rates"):
        rates = target["rates"]
        source_name = target["name"] or target["id"]
        source = f"hw:{target['card']},{target['device']} ({source_name})"
    else:
        rates = dac_rates() or FALLBACK_RATES
        source = "fallback rate detection"

    fmt = pick_output_format(target.get("formats") or []) if target else None

    if args.dedicated_sink and not target:
        report(WARN, "Cannot build a dedicated sink — no ALSA endpoint was probed",
               "aplay/proc probing failed; writing shared-sink drop-ins only.")
        args.dedicated_sink = False

    if not confirm_fix(args, rates, source, fmt):
        print("No changes applied.")
        return 1

    print()
    default_rate, allow_switching = write_configs(rates)
    written = list(SHARED_CONFIGS)
    if allow_switching:
        print(f"Wrote drop-ins for rates {rates} from {source} (idle default {default_rate}):")
    else:
        print(f"Wrote drop-ins for fixed native rate {default_rate} from {source}:")

    dedicated_desc = None
    if args.dedicated_sink:
        _, dedicated_desc = write_dedicated_sink_config(target, fmt)
        written.append(DEDICATED_SINK_CONF)

    for p in written:
        print(f"  {p}")
    restart_pipewire()

    if args.dedicated_sink:
        print(f"\nDedicated sink written (format {fmt or 'device default'}).")
        print(f'  Select "{dedicated_desc} (Bit-Perfect)" as your output, e.g.:')
        print("    wpctl status                       # find its node id")
        print("    wpctl set-default <id>             # or pick it in your applet")
        print("  If it does not appear, the stock sink may be holding the device;")
        print("  a re-plug or another restart usually hands it over.")

    # WirePlumber may still be recreating the default sink after the restart.
    vol = wait_for_default_sink()
    if not args.set_volume:
        cur = f" (currently {vol[0]:.0%})" if vol else ""
        print(f"\nVolume left unchanged{cur}. Software attenuation below 100% is not")
        print("bit-perfect: either raise it with --set-volume, or set it to 100%")
        print("yourself and do all volume control on your amp/DAC.")
    else:
        prev = f"{vol[0]:.0%}" if vol else "unknown"
        print("\n" + "!" * 62)
        print("!!  WARNING: raising default sink volume to 100%             !!")
        print(f"!!  Previous level was {prev:<8} — this may be MUCH louder.    !!")
        print("!!  Turn your amplifier / headphone gain DOWN before playing. !!")
        print("!" * 62)
        if run(["wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "1.0"]) is not None:
            print("Sink volume is now 100%. Do all volume control on your amp/DAC.")
        else:
            print("Could not set volume via wpctl (missing or failed) — set it to 100% manually.")

    print("\nThings no script can fix — advice:")
    print("  * Quit EasyEffects / disable filter chains while listening.")
    print("  * Play one stream at a time; a 48 kHz notification during a")
    print("    44.1 kHz album forces resampling and mixing by definition.")
    print("  * Bluetooth output can never be bit-perfect (lossy codecs).")
    print("  * Verify: play music, then run 'bitperfect.py check' and confirm")
    print("    the hardware rate equals the source rate.")
    return 0


def cmd_off(_args):
    removed = False
    for p in ALL_CONFIGS:
        if os.path.exists(p):
            os.remove(p)
            print(f"Removed {p}")
            removed = True
    if removed:
        restart_pipewire()
    else:
        print("No bitperfect drop-ins were installed.")
    print("Note: sink volume is left as-is; adjust it with wpctl if desired.")
    return 0


# ------------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command")
    sub.add_parser("check", help="audit the current setup (default)")
    fix = sub.add_parser("fix", help="apply bit-perfect corrections (drop-in configs)")
    fix.add_argument("--set-volume", action="store_true",
                     help="also raise the default sink to 100%% (off by default; "
                          "can be dangerously LOUD — do volume on your amp/DAC)")
    fix.add_argument("--dedicated-sink", action="store_true",
                     help="also create a dedicated resample-free Audio/Sink bound "
                          "to the DAC (strongest guarantee; select it as output after)")
    fix.add_argument("-y", "--yes", action="store_true",
                     help="apply fixes without interactive confirmation")
    sub.add_parser("off", help="remove drop-in configs and restart PipeWire")
    args = ap.parse_args()

    handlers = {"check": cmd_check, "fix": cmd_fix, "off": cmd_off, None: cmd_check}
    sys.exit(handlers[args.command](args))


if __name__ == "__main__":
    main()