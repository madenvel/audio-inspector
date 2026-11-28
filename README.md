# Linux Audio Inspector

Trace a Linux application's playback stream through PipeWire ports and links to an ALSA playback substream. See the negotiated stream format, active link state, software gain, and the format and buffer sizes the kernel reports for the hardware.

The first release is a C++20 static library and a standalone, headless CLI. Inspection runs as the current user. It reads the existing audio session, performs no telemetry and exits when the command finishes.

## Build

Requires CMake 3.20+, a C++20 compiler, pkg-config and nlohmann/json 3.9+. Native backends use libpipewire-0.3 0.3.65+ and libasound 1.2+. On Debian 12 or Ubuntu 24.04:

```sh
sudo apt install g++ cmake pkg-config libpipewire-0.3-dev libasound2-dev nlohmann-json3-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/audio-inspector path
```

On Fedora, the build packages are `gcc-c++ cmake pkgconf-pkg-config pipewire-devel alsa-lib-devel json-devel`. For a user-local install, run `cmake --install build --prefix "$HOME/.local"`.

Set `BUILD_CLI=OFF` for a library-only build. The `ENABLE_PIPEWIRE` and `ENABLE_ALSA` switches are independent. Missing backend headers produce a configure-time warning and a runtime capability entry. The build and installed CLI are independent of Python and graphical toolkits.

## Inspect a playback problem

Run these commands while the affected stream is playing. PipeWire node IDs belong to the current session.

```sh
audio-inspector streams
audio-inspector path --application Firefox
audio-inspector path --stream 42 --json
audio-inspector devices --device hw:0,0
audio-inspector check --severity warning
audio-inspector monitor --jsonl
audio-inspector report --anonymize --output report.json
```

| Command | Result |
| --- | --- |
| `status` | Subsystem availability, server version, stream and path counts, live clock settings |
| `devices` | PipeWire audio devices and ALSA playback PCMs, including closed substreams |
| `streams` | Playback stream IDs, application labels, states and negotiated formats |
| `graph` | Registry objects, parameter values and link endpoints |
| `path` | A route per observed branch, constituent channel links, hardware parameters and evidence boundary |
| `check` | Findings with stable IDs, confidence, observations and suggested action |
| `monitor` | Committed graph changes, PCM changes and disconnect/reconnect events |
| `probe --device hw:C,D` | Explicit nonblocking query of one playback PCM's hardware constraints |
| `report` | Human-readable report, or a versioned JSON export with `--json` or `--output` |

All snapshot commands accept `--json`. Monitor accepts `--jsonl`. Human diagnostic output uses terminal colour when appropriate and respects `NO_COLOR`. The schema describes all views, probe responses and monitor records. Exit code 0 means inspection completed, including when it returned diagnostic findings. Code 1 means an I/O or internal error, 2 a usage error, and 3 an unavailable required capability or failed probe. Reports and status can succeed with one working backend. PipeWire-specific commands return 3 with a partial document when the server is unavailable. Signals return 128 plus the signal number. [JSON Schema v1](docs/schema/v1.json)

## Reading a path

A stereo route can have one pair of nodes connected by two independent links. Each hop retains its link IDs, port IDs, negotiated link format and state. A route is active when all its nodes are running and each hop has at least one active link with matching port owners and directions. Inspect the other channel links for partial routing. Traversal ends at the hardware adapter, an opaque destination, a missing peer, a cycle, or a traversal limit.

For an ALSA destination the engine matches numeric card and device properties. A substream is associated only with an exact subdevice property or a unique substream on that endpoint. Open PCMs are also listed independently, including PCM playback with no visible PipeWire client. ALSA's owner PID can identify the process holding the PCM. The source and its internal processing can remain unknown.

**Observed** identifies data read from an interface. **Inferred** identifies a conclusion drawn from those observations. **Unknown** marks an unavailable measurement. **Verified** is reserved for controlled measurement. Equal rates and unity software gain cannot establish sample identity. The path assessment distinguishes detected modifications, potential modifications, no detected modifications and insufficient evidence. Sample verification remains unknown in this release.

A lower effective device gain can be hardware-backed. The software attenuation rule uses SPA's explicit software volume and mute properties. Integer widening can preserve every sample. Float-to-integer conversion or reduced integer precision can require quantisation, depending on sample values. Application source precision and downstream DAC processing are beyond the observation boundary.

## Native interfaces and limits

- PipeWire registry and info listeners follow clients, devices, nodes, ports and links. Parameter-change notifications trigger enumeration of current SPA Format and Props. Numbered sync barriers include requests issued while discovering objects. Settings metadata exposes configured graph rates and quantum. An optional profiler subscription is needed for driver cycle timing, DSP load and cumulative XRuns. This release reports sampled ALSA XRUN state.
- ALSA enumeration reads control handles and per-substream procfs. Passive commands never open a playback PCM. The explicit probe queries format and channel constraints and tests a documented selection of common rates. These are independent constraints. A particular rate, channel count and format combination can have further restrictions.
- Live graphs and kernel PCM state come from different interfaces and can change between observations. At each intermediate node the links describe external connectivity. A node's internal port matrix, an application's private loopback or a network connection may be opaque. Internal DSP bypass and content changes require separate evidence.
- The monitor keeps 256 events and reports a history overrun to a lagging reader. It polls hardware state every three seconds and reconnects to a missing PipeWire server with a 1.5-second retry interval. Very short-lived PCM states or objects created and removed between graph commits can escape observation.
- Anonymised reports retain topology, numeric object addresses and audio parameters. They suppress free-form labels, client properties, owner PIDs, serials, host-specific version strings and issue details. Normal reports can include personal information in application and device labels.

The PipeWire registry and sync protocol and the kernel's ALSA procfs documentation describe the underlying interfaces. [PipeWire registry](https://docs.pipewire.org/page_tutorial2.html) · [PipeWire core events](https://docs.pipewire.org/structpw__core__events.html) · [ALSA proc files](https://www.kernel.org/doc/html/latest/sound/designs/procfile.html)

## Library and validation

The public API exposes a value-owned snapshot, bounded event history, graph traversal and diagnostics. `Inspector(true)` enables long-running monitoring. After installation, CMake consumers can use `find_package(AudioInspector CONFIG REQUIRED)` and link `AudioInspector::audioinspector`. Both future graphical frontends can use that API with their own event loops.

The deterministic tests combine a reduced recorded stereo graph, a procfs fixture and synthetic topologies. The opt-in integration test starts a separate PipeWire server in a temporary runtime directory and uses null nodes. It exercises native link discovery, graph changes, removal and reconnection. Enable it with `-DENABLE_LIVE_TESTS=ON` and install PipeWire's command-line tools and jq. Those tools are test-only dependencies. Enable ASan and UBSan with `-DENABLE_SANITIZERS=ON`. [Validation and measurements](docs/validation.md)

## Release scope

The CLI milestone implements inspection, reporting, monitoring and explicit probing. Persistent configuration transactions (`fix`, `restore`), the first GUI, optional profiling, standalone PulseAudio, BlueZ D-Bus, mixer/ELD/USB capability inspection and controlled digital loopback remain follow-up work. Existing Bluetooth nodes and their active codec property can already appear in a PipeWire route. Distribution packages, Flatpak host access and Raspberry Pi resource use require separate validation. [Implementation plan](docs/implementation-plan.md)

The original Python implementation is retained under `reference/` for behavioural comparison. It is excluded from build and installation. MIT licensed. [Original project](https://github.com/madenvel/pipewire-bitperfect) · [License](LICENSE)
