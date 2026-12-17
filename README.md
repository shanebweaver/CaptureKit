# CaptureKit

Windows-native screen, video, and audio capture for .NET apps.

CaptureKit 2.x requires .NET 11. The 1.x packages remain available for .NET 10 consumers.
To build this repository, install the .NET 11 SDK and Visual Studio with the Desktop development with C++ workload, then run `./build.ps1`.

The repo produces two packages:

- `CaptureKit.Abstractions`: public capture contracts and data types.
- `CaptureKit.Windows`: Windows implementation plus native Windows assets for x64 and ARM64.

The native implementation uses Windows Graphics Capture, Media Foundation, WASAPI, Direct3D 11, WIC, and WIL.

## Recorded audio samples

Windows audio sessions also implement `IRecordedAudioCaptureSession`. Subscribe to
`SampleRecorded` before calling `Start()` to observe the interleaved buffers accepted
by the WAV writer, after source volume and mute processing. The existing
`IAudioCaptureSession.SampleCaptured` API and its native struct layout remain available.

```csharp
using IAudioCaptureSession session = audioCaptureService.CreateSession(options);
long acceptedFrames = 0;
if (session is IRecordedAudioCaptureSession recorded)
{
    recorded.SampleRecorded += (_, args) =>
    {
        var sample = args.SampleData;
        Interlocked.Exchange(ref acceptedFrames, sample.FirstFrame + sample.NumFrames);
        // Aggregate or copy sample.DataPointer here if building a waveform.
        // Do not store the borrowed pointer or dispatch it to a UI thread.
    };
}
session.Start();
```

`FirstFrame` starts at zero for each recording and advances by the number of frames
successfully written, even when no handler is registered. Pause time and monitoring
before `Start()` are excluded. The end time of a buffer is
`(FirstFrame + NumFrames) / (double)SampleRate`; callback arrival time is not an audio
clock. Accepted silence has the same timing semantics as other samples.

`Encoding` explicitly distinguishes integer PCM and IEEE floating point, including
WAVEFORMATEXTENSIBLE subtypes. `BitsPerSample` is the container size;
`ValidBitsPerSample` preserves extensible PCM precision. `BlockAlign` is the byte
stride of an interleaved frame. Unknown or malformed encodings are marked `Unknown`
and must not be guessed from sample values.

Events run synchronously on the capture thread and are not throttled. Consume every
buffer before throttling UI publication. Keep handlers short; copy or aggregate the
data before returning. Do not call recording control methods from these handlers.
Subscriber exceptions are contained and logged, and other subscribers still run.
Stopping or unregistering waits for in-flight callbacks; stale managed callbacks
from a previous start are ignored.

A failed/incomplete write or incompatible source format change stops further writes
and recorded events. `Stop()` still cleans up, then reports that failure through
`CaptureRecorderException`. Acceptance of a buffer does not guarantee successful
file finalization; the finalized file remains the authority for playback. This
event currently covers audio-only WAV recording, not video recording or decoding
existing media. Managed and native binaries must come from the same package build.

## License

CaptureKit is available under the [MIT License](https://github.com/shanebweaver/CaptureKit/blob/main/LICENSE.md).
