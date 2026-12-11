namespace CaptureKit.Abstractions;

/// <summary>An audio session that reports the samples accepted by its output writer.</summary>
public interface IRecordedAudioCaptureSession : IAudioCaptureSession
{
    /// <summary>
    /// Raised synchronously on the capture thread after a complete buffer is accepted.
    /// The sample pointer is borrowed and valid only for the duration of the event.
    /// Copy or aggregate samples before returning; do not retain the pointer or call
    /// recording control methods from this event. Writer acceptance does not guarantee
    /// successful file finalization. Pause time is excluded from frame positions.
    /// </summary>
    event EventHandler<AudioSampleRecordedEventArgs>? SampleRecorded;
}
