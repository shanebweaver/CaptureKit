# CaptureKit

Windows-native screen, video, and audio capture for .NET apps.

CaptureKit 2.x requires .NET 11. The 1.x packages remain available for .NET 10 consumers.
To build this repository, install the .NET 11 SDK and Visual Studio with the Desktop development with C++ workload, then run `./build.ps1`.

The repo produces two packages:

- `CaptureKit.Abstractions`: public capture contracts and data types.
- `CaptureKit.Windows`: Windows implementation plus native Windows assets for x64 and ARM64.

The native implementation uses Windows Graphics Capture, Media Foundation, WASAPI, Direct3D 11, WIC, and WIL.

## Audio recording formats

`AudioCaptureOptions.Format` defaults to `AudioRecordingFormat.Wav`. Existing
four-argument constructors and deconstruction continue to work. For MP3, provide
a new path with an `.mp3` extension and choose the format explicitly.

```csharp
var options = new AudioCaptureOptions(outputPath)
{
    Format = AudioRecordingFormat.Mp3,
};
using var session = audioCaptureService.CreateSession(options);
session.Start();
await Task.Delay(TimeSpan.FromSeconds(5));
AudioCaptureResult completed = session.Stop();
```

The Windows encoder streams at 192 kbps. It preserves mono, stereo and 32, 44.1
or 48 kHz input rates. Other supported inputs are converted to 44.1 kHz as needed
and surround audio is mixed to stereo. The Windows MP3 encoder must be available.

Use the returned `FilePath` only after `Stop()` succeeds. CaptureKit writes to a
temporary file in the destination directory, then publishes the completed MP3
without replacing existing files. Do not pre-create the destination, even as an
empty placeholder. `Cancel()` or disposal before `Stop()` discards pending MP3
data. WAV retains its existing direct-write behavior. Only one audio-only
recording session can run at a time.

## Recorded audio samples

Windows audio sessions also implement `IRecordedAudioCaptureSession`. Subscribe to
`SampleRecorded` before calling `Start()` to observe the interleaved buffers accepted
by either writer after source volume and mute processing. MP3 recording delivers
the original PCM or float buffers to subscribers. The existing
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
event covers audio-only WAV and MP3 recording. Managed and native binaries must
come from the same package build.

## License

CaptureKit is available under the [MIT License](https://github.com/shanebweaver/CaptureKit/blob/main/LICENSE.md).
