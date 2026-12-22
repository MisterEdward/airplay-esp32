#!/bin/sh
# Build and run the host-side unit tests for the pure modules (no ESP-IDF).
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
CC="${CC:-cc}"
FLAGS="-std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined"
$CC $FLAGS -I main -I main/audio -I main/network \
  tests/host/test_core.c \
  main/audio/audio_envelope.c main/network/log_journal.c \
  main/source_volume.c -lm -o "$out/test_core"
"$out/test_core"
$CC $FLAGS -I main/audio tests/host/test_fade_start.c main/audio/audio_envelope.c \
  -lm -o "$out/test_fade_start"
"$out/test_fade_start"
$CC $FLAGS -I main/audio tests/host/test_peq.c main/audio/audio_peq.c -lm \
  -o "$out/test_peq"
"$out/test_peq"
$CC $FLAGS -DCONFIG_FABLE_HIFI -I main/audio tests/host/test_airplay_volume.c \
  -lm -o "$out/test_airplay_volume"
"$out/test_airplay_volume"
$CC $FLAGS -DCONFIG_FABLE_HIFI -I main/audio -I components/audio-resampler \
  tests/host/test_listening.c main/audio/audio_peq.c main/audio/audio_envelope.c \
  -lm -o "$out/test_listening"
"$out/test_listening"
$CC $FLAGS -DCONFIG_FABLE_HIFI -DFABLE_TEST_PHASE -D_DEFAULT_SOURCE -Wno-sign-compare -I components/audio-resampler \
  tests/host/test_resample_hifi.c components/audio-resampler/resampler.c \
  -lm -o "$out/test_resample_hifi"
"$out/test_resample_hifi"
if [ -f tests/host/test_timing.c ]; then
  $CC $FLAGS -I main -I main/audio -I main/network -I tests/host/fakes \
    tests/host/test_timing.c -lm -o "$out/test_timing"
  "$out/test_timing"
fi
$CC $FLAGS -D_DEFAULT_SOURCE -Wno-unused-function -Wno-unused-parameter -I tests/host/fakes_ptp -I main/network \
  tests/host/test_ptp.c -o "$out/test_ptp"
"$out/test_ptp"
$CC $FLAGS -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -I tests/host/fakes_ota -I tests/host/fakes_ptp \
  -I main/network tests/host/test_ota.c -o "$out/test_ota"
"$out/test_ota"
$CC $FLAGS -I tests/host/fakes_reset -I tests/host/fakes_ptp \
  tests/host/test_crash_log.c -o "$out/test_crash_log"
"$out/test_crash_log"
$CC $FLAGS -I main/network tests/host/test_task_cpu.c -o "$out/test_task_cpu"
"$out/test_task_cpu"
$CC $FLAGS -I main/audio tests/host/test_play_request.c -o "$out/test_play_request"
"$out/test_play_request"
$CC $FLAGS -I main/audio tests/host/test_buffered_read.c -o "$out/test_buffered_read"
"$out/test_buffered_read"

$CC $FLAGS -I main/audio tests/host/test_apap.c main/audio/audio_apap.c -o "$out/test_apap"
"$out/test_apap"
$CC $FLAGS -I main/audio -I main/plist -I main/rtsp tests/host/test_apap_time.c \
  main/rtsp/mdc_apap.c main/plist/bplist_parser.c main/plist/bplist_stream_reply.c \
  -o "$out/test_apap_time"
"$out/test_apap_time"
$CC $FLAGS -I main/audio tests/host/test_seek_gate.c -o "$out/test_seek_gate"
$CC $FLAGS -I tests/host/fakes_ptp -I main/audio -I main/plist -I main/network \
  -I tests/host tests/host/test_apap_probe.c main/plist/bplist_builder.c \
  main/plist/bplist_dump.c main/plist/bplist_stream_reply.c \
  main/network/airplay_profile.c main/plist/base64.c \
  -o "$out/test_apap_probe"
$CC $FLAGS -I tests/host/fakes_ptp -I main/audio -I main/plist -I main/network \
  -I tests/host tests/host/test_remote_plist.c main/plist/bplist_builder.c \
  -o "$out/test_remote_plist"
mkdir -p "$out/remote" && "$out/test_remote_plist" "$out/remote" && \
  python3 tests/host/test_remote_plist.py "$out/remote"
$CC $FLAGS -I main/rtsp -I main/plist tests/host/test_mdc_codec.c \
  main/rtsp/mdc_codec.c main/plist/bplist_dump.c -o "$out/test_mdc_codec"
"$out/test_mdc_codec"
$CC $FLAGS -I main/hap tests/host/test_pairings.c main/hap/hap_pairings.c \
  main/hap/tlv8.c -o "$out/test_pairings"
"$out/test_pairings"
"$out/test_apap_probe"
"$out/test_seek_gate"
# Functions of the receiver and the RTSP server, with fakes around them.
python3 tests/host/extract.py main/audio/audio_receiver.c arm_anchor \
  render_arm_anchor anchor_request_t publish_anchor >"$out/anchor.inc"
$CC $FLAGS -I "$out" tests/host/test_anchor_arm.c -o "$out/test_anchor_arm"
"$out/test_anchor_arm"
python3 tests/host/extract.py main/rtsp/rtsp_server.c audio_hold_t \
  client_slot_t >"$out/handover.inc"
python3 tests/host/extract.py main/rtsp/rtsp_server.c find_retiring \
  take_over_audio begin_audio_cleanup >"$out/handover_fn.inc"
$CC $FLAGS -I "$out" tests/host/test_rtsp_handover.c -o "$out/test_rtsp_handover"
"$out/test_rtsp_handover"
{ python3 tests/host/extract.py main/rtsp/rtsp_server.c \
    rtsp_server_wait_for_task_stopped rtsp_server_is_running rtsp_server_start
  python3 tests/host/extract.py main/network/web_server.c resume_airplay
} >"$out/start.inc"
python3 tests/host/extract.py main/network/web_server.c ota_update_handler \
  >"$out/ota_handler.inc"
python3 tests/host/extract.py main/audio/audio_receiver.c \
  audio_receiver_finish_pause >"$out/finish.inc"
{ python3 tests/host/extract.py main/audio/audio_stream.c \
    apply_aac_transient_mute
  python3 tests/host/extract.py main/audio/audio_splice.c audio_splice_fade
  python3 tests/host/extract.py main/audio/audio_stream.c mute_after_break
} >"$out/mute.inc"
{ python3 tests/host/extract.py main/settings.c channel_save_check
  python3 tests/host/extract.py main/audio/audio_peq_store.c persist_check
} >"$out/save.inc"
for test in test_finish_pause test_break_mute test_deferred_save; do
  $CC $FLAGS -I "$out" -I main -I main/audio "tests/host/$test.c" -o "$out/$test"
  "$out/$test"
done
$CC $FLAGS -I "$out" tests/host/test_rtsp_start.c -o "$out/test_rtsp_start"
"$out/test_rtsp_start"
# Engine v2 event snapshots with a fake monotonic clock.
mkdir "$out/freertos"
touch "$out/freertos/portmacro.h" "$out/freertos/semphr.h"
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/network -I main/audio \
  tests/host/test_trace.c main/audio/audio_clock_map.c -o "$out/test_trace"
"$out/test_trace"
touch "$out/freertos/FreeRTOS.h" "$out/freertos/task.h" "$out/esp_log.h"
$CC $FLAGS -I "$out" -I main tests/host/test_persist.c -o "$out/test_persist"
"$out/test_persist"
rm "$out/freertos/FreeRTOS.h" "$out/freertos/task.h" "$out/esp_log.h"
# Real PCM ring with host substitutes for the RTOS and heap headers.
touch "$out/esp_err.h" "$out/esp_log.h" "$out/esp_heap_caps.h" \
  "$out/freertos/FreeRTOS.h" "$out/freertos/task.h"
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio \
  -include stdio.h -include tests/host/fakes_timeline.h \
  -D'ESP_LOGE(tag,...)=((void)(tag),(void)sizeof(printf(__VA_ARGS__)))' \
  tests/host/test_timeline.c main/audio/audio_engine_v2.c main/audio/audio_epoch.c \
  main/audio/audio_scheduler.c main/audio/audio_clock_map.c -lm -o "$out/test_timeline"
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio \
  -include stdio.h -include tests/host/fakes_timeline.h \
  -D'ESP_LOGE(tag,...)=((void)(tag),(void)sizeof(printf(__VA_ARGS__)))' \
  tests/host/test_splice.c main/audio/audio_splice.c \
  main/audio/audio_engine_v2.c main/audio/audio_epoch.c \
  main/audio/audio_scheduler.c main/audio/audio_clock_map.c -lm -o "$out/test_splice"
"$out/test_splice"
# A solo start whose audio arrives seconds after its anchor.
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio \
  -include stdio.h -include tests/host/fakes_timeline.h \
  -D'ESP_LOGE(tag,...)=((void)(tag),(void)sizeof(printf(__VA_ARGS__)))' \
  tests/host/test_late_start.c main/audio/audio_engine_v2.c main/audio/audio_epoch.c \
  main/audio/audio_scheduler.c main/audio/audio_clock_map.c -lm -o "$out/test_late_start"
"$out/test_late_start"
# A seek that clears the clock map during a render.
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio \
  -include stdio.h -include tests/host/fakes_timeline.h \
  -D'ESP_LOGE(tag,...)=((void)(tag),(void)sizeof(printf(__VA_ARGS__)))' \
  tests/host/test_clock_snapshot.c main/audio/audio_epoch.c \
  main/audio/audio_scheduler.c main/audio/audio_clock_map.c -lm \
  -o "$out/test_clock_snapshot"
"$out/test_clock_snapshot"
"$out/test_timeline"
# The actual I2S renderer and EQ against a memory sink. No device I/O.
mkdir "$out/driver"
$CC $FLAGS -Wno-sign-compare -c components/audio-resampler/resampler.c -o "$out/resampler.o"
touch "$out/driver/gpio.h" "$out/driver/i2s_std.h" "$out/esp_attr.h" \
  "$out/esp_check.h" "$out/dac.h" "$out/rtsp_server.h" "$out/led.h" \
  "$out/settings.h" "$out/sdkconfig.h"
for test in test_output_cut test_output_ramp; do
  $CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio -I components/audio-resampler \
    -DCONFIG_AUDIO_PEQ=1 -DCONFIG_OUTPUT_SAMPLE_RATE_HZ=48000 -DCONFIG_RESAMPLER_TAPS=28 \
    -include stdio.h -include tests/host/fakes_timeline.h \
    -D'ESP_LOGE(tag,...)=((void)(tag))' "tests/host/$test.c" \
    main/audio/audio_envelope.c main/audio/audio_peq.c main/audio/audio_resample.c \
    "$out/resampler.o" main/audio/audio_clock_map.c \
    main/audio/audio_scheduler.c main/audio/audio_timeline.c -lm -o "$out/$test"
  "$out/$test"
done
# PTP grandmaster changes with the actual PCM ring and scheduler.
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio -I main/network \
  tests/host/test_handover.c main/audio/audio_clock_map.c -lm -o "$out/test_handover"
"$out/test_handover"
# Recorded iPhone anchors with the real clock map, scheduler and timeline.
$CC $FLAGS -I "$out" -I tests/host/fakes_ptp -I main/audio \
  tests/host/test_resume_history.c main/audio/audio_clock_map.c \
  -o "$out/test_resume_history"
"$out/test_resume_history"
python3 -B tests/host/test_fable.py
python3 -B tests/host/test_firmware_id.py
# Engine v2 scheduler (from upstream, with its own harness).
python3 tests/audio_scheduler/run.py
# SRP pair-setup: needs the software mbedtls bignum from the IDF tree.
MBEDTLS="${MBEDTLS_DIR:-$HOME/.platformio/packages/framework-espidf/components/mbedtls/mbedtls}"
if [ -f "$MBEDTLS/library/bignum.c" ]; then
  for f in bignum bignum_core constant_time platform_util sha512; do
    $CC -std=c11 -O2 -I "$MBEDTLS/include" -I "$MBEDTLS/library" \
      -c "$MBEDTLS/library/$f.c" -o "$out/mbed_$f.o"
  done
  $CC $FLAGS -I tests/host/fakes_srp -I tests/host -I main/hap \
    -I "$MBEDTLS/include" tests/host/test_srp.c main/hap/srp.c \
    "$out"/mbed_*.o -o "$out/test_srp"
  "$out/test_srp"
  mkdir -p "$out/pool/freertos"
  for h in FreeRTOS semphr task; do touch "$out/pool/freertos/$h.h"; done
  for profile in -UCONFIG_FABLE_HIFI -DCONFIG_FABLE_HIFI; do
    $CC $FLAGS "$profile" -I "$out/pool" -I tests/host/fakes_srp -I main/hap \
      -I "$MBEDTLS/include" tests/host/test_srp_pool.c -o "$out/test_srp_pool"
    "$out/test_srp_pool"
  done
else
  echo "test_srp: skipped (no mbedtls at $MBEDTLS)"
fi
# Use the host libsodium, never the SRP test stub. The unchanged legacy raw
# routines in the same translation unit link against the IDF AES source.
if pkg-config --exists libsodium && [ -f "$MBEDTLS/library/aes.c" ]; then
  for f in aes aesce aesni; do
    $CC -std=c11 -O2 -I "$MBEDTLS/include" -I "$MBEDTLS/library" \
      -c "$MBEDTLS/library/$f.c" -o "$out/legacy_$f.o"
  done
  $CC $FLAGS -Wno-unused-parameter $(pkg-config --cflags libsodium) \
    -I main/hap -I "$MBEDTLS/include" -idirafter tests/host/fakes_srp \
    tests/host/test_pair_verify.c main/hap/hap_crypto.c main/hap/hap_pair_verify.c \
    main/hap/hap_pairings.c main/hap/tlv8.c "$out"/legacy_*.o "$out/mbed_platform_util.o" \
    "$out/mbed_constant_time.o" $(pkg-config --libs libsodium) -o "$out/test_verify"
  "$out/test_verify"
else
  echo "test_verify: skipped (needs host libsodium via pkg-config and IDF mbedtls)"
fi
# MediaRemote wire format, session claims and routing with recorded channels.
mkdir -p "$out/mrp/freertos"
for header in esp_err esp_log esp_heap_caps esp_random freertos/FreeRTOS freertos/semphr; do
  touch "$out/mrp/$header.h"
done
cat >"$out/mrp/audio_stream.h" <<'STUB'
#include <stdbool.h>
typedef int audio_stream_type_t;
static inline bool audio_stream_uses_buffer(audio_stream_type_t type) {
  return type == 103;
}
STUB
for test in relay_plist rtsp_claim rtsp_relay; do
  source=""
  if [ "$test" != relay_plist ]; then source="main/rtsp/$test.c"; fi
  if [ "$test" = rtsp_relay ]; then source="$source main/rtsp/mrp_codec.c"; fi
  $CC $FLAGS -I "$out/mrp" -I main/rtsp -I main/plist -I main/hap \
    -include tests/host/fakes_relay.h "tests/host/test_$test.c" $source \
    main/plist/bplist_parser.c main/plist/bplist_builder.c -o "$out/$test"
done
python3 tests/host/test_rtsp_claim.py "$out/rtsp_claim"
"$out/rtsp_relay" >"$out/relay.log" || { cat "$out/relay.log"; exit 1; }
grep '^PASS' "$out/relay.log"
python3 tests/host/test_relay_plist.py "$out/relay_plist"

# Malformed plists against every reader reachable before pairing.
$CC $FLAGS -I main/plist -I tests/host tests/host/test_bplist_fuzz.c \
  main/plist/bplist_parser.c -o "$out/test_bplist_fuzz"
"$out/test_bplist_fuzz"

$CC $FLAGS -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -pthread -I tests/host/fakes_send \
  -I main/rtsp tests/host/test_rtsp_send.c main/rtsp/rtsp_send.c \
  -o "$out/test_rtsp_send"
"$out/test_rtsp_send"

$CC $FLAGS -I main/rtsp tests/host/test_rtsp_progress.c -o "$out/test_rtsp_progress"
"$out/test_rtsp_progress"
$CC $FLAGS -I main/rtsp tests/host/test_mrp_codec.c main/rtsp/mrp_codec.c \
  -o "$out/test_mrp_codec"
"$out/test_mrp_codec" >"$out/frames.bin"
echo "PASS: local MRP frames, truncation, commands and large artwork"

# Compile the production fallback against a simulated controller and sender.
cp main/rtsp/mrp_local.c "$out/mrp/"
for header in mrp_local device_status esp_timer mdns_airplay plist rtsp_relay rtsp_remote rtsp_server settings; do
  touch "$out/mrp/$header.h"
done
$CC $FLAGS -I "$out/mrp" -I main/rtsp tests/host/test_mrp_local.c \
  main/rtsp/mrp_codec.c -o "$out/test_mrp_local"
"$out/test_mrp_local"
