using CaptureKit.Abstractions;
using FluentAssertions;
using System.Runtime.InteropServices;

namespace CaptureKit.Windows.Tests;

[TestClass]
public sealed class AudioRecordingInteropTests
{
    [TestMethod]
    public void AudioOptions_HaveStableV1AndV2Layouts()
    {
        Marshal.SizeOf<NativeAudioCaptureOptions>().Should().Be(32);
        Marshal.OffsetOf<NativeAudioCaptureOptions>(nameof(NativeAudioCaptureOptions.CaptureAudio)).Should().Be((nint)8);
        Marshal.OffsetOf<NativeAudioCaptureOptions>(nameof(NativeAudioCaptureOptions.AudioInputSourceId)).Should().Be((nint)16);
        Marshal.OffsetOf<NativeAudioCaptureOptions>(nameof(NativeAudioCaptureOptions.AudioInputVolumePercentage)).Should().Be((nint)24);

        Marshal.SizeOf<NativeAudioCaptureOptionsV2>().Should().Be(40);
        Marshal.OffsetOf<NativeAudioCaptureOptionsV2>(nameof(NativeAudioCaptureOptionsV2.Format)).Should().Be((nint)4);
        Marshal.OffsetOf<NativeAudioCaptureOptionsV2>(nameof(NativeAudioCaptureOptionsV2.Common)).Should().Be((nint)8);
        ((uint)AudioRecordingFormat.Wav).Should().Be(0u);
        ((uint)AudioRecordingFormat.Mp3).Should().Be(1u);
    }

    [DllImport(NativeInterop.RecordingNativeLibraryName, EntryPoint = "StartAudioRecordingV2")]
    private static extern CaptureRecorderResult StartRaw(nint options);

    [TestMethod]
    public void NativeEntryPoints_RejectInvalidRequestsWithoutOpeningDevicesOrFiles()
    {
        RequireRecordingDll();
        AssertInvalid(StartRaw(0));
        nint pointer = Marshal.AllocHGlobal(sizeof(int));
        try
        {
            foreach (int size in new[] { 0, 4, 32, 39, 41 })
            {
                Marshal.WriteInt32(pointer, size);
                AssertInvalid(StartRaw(pointer));
            }
        }
        finally
        {
            Marshal.FreeHGlobal(pointer);
        }

        NativeAudioCaptureOptions empty = default;
        AssertInvalid(NativeInterop.StartAudioRecording(in empty));
        foreach (var (path, format) in new[]
        {
            (null, AudioRecordingFormat.Mp3),
            ("", AudioRecordingFormat.Mp3),
            ("file.mp3", AudioRecordingFormat.Wav),
            ("file.wav", AudioRecordingFormat.Mp3),
            ("file.mp3", (AudioRecordingFormat)123),
            ("file.txt", AudioRecordingFormat.Wav),
        })
        {
            var options = new NativeAudioCaptureOptionsV2(new(path!, CaptureAudio: false) { Format = format });
            AssertInvalid(NativeInterop.StartAudioRecordingV2(in options));
        }
        NativeInterop.CancelAudioRecording().Status.Should().Be(CaptureRecorderStatus.NoActiveSession);
        NativeInterop.StopAudioRecording().Status.Should().Be(CaptureRecorderStatus.NoActiveSession);
    }

    private static void AssertInvalid(CaptureRecorderResult result)
    {
        result.Status.Should().Be(CaptureRecorderStatus.InvalidArgument);
        result.HResult.Should().Be(unchecked((int)0x80070057));
    }

    internal static void RequireRecordingDll()
    {
        if (!File.Exists(Path.Combine(AppContext.BaseDirectory, NativeInterop.RecordingNativeLibraryName)))
        {
            Assert.Inconclusive("Build the native recording DLL before running this interop test.");
        }
    }
}
