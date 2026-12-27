USB Audio Class 2 Driver

## Testing USB completion order and missed packets

From a Visual Studio developer command prompt in this directory, run the following without installing the driver or connecting a device:

```cmd
cl /nologo /W4 /WX /EHsc tests\IsoCompletionQueueTests.cpp && IsoCompletionQueueTests.exe
```

The test checks that a late transfer doesn't change the order of the next USB requests or move their timestamps backward. It also covers completions during startup and inside a send, plus recovery when the mixer misses part of a packet or several trips around the USB ring.

Each input request uses separate parts of its existing allocation for the next USB write, the latest completion, and the samples the mixer is still copying. To check this on a device, record continuous analog noise with KS and ASIO together. Delay an ASIO callback longer than the queued USB time. After aligning the two recordings, check that both clients got the same samples and that no stretch of non-silent input repeats exactly one trip around the ring later.

Trace `FLAG_STREAM` (0x20) at the verbose level. Windows gets the start time of the last completed capture packet from `GetCapturePacket` and its end time from `AcxRtStreamNotifyPacketComplete`. A `Capture packet` boundary inside a USB transfer should fall between the previous and current USB completion times, never in the future. Include a stereo stream whose packet ends partway through a USB packet.

For playback, Windows can reuse the packet when the mixer has read its last channel. Check that each `Render packet` position advances by one whole WaveRT packet. Its end time should be close to, and no later than, the trace event's performance counter value. Repeat with different USB queue depths. This is the time the driver finished reading the Windows buffer, not the time the sound left the speakers.

The driver reports an ASIO overload when audio packets fail, need replacement, or pass their deadline in the ring. Hosts must opt in with `future(kAsioCanReportOverload, nullptr)` to receive `kAsioOverload`.

The USB controller can read an output packet before it reports the whole transfer complete. If the mixer starts writing after that packet's full time slot has passed, the driver reports an estimated underrun. It uses the last output completion and the endpoint's packet interval, and never estimates beyond one transfer. Only confirmed losses change the byte counts. A long completion interval or low output lead alone is a timing warning, not an overload.

When the mixer sees a new output completion, it measures how much audio was already queued before it refills the ring. A partly written packet doesn't count. The statistics count each observation below the minimum and show the last shortfall in USB frames. To avoid repeating the same warning thousands of times a second, the `Low output lead` trace shows only new lows for that stream.

## Checking ASIO startup during Windows playback

Set the ASIO buffer size to 32 frames, then close the ASIO host. On a duplex interface, play continuous noise in Windows shared mode and record the loopback. Check for short repeats of the previous USB buffer before starting ASIO. Windows playback needs enough output queued even if capture starts before the driver finishes filling the first buffers.

Repeat at 64 and 128 frames. With 1 ms USB transfers, the duplex mixer can use completed input right away when both pipes have completed the same amount of USB time. Check that a delayed wake doesn't leave less audio queued for the rest of the stream. Compare the recording itself, not just the USB completion status.

At 32 and 64 frames, start ASIO, call `stop()`, and keep the buffers allocated. Start Windows playback and capture while the ASIO host is stopped. Compare the result with a run that calls `disposeBuffers()` before starting Windows audio. Both recordings should be free of short repeats, and neither should need an ASIO callback. Then start ASIO again and check that both clients continue.

With ASIO at 32 frames, switch from 48 kHz to 44.1 kHz, reopen at 44.1 kHz, and switch back. Repeat the sequence. Some devices send fewer input samples than expected just after a rate change. After the initial fill, the mixer should use the available input without waiting an extra millisecond. Check the first recording at each rate for short gaps, even when all the larger test pulses arrive. Check that playback still waits for the host to release each buffer.

Play a continuous signal in shared mode and record it through a physical loopback. Open and close ASIO at the same sample rate without changing the buffer setting. If the device confirms the sample rate and already uses the ASIO format and bit depth in each direction, the recording should continue without a gap or a change in delay. The `TRACE_MULTICLIENT` log should show that the USB stream kept running. A different sample format or bit depth still requires the driver to stop the stream before changing the USB interfaces.
