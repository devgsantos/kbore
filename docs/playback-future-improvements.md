# Playback: known issues and future improvements (Switch)

These are minor issues seen in Switch logs after the stream startup and seek work on the
`feat/switch-stream-startup` branch. None of them blocks playback. They are listed by priority.

## 1. Short hitches while a VOD seek finishes

**Symptom.** While a VOD seek is in progress, some frames take 130–170 ms to process instead of
the usual ~1 ms. On screen this looks like a small stutter until the video resumes. The normal
budget is about 16 ms per frame.

Source: the `[KBORE][PERF]` lines in `kbore-stdout.log`, from a test with 10 consecutive seeks.

```
seek requested position=1056619 ...
seek retargeted position=2405951 ...
seek ready position=2405951 ...
[KBORE][PERF] frames=180 work_ms avg=30.8 p50=1 p95=141 max=167 over_budget=46
```

**Facts.**
- The network part of the seek is no longer the cause. The reader thread runs `av_seek_frame`,
  and the log shows it completing in 0–1 ms (`seek done in 0 ms`).
- The player does not wait for packets during a seek: `setPacketWaitMs(0)`.

**Candidates.** None of these are confirmed.
- `decodeNextHardwareFrame(*demuxer_, seeking_ ? 600 : 80)` passes a larger budget while
  seeking. Once packets arrive, it may block while it decodes the GOP up to the first frame.
- `decoder_.flushForSeek()` and `releaseImportedFrames()` run on every seek request, including
  each retarget while the bar is dragged (one every 120 ms).
- Repeated SDL video suspend/resume and font reloads appear around each seek in the log, because
  the overlay is redrawn.

**How to investigate.** Time each step inside `NativeHwPlayerBackend::update()` while
`seeking_` is true: decode, flush and overlay. Log only the steps that take more than 50 ms.

## 2. The video takes a few seconds to return after a seek

**Symptom.** After a seek, the video can take several seconds to resume.

**Cause.** The data for the new position has to arrive. Downloads during the test ran at
1.2–3 Mbps (`[READER] download ... kbps`). This is the network, not the player.

**Possible improvements.**
- Show a "loading" indicator on the progress bar while `seekStatus() == 1` or while no frame has
  been shown yet.
- Show the target position right away. `positionMs()` already returns it.
- Use a larger first HTTP read after the seek, or a parallel connection. This needs care: in
  earlier tests, extra network threads and connections on the Switch starved the stream's own
  connections.

## 3. A long frame when a stream opens

**Symptom.** One `[KBORE][PERF]` line had `max=5481` ms just before the first seek of the
session, which is probably while the stream was opening.

**To check.** Confirm whether part of `finishOpen()` still blocks the main thread, such as
`find_stream_info` (guard of 8 s) or the decoder and renderer setup. If it does, move it to the
open thread or show a progress screen.

## 4. "Dynamic streaming" (ABR) is not yet validated in the field

The quality switch logic, `updateAdaptiveStreaming()` and `swapToSwitchDemuxer()`, has never
been seen to run. No `[ABR]` lines have appeared in the logs because the option was off during
tests.

**To check.**
- Turn the option on and test a live HLS channel that has several qualities.
- Check that the log shows the switch decision and `now playing Xp (swap took N ms)`.
- Check that the pause during the swap is short.

## 5. The local network drops UDP DNS and first SYN packets

**Symptom.** On the test Wi-Fi network, 60–90% of UDP DNS packets are lost, and first SYN
packets are dropped. Viaja26 is also slow to accept TCP connections.

**Current mitigations.** These are already in place.
- DNS over TCP with a cache (`native_dns_resolver.cpp`).
- Parallel connection attempts through `ff_connect_parallel`, because the resolver returns the
  same IP three times.

**Not a code issue.** Restarting the modem or mesh, or using 5 GHz or a cable, should help.
Keep this in mind before blaming the Switch for slow stream openings.
