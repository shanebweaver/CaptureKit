# Streaming MP3 recording design

[CaptureKit #4](https://github.com/shanebweaver/CaptureKit/issues/4) supplies the recording dependency of [CaptureTool #354](https://github.com/shanebweaver/CaptureTool/issues/354). Baseline is CaptureKit 2.1.0 at `1e871f3`. This plan covers live recording. CaptureTool owns media import, playback, file conversion and the user preference.

## Releasing the SDK

Both packages use `CaptureKitVersion` in [Directory.Version.props](../Directory.Version.props). Increase this stable three-part version once per release. The application build number is independent.

Pull requests and feature branches only build, test and pack. Each push to `main` runs [the publishing workflow](../.github/workflows/publish.yml). It calls the same CI build and compares the shared version before and after the push. An unchanged or lower version skips publishing.

After a successful build and version increase, the `production` job checks the package IDs, version and source commit in the two manifests. It uses the NuGet trusted publishing policy for `shanebweaver/CaptureKit` and `publish.yml`. It pushes `CaptureKit.Abstractions` first and then `CaptureKit.Windows`. If the second push fails, rerun the failed job from the same run. NuGet skips the already published version. Confirm that both packages are available on NuGet.org before rerunning downstream restores.

## Native writer checkpoint

The internal factory now selects [WindowsMp3SinkWriter](../src/CaptureKit.Windows.Native.Core/WindowsMp3SinkWriter.cpp) when `AudioRecordingConfig.format` requests MP3. WAV remains the default. The public option and additive exports are described below.

- The writer creates one MTA worker and uses the existing Media Foundation lifetime manager. The caller lends one packet until the worker acknowledges it. This keeps memory bounded, propagates errors during capture and lets initialization, callbacks and stop run on different threads.
- [Mp3Encoder](../src/CaptureKit.Windows.Native.Core/Mp3Encoder.cpp) breaks input into blocks of up to 4,096 source frames. A persistent Windows resampler handles conversion, including float and multichannel mixes. A synchronous Windows MP3 encoder produces MPEG frames. The writer checks the actual profile and frame boundaries, then streams to a uniquely named sibling of the destination. Cancellation, initialization failure, a rejected format change or a failed write discards it. Only a successful drain, flush and close allows a rename to the requested path.
- [Writer tests](../tests/CaptureKit.Windows.Native.Tests/Mp3SinkWriterTests.cpp) parse every frame and decode the resulting files. The 24-case PCM16 matrix, eight conversion cases and a one-minute marker test passed on x64. The last test resampled 96 kHz stereo float to 44.1 kHz with silence between start and end tones. The measured span was within 2 ms. A 5.1 fixture puts the only tone in the center channel to detect discarded channels. Injected storage errors covered both writing and draining. Existing targets and files created during recording survived unchanged.
- [Session tests](../tests/CaptureKit.Windows.Native.Tests/RecordedAudioSampleTests.cpp) drive the real writer from a synthetic source, including pause, stop on another thread, source byte equality, format drift, cancellation and disposal. The Release build verified x64 and ARM64 binaries and unchanged exports. The x64 runner reported 207 native and 35 managed passes. Three audio checks returned early because audio was unavailable. The opt-in desktop graphics memory check was disabled.

## Managed and native API checkpoint

The public [recording options](../src/CaptureKit.Abstractions/AudioCaptureOptions.cs) expose `Format` as an init-only property. The four constructor parameters, generated deconstruction and existing session interfaces remain intact. In a compatibility test, one caller compiled against the NuGet.org 2.1.0 binaries produced a finalized WAV with the new native DLL, first using the released managed libraries and then the new managed libraries. The executable was unchanged.

| Call | Contract |
| --- | --- |
| `StartAudioRecording` | Existing 32-byte options. Writes WAV. Managed WAV callers retain custom temporary names. The managed layer rejects a misleading `.mp3` suffix. |
| `StartAudioRecordingV2` | 40 bytes on x64 and ARM64. A 32-bit size at offset 0, a 32-bit format at offset 4 and the original options at offset 8. The only accepted pairs are WAV = 0 with `.wav` and MP3 = 1 with `.mp3`, ignoring case. Managed MP3 uses V2. |
| `CancelAudioRecording` | Detaches the current native session and discards pending MP3 data. WAV keeps its original direct-write cleanup. Only successful Stop publishes MP3. |

The managed session claims the native callback registrations before Start and releases them after cleanup. A second Start cannot detach the first session's callbacks. Failed starts, failed stops and cancellations invalidate prior callback generations.

[Interop tests](../tests/CaptureKit.Windows.Tests/AudioRecordingInteropTests.cs) check both layouts and malformed requests against the actual DLL. [Muted endpoint tests](../tests/CaptureKit.Windows.Tests/AudioRecordingIntegrationTests.cs) passed on Windows x64 with no microphone and desktop sound disabled. They cover the legacy and V2 WAV paths, MP3, pause and resume, callback continuity, opening the completed MP3 with Windows, file collisions, cancellation, disposal and restart. Set `CAPTUREKIT_RUN_AUDIO_INTEGRATION_TESTS=1` before running the Release build to repeat them on a desktop with a working render endpoint.

CaptureTool must supply a **new** MP3 destination. Keep the app's existing empty-file reservation for WAV. For MP3, choose a unique path in the retained directory and leave it absent until the writer commits. On a collision, preserve the competing file. Do not run the app's unconditional path deletion on a failed MP3 start or stop.

Remaining checks include audible microphone and system mixes, device changes, missing codecs, other Windows builds, ARM64 runtime behavior and packaged consumers.

## Compatibility boundary

- Keep the current service, stop result, callback delegate signatures and cleanup ordering. Map unsupported formats or missing codecs to an actionable failure. Never fall back from requested MP3 to WAV. Build both NuGet packages at version 2.2.0. The app must request the released pair together.

## Data path

`CompositeAudioCaptureSource → WindowsAudioCaptureSession → IAudioSinkWriter → owned output`

1. Replace the WAV-specific internal factory and writer interfaces with a format-neutral boundary. Preserve the existing WAV implementation, using HRESULT for finalization. The session owns one writer per start. The factory selects it using immutable configuration before capture starts.
2. The session already serializes writes, rejects format drift and supplies frame positions after successful writes. Preserve that behavior. Both callback types continue to carry the original mixed, muted, volume-adjusted PCM or float data, valid only during the callback. Never send encoded bytes to clients. A successful write accepts an entire aligned input buffer. Report no partial successes. Later finalization can still invalidate the file.
3. MP3 input time comes from the cumulative count of accepted source frames, excluding pauses. Express sample times in 100 ns units by scaling cumulative endpoints using integer quotient and remainder. Subtract endpoints for duration. Do not add wall-clock gaps, round each block separately or rewrite caller timestamps. Converted output uses its own cumulative count at the negotiated rate.
4. Preserve the established mix format through device changes. Convert a replacement device into that format at the source boundary. Fail before accepting incompatible bytes if conversion is impossible. Keep memory bounded to the current source packet, converter output and bounded encoder buffering. Never accumulate a whole recording. Measure callback backpressure and stop latency on long captures.

## Windows encoder

Use Media Foundation with the following fixed profile. Probe the actual installed transform on generated buffers before enabling the public MP3 option.

| Attribute | Rule |
| --- | --- |
| Output | MPEG-1 Layer III at 192,000 bits/s, or 24,000 bytes/s for MF_MT_AUDIO_AVG_BYTES_PER_SECOND |
| Sample rate | Keep 32,000, 44,100 or 48,000 Hz. Convert other rates to 44,100 Hz. |
| Channels | Keep mono or stereo. Downmix larger channel counts to stereo with Windows using the source channel mask. |
| Encoder input | Interleaved signed 16-bit PCM at the output rate and channel count. Convert float, extensible and other supported capture representations before encoding. |

The [Windows MP3 encoder](https://learn.microsoft.com/en-us/windows/win32/medfound/mp3-audio-encoder) requires output negotiation first. Select an exact enumerated type when available, otherwise negotiate as described below. Then set the PCM16 input type. Use the [Windows audio resampler](https://learn.microsoft.com/en-us/windows/win32/medfound/audioresampler) where input conversion is required. Preserve converter state across packets and pauses. Validate block alignment and reject ambiguous channel layouts.

Drive a synchronous Windows MP3 encoder transform directly. Feed each converted packet through `ProcessInput`, then pull available output with `ProcessOutput`. If the transform cannot accept input yet, consume its output and retry the same packet. Honor the transform's output buffer allocation rules. Stream each returned block of MPEG audio into the owned staging file with checked writes. MP3 frame boundaries can span output blocks. Keep only enough data for validation of the next frame. Fail on truncated output, unexpected rate, channel count or bitrate, or a nonempty recording with zero complete frames. Fail preparation when the exact profile is unavailable. No external codec, quality control, temporary WAV or post-stop full-file conversion.

Use a balanced Media Foundation lifetime covering all transforms, byte streams and worker calls. Initialize COM on owned worker threads. Respect existing apartments. Release COM objects before the final MF shutdown. Keep the capture thread independent of UI dispatch and never call MF startup or shutdown from a Media Foundation work queue.

## Encoder feasibility on Windows x64

An isolated test on Windows build 26340 used the **MP3 Encoder ACM Wrapper MFT**. [Output type enumeration](https://learn.microsoft.com/en-us/windows/win32/api/mfidl/nf-mfidl-mftranscodegetaudiooutputavailabletypes) offered 192 kbps stereo at all three rates. The highest listed mono bitrate was 128 kbps. A hand-built mono type failed with `MF_E_INVALIDMEDIATYPE`. Copying all attributes from the matching 128 kbps mono type into a fresh media type and changing only `MF_MT_AUDIO_AVG_BYTES_PER_SECOND` to 24,000 worked. Prefer an exact match first, and test this alternate negotiation on other supported systems. Validate the actual bitstream since an accepted media type alone cannot prove the bitrate.

### Reproduction and stop criteria

1. Generate interleaved PCM16 at each supported rate in mono and stereo. Use a 440 Hz sine at amplitude 8,000 for one second plus 73 PCM frames, in alternating 479 and 997 frame packets. Compute each sample's duration by subtracting cumulative timestamps. Feed the MP3 sink writer and call synchronous `Finalize`.
2. Skip the ID3 tag, parse every MPEG header and verify frame sizes through EOF. Reopen using a separate Media Foundation source reader, verify PCM16 rate and channels, then count decoded frames and locate the first and last samples above 3,000 in absolute value. The table applies to both channel counts. The occupied span is a diagnostic estimate sensitive to threshold and phase.

| Rate | Source frames | MPEG frames at 192 kbps | Decoded PCM frames | First to last above threshold, zero-based |
| --- | ---: | ---: | ---: | ---: |
| 32 kHz | 32,073 | 26 | 29,424 | 678–29,423 |
| 44.1 kHz | 44,173 | 37 | 42,096 | 680–42,095 |
| 48 kHz | 48,073 | 40 | 45,552 | 680–45,551 |

3. Repeat with 10 ms and ten seconds plus 73 frames. All six 10 ms cases produced only a 431-byte tag despite successful finalization. The source reader rejected them with `0xC00D36C4`. The ten-second files lost the end of the tone too. This occurs in the MPEG frame counts before decoding.
4. As a diagnostic, send 4,608 additional zero frames at the encoder input. All 18 cases decoded and the span of the tone was within nine frames of the input. The extra silence extended the files. A 10 ms input produced 72–108 ms of MPEG frames.

### Selected path after testing

Running the synchronous transform directly and explicitly draining it restored the tail without adding any silence to the input. The test wrote raw MPEG audio, then checked headers and reopened each file using a separate source reader. Four lengths (10 ms, 3,457 PCM frames, one second plus 73 frames, ten seconds plus 73 frames) at the six rate and channel combinations produced **24 decodable files**. Every frame matched the requested 192 kbps profile. For each 10 ms input the encoder produced both MPEG frames during drain. Across the matrix the tone's measured span was within 12 PCM frames of the source length. Codec delay and padding still affect file duration.

Use the direct transform for the streaming writer. The [MP3 media sink](https://learn.microsoft.com/en-us/windows/win32/api/mfidl/nf-mfidl-mfcreatemp3mediasink) with implicit encoding and successful [sink writer finalization](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-finalize) was the failing configuration above. Maintain the short-file matrix and extend the one-minute marker check to multi-hour runs. Keep encoder delay and padding out of source callbacks and the captured-frame clock. Validate other Windows builds and devices before release.

## Completion, cancellation and ownership

- Normal stop blocks new input, drains any in-flight callback under the existing write lock, releases the lock, stops the source and unregisters callbacks. Signal end of input to the converter and drain all pending PCM into the encoder. Send `MFT_MESSAGE_NOTIFY_END_OF_STREAM` followed by [`MFT_MESSAGE_COMMAND_DRAIN`](https://learn.microsoft.com/en-us/windows/win32/medfound/mft-message-command-drain) to the encoder. Keep writing its output until `MF_E_TRANSFORM_NEED_MORE_INPUT`. End streaming, release the transforms and close the file before success. Do not flush the transform in place of draining it. Never wait for a worker while holding a lock it needs.
- Latch the first failed write, drain, header patch, flush or close HRESULT. Cleanup must still run. Preserve the original failure if cleanup also fails. Repeat stop on the session must return the same outcome without a second finalization. Guard C++ exceptions at native boundaries. `AudioRecorderImpl.StopRecording` and `AudioCaptureSession.Stop` must propagate failure before returning a result.
- The managed Cancel and Dispose paths call the native cancellation export. Release resources and delete only the pending file owned by that attempt. Preserve external files. Clear old callback generations before restart.
- WAV compatibility includes the existing RIFF layout and original sample precision. Check both size patches, guard RIFF size limits and report I/O errors. Do not silently clamp or wrap a RIFF size. Destructor cleanup remains best effort.

## Incremental verification

| Layer | Entry and exit checks |
| --- | --- |
| A. Writer contract | Exercise an injected sink under `RecordedAudioSampleTests` for successful stop, failed write, failed finalization, first-failure precedence, repeated stop and callbacks in flight. Verify a real finalized WAV's header and bytes. No ABI changes. |
| B. Encoder proof | Encode synthetic silence and impulses without hardware. Test 32/44.1/48 kHz mono and stereo, float, unsupported rates and 5.1 downmix. Vary packet sizes and include a short tail. Parse MPEG headers and decode independently. Measure padding separately from drift. Test insufficient storage, missing codec and drain faults. |
| C. ABI and live capture | Add format negotiation and V2 dispatch only after B. Test native V1 and V2, invalid size and enum, old managed constructor and callbacks, cancellation, restart and failed initialization. Run microphone, loopback and mixed tests with pause and device changes. |
| D. Distribution | Build Release x64 and ARM64, verify old and new exports, native assets, dependencies, NuGet metadata and .NET 11 consumer restore. Exercise a precompiled 2.1.0 caller. Publish the pair together and link package provenance and instruction evidence on #4. |

For local integration run `.\build.ps1 -Configuration Release -Platforms x64,ARM64` after selecting the new version. Point CaptureTool's additional restore source at the matching `artifacts/packages` directory and use an isolated NuGet cache. Repeat the consumer tests from NuGet.org after publication before completing [CaptureTool #518](https://github.com/shanebweaver/CaptureTool/issues/518). Record hardware skips separately.
