#!/usr/bin/env bash
# The private daemon has only a dummy driver and null nodes. No hardware modules or session manager.
set -eu
cli=$1
config=$(cd "$(dirname "$0")" && pwd)/private.conf
run=$(mktemp -d)
export XDG_RUNTIME_DIR="$run" PIPEWIRE_RUNTIME_DIR="$run" XDG_CONFIG_HOME="$run/config" PIPEWIRE_REMOTE=inspector-test
unset PIPEWIRE_CONFIG_DIR PIPEWIRE_CONFIG_NAME PIPEWIRE_PROPS
daemon= monitor=
cleanup() {
    for p in "$monitor" "$daemon"; do
        if [[ -n $p ]]; then kill "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; fi
    done
    rm -rf "$run"
}
trap cleanup EXIT
start_server() {
    pipewire -c "$config" >"$run/server.log" 2>&1 &
    daemon=$!
    for ((i=0;i<100;i++)); do [[ ! -S $run/inspector-test ]] || return 0; sleep .05; done
    cat "$run/server.log"; return 1
}
wait_event() {
    for ((i=0;i<150;i++)); do
        if jq -es --arg e "$1" --argjson n "${2:-1}" 'map(select(.event==$e))|length >= $n' "$run/events" >/dev/null; then return; fi
        sleep .05
    done
    cat "$run/events"; return 1
}
"$cli" monitor --jsonl >"$run/events" &
monitor=$!
wait_event pipewire.unavailable
start_server
wait_event pipewire.connected
pw-cli create-node adapter '{ factory.name = support.null-audio-sink node.name = FixtureSource media.class = Stream/Output/Audio audio.position = [ FL FR ] object.linger = true adapter.auto-port-config = { mode = dsp monitor = true position = preserve } }'
pw-cli create-node adapter '{ factory.name = support.null-audio-sink node.name = FixtureSink media.class = Audio/Sink audio.position = [ FL FR ] object.linger = true adapter.auto-port-config = { mode = dsp monitor = false position = preserve } }'
pw-link FixtureSource:monitor_FL FixtureSink:playback_FL
pw-link FixtureSource:monitor_FR FixtureSink:playback_FR
"$cli" path --json >"$run/path"
jq -e '.capabilities.pipewire and any(.paths[]; .stages[0].label=="FixtureSource" and .stages[1].label=="FixtureSink" and (.hops[0].links|length)==2)' "$run/path"
id=$(jq -er '.paths[0].stages[1].id' "$run/path")
pw-cli set-param "$id" Props '{ mute: true }'
wait_event gain.changed
"$cli" path --json | jq -e 'any(.paths[].stages[]; .label=="FixtureSink" and .gain.mute==true)'
pw-metadata -n settings 0 clock.force-quantum 256
wait_event clock.changed
"$cli" status --json | jq -e '.clock["clock.force-quantum"]=="256"'
pw-cli destroy "$id"
wait_event object.removed
"$cli" path --json | jq -e 'any(.paths[]; .boundary=="unconnected")'
# Short-lived registry clients are normal during parameter changes.
jq -es 'map(select(.event=="pipewire.unavailable"))|length==1' "$run/events"
kill "$daemon"; wait "$daemon" || true; daemon=
wait_event pipewire.unavailable 2
start_server
wait_event pipewire.connected 2
"$cli" path --json | jq -e '.capabilities.pipewire and .paths==[]'
kill -INT "$monitor"
code=0; wait "$monitor" || code=$?; monitor=
[[ $code == 130 ]]
