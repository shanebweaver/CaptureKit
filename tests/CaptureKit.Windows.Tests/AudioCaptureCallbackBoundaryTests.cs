using CaptureKit.Abstractions;
using FluentAssertions;
using System.Reflection;
using System.Runtime.InteropServices;

namespace CaptureKit.Windows.Tests;

[TestClass]
public sealed class AudioCaptureCallbackBoundaryTests
{
    [TestMethod]
    public void Stop_CallbackUnregistrationFailure_PreservesManagedDelegateRoot()
    {
        var nativeApi = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(
            new AudioCaptureOptions("capture.wav"),
            nativeApi);
        session.Start();
        nativeApi.FailCallbackUnregistration = true;

        session.Stop();

        nativeApi.HasAudioCallback.Should().BeTrue();
        nativeApi.RecordedCallback.Should().NotBeNull();
        typeof(AudioCaptureSession)
            .GetField("_audioSampleCallback", BindingFlags.Instance | BindingFlags.NonPublic)!
            .GetValue(session)
            .Should()
            .NotBeNull();
        typeof(AudioCaptureSession)
            .GetField("_recordedAudioSampleCallback", BindingFlags.Instance | BindingFlags.NonPublic)!
            .GetValue(session).Should().NotBeNull();
    }

    [TestMethod]
    public void RecordedSample_PreservesNativeMetadataAndBorrowedPointer()
    {
        var nativeApi = new TrackingAudioNativeApi();
        using IRecordedAudioCaptureSession session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        RecordedAudioSampleData? observed = null;
        session.SampleRecorded += (_, args) => observed = args.SampleData;
        session.Start();
        var sample = new RecordedAudioSampleData
        {
            DataPointer = (nint)1234, FirstFrame = 4_800_000_000, NumFrames = 480,
            SampleRate = 48000, Channels = 2, BitsPerSample = 32,
            ValidBitsPerSample = 24, BlockAlign = 8, Encoding = AudioSampleEncoding.PcmInteger,
        };

        nativeApi.RecordedCallback!(ref sample);

        observed.Should().Be(sample);
    }

    [TestMethod]
    public void ThrowingSubscriber_DoesNotEscapeOrPreventOtherSubscribers()
    {
        var nativeApi = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        int recorded = 0, captured = 0;
        session.SampleRecorded += (_, _) => throw new InvalidOperationException("Consumer failure");
        session.SampleRecorded += (_, _) => recorded++;
        session.SampleCaptured += (_, _) => throw new InvalidOperationException("Consumer failure");
        session.SampleCaptured += (_, _) => captured++;
        session.Start();
        var sample = new RecordedAudioSampleData();
        var legacy = new AudioSampleData();

        nativeApi.RecordedCallback!(ref sample);
        nativeApi.AudioCallback!(ref legacy);

        recorded.Should().Be(1);
        captured.Should().Be(1);
        session.IsRecording.Should().BeTrue();
    }

    [TestMethod]
    public void ReentrantStop_IsRejectedWithoutChangingRecordingState()
    {
        var nativeApi = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        session.SampleRecorded += (_, _) => session.Stop();
        session.Start();
        var sample = new RecordedAudioSampleData();

        nativeApi.RecordedCallback!(ref sample);

        session.IsRecording.Should().BeTrue();
        nativeApi.StopCalls.Should().Be(0);
        nativeApi.RecordedCallback.Should().NotBeNull();
    }

    [TestMethod]
    public void StaleCallbacks_AreIgnoredAfterStopAndRestart()
    {
        var nativeApi = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        int recorded = 0, captured = 0;
        session.SampleRecorded += (_, _) => recorded++;
        session.SampleCaptured += (_, _) => captured++;
        session.Start();
        var oldRecorded = nativeApi.RecordedCallback!;
        var oldCaptured = nativeApi.AudioCallback!;
        var sample = new RecordedAudioSampleData();
        var legacy = new AudioSampleData();
        session.Stop();
        oldRecorded(ref sample);
        oldCaptured(ref legacy);
        session.Start();
        oldRecorded(ref sample);
        oldCaptured(ref legacy);
        nativeApi.RecordedCallback!(ref sample);
        nativeApi.AudioCallback!(ref legacy);

        recorded.Should().Be(1);
        captured.Should().Be(1);
    }

    [TestMethod]
    public void Cancel_ClearsBothCallbacks()
    {
        var nativeApi = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        session.Start();
        session.Cancel();
        nativeApi.RecordedCallback.Should().BeNull();
        nativeApi.AudioCallback.Should().BeNull();
        session.IsRecording.Should().BeFalse();
    }

    [TestMethod]
    public void StopFailure_PropagatesWriterErrorAndClearsBothCallbacks()
    {
        var nativeApi = new TrackingAudioNativeApi { FailStop = true };
        using var session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        session.Start();
        Action stop = () => session.Stop();
        stop.Should().Throw<CaptureRecorderException>().Which.ErrorCode.Should().Be(unchecked((int)0x80070005));
        nativeApi.RecordedCallback.Should().BeNull();
        nativeApi.AudioCallback.Should().BeNull();
        session.IsRecording.Should().BeFalse();
    }

    [TestMethod]
    public void NativeRecordedCallbackExport_AcceptsAndRemovesManagedDelegate()
    {
        string path = Path.Combine(AppContext.BaseDirectory, NativeInterop.RecordingNativeLibraryName);
        if (!File.Exists(path)) Assert.Inconclusive("Build the native recording DLL before running this interop test.");
        RecordedAudioSampleCallback callback = (ref RecordedAudioSampleData _) => { };
        try { NativeInterop.RegisterRecordedAudioSampleCallback(callback).EnsureSuccess(); }
        finally
        {
            NativeInterop.RegisterRecordedAudioSampleCallback(null).EnsureSuccess();
            GC.KeepAlive(callback);
        }
    }

    [TestMethod]
    [DataRow(true)]
    [DataRow(false)]
    public void StartFailure_RollsBackBothRegistrations(bool registrationFailure)
    {
        var nativeApi = new TrackingAudioNativeApi
        {
            FailRecordedRegistration = registrationFailure,
            FailStart = !registrationFailure,
        };
        using var session = new AudioCaptureSession(new("capture.wav"), nativeApi);
        Action start = session.Start;
        start.Should().Throw<CaptureRecorderException>();
        session.IsRecording.Should().BeFalse();
        nativeApi.RecordedCallback.Should().BeNull();
        nativeApi.AudioCallback.Should().BeNull();
    }

    [TestMethod]
    public void RecordedSampleLayout_MatchesNativeAbiAndPreservesLegacyLayout()
    {
        Marshal.SizeOf<RecordedAudioSampleData>().Should().Be(40);
        Marshal.OffsetOf<RecordedAudioSampleData>(nameof(RecordedAudioSampleData.FirstFrame)).Should().Be((nint)8);
        Marshal.OffsetOf<RecordedAudioSampleData>(nameof(RecordedAudioSampleData.Encoding)).Should().Be((nint)32);
        Marshal.SizeOf<AudioSampleData>().Should().Be(32);
        ((uint)AudioSampleEncoding.Unknown).Should().Be(0);
        ((uint)AudioSampleEncoding.PcmInteger).Should().Be(1);
        ((uint)AudioSampleEncoding.IeeeFloat).Should().Be(2);
    }

    private sealed class TrackingAudioNativeApi : IAudioCaptureNativeApi
    {
        public AudioSampleCallback? AudioCallback { get; private set; }
        public RecordedAudioSampleCallback? RecordedCallback { get; private set; }
        public bool FailRecordedRegistration { get; set; }
        public bool FailStart { get; set; }
        public bool FailStop { get; set; }
        public int StopCalls { get; private set; }

        public bool FailCallbackUnregistration { get; set; }
        public bool HasAudioCallback => AudioCallback is not null;

        public CaptureRecorderResult StartAudioRecording(in NativeAudioCaptureOptions options)
            => FailStart ? Failure() : Success();

        public CaptureRecorderResult PauseAudioRecording() => Success();
        public CaptureRecorderResult ResumeAudioRecording() => Success();
        public CaptureRecorderResult StopAudioRecording() { StopCalls++; return FailStop ? Failure() : Success(); }
        public CaptureRecorderResult SetAudioRecordingEnabled(uint enabled) => Success();
        public CaptureRecorderResult SetAudioRecordingInputSource(string? sourceId) => Success();
        public CaptureRecorderResult SetAudioRecordingInputVolume(uint volumePercentage) => Success();

        public CaptureRecorderResult RegisterAudioRecordingSampleCallback(AudioSampleCallback? callback)
        {
            if (callback is null && FailCallbackUnregistration)
            {
                return new CaptureRecorderResult(
                    CaptureRecorderStatus.InvalidState,
                    unchecked((int)0x80070005));
            }

            AudioCallback = callback;
            return Success();
        }

        public CaptureRecorderResult RegisterRecordedAudioSampleCallback(RecordedAudioSampleCallback? callback)
        {
            if ((callback is null && FailCallbackUnregistration) ||
                (callback is not null && FailRecordedRegistration)) return Failure();
            RecordedCallback = callback;
            return Success();
        }

        private static CaptureRecorderResult Failure()
            => new(CaptureRecorderStatus.InvalidState, unchecked((int)0x80070005));

        private static CaptureRecorderResult Success()
            => new(CaptureRecorderStatus.Success, 0);
    }
}
