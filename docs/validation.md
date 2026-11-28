# Validation of the first CLI milestone

## Live observations

On a Fedora 45 x86-64 workstation, the CLI followed an existing playback stream over its two active channel links to the speaker adapter and PCM hw:0,0, substream 0. Both the report and an independent read of the kernel files showed S32_LE at 48,000 Hz, two channels, a period of 1,024 frames and a buffer of 32,768 frames. The application stream negotiated F32LE. The sink exposed effective channel volumes below unity and software channel volumes at unity. The check made no software attenuation finding. A syscall trace of a complete report showed one exec (the CLI) and zero opens of /dev/snd/pcm*.

The private-server integration test builds a separate null-node graph, adds stereo links, removes the destination, stops and restarts the test daemon, and checks recovery and removal of stale objects. Default unit tests use files in the repository. The application does not create a stream during inspection.

Native release and private-server tests passed on Fedora 45 and Debian 12 x86-64. Debian 12 testing used PipeWire 0.3.65 headers, GCC 12 for the release build and Clang for a separate ASan/UBSan build. Additional checks exercised a library-only build, a build with both backends disabled, schema validation of all seven snapshot views with and without anonymisation, and linking an external CMake consumer against the installation.

## Local resource measurement

Measured with a stripped Release build on an Intel Core Ultra 9 185H, Fedora 45, kernel 7.3.4, GCC 16.2.1, PipeWire server/library 1.6.11, PipeWire headers 1.6.12, ALSA 1.2.16.1 and nlohmann/json 3.12. The graph included 12 nodes, 29 ports, 2 links, 19 clients and 51 registry devices, including non-audio objects. One stereo playback stream was running and five ALSA playback endpoints were visible.

| Metric | Measurement |
| --- | ---: |
| Stripped CLI, excluding shared libraries | 581,616 bytes |
| Warm-cache status snapshot, median of 20 process executions | 6.62 ms |
| Warm-cache status snapshot, nearest-rank p95 | 8.21 ms |
| Monitor RSS after 30 seconds | 9,792 KiB |
| Monitor PSS after 30 seconds | 2,853 KiB |
| Monitor CPU during 30 seconds of stable routing | 0 scheduler ticks at 100 Hz |

Startup includes process creation, native discovery and serialization of status JSON to /dev/null. RSS and PSS came from /proc/PID/smaps_rollup. CPU time is the change in user and system ticks in /proc/PID/stat. A zero-tick difference is below this measurement's resolution. The ongoing stream kept the graph running while routing was stable. Memory varies with platform, loaded shared libraries and graph complexity. Raspberry Pi and GUI measurements are pending.
