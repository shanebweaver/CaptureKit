namespace CaptureKit.Abstractions;

/// <summary>File encoding for a new audio-only recording.</summary>
public enum AudioRecordingFormat : uint
{
    Wav = 0,
    Mp3 = 1,
}

public sealed record AudioCaptureOptions(
    string OutputPath,
    bool CaptureAudio = true,
    string? AudioInputSourceId = null,
    int AudioInputVolumePercentage = 100)
{
    /// <summary>
    /// WAV by default. MP3 records at 192 kbps and requires a new .mp3 file path.
    /// The filename alone never selects the encoder.
    /// </summary>
    public AudioRecordingFormat Format { get; init; } = AudioRecordingFormat.Wav;
}
