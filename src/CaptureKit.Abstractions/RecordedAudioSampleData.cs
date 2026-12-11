using System.Runtime.InteropServices;

namespace CaptureKit.Abstractions;

/// <summary>The encoding declared by the recording format, never inferred from sample values.</summary>
public enum AudioSampleEncoding : uint
{
    Unknown = 0,
    /// <summary>Little-endian PCM: unsigned at 8 bits, signed at larger container sizes.</summary>
    PcmInteger = 1,
    /// <summary>Little-endian IEEE floating point.</summary>
    IeeeFloat = 2,
}

/// <summary>
/// An interleaved audio buffer accepted by the output writer. Layout matches the native ABI.
/// The pointer is valid only during the synchronous callback. Unknown encoding must not
/// be guessed. For extensible PCM, valid bits are left-aligned in the sample container.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public struct RecordedAudioSampleData
{
    public nint DataPointer;
    /// <summary>Zero-based frame offset in this recording, excluding paused time.</summary>
    public long FirstFrame;
    public uint NumFrames;
    public uint SampleRate;
    public ushort Channels;
    /// <summary>Container size in bits, including any padding.</summary>
    public ushort BitsPerSample;
    public ushort ValidBitsPerSample;
    /// <summary>Bytes per interleaved frame. Buffer length is NumFrames * BlockAlign.</summary>
    public ushort BlockAlign;
    public AudioSampleEncoding Encoding;
}

public sealed class AudioSampleRecordedEventArgs(RecordedAudioSampleData sampleData) : EventArgs
{
    public RecordedAudioSampleData SampleData { get; } = sampleData;
}

[UnmanagedFunctionPointer(CallingConvention.StdCall)]
public delegate void RecordedAudioSampleCallback(ref RecordedAudioSampleData sampleData);
