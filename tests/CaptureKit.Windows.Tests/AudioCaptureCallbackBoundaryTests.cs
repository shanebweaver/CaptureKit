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

    [TestMethod]
    public void DefaultFormat_PreservesWavConstructorDeconstructionAndLegacyStart()
    {
        var options = new AudioCaptureOptions("capture.tmp", false, "device", 37);
        var (path, capture, source, volume) = options;
        (path, capture, source, volume).Should().Be(("capture.tmp", false, "device", 37));
        options.Format.Should().Be(AudioRecordingFormat.Wav);
        var native = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(options, native);
        session.Start();
        native.LegacyStarts.Should().Be(1);
        native.StartOptions.Should().BeNull();
        session.Stop().FilePath.Should().Be(path);
    }

    [TestMethod]
    public void Mp3_SendsFullOptionsAndDiscardsOnCancelAndDispose()
    {
        var native = new TrackingAudioNativeApi();
        var options = new AudioCaptureOptions("capture.Mp3", false, "microphone", 120)
        {
            Format = AudioRecordingFormat.Mp3,
        };
        using var session = new AudioCaptureSession(options, native);
        session.Start();
        native.LegacyStarts.Should().Be(0);
        native.StartOptions.Should().NotBeNull();
        var sent = native.StartOptions!.Value;
        sent.Size.Should().Be(40u);
        sent.Format.Should().Be(AudioRecordingFormat.Mp3);
        sent.Common.OutputPath.Should().Be(options.OutputPath);
        sent.Common.CaptureAudio.Should().Be(0u);
        sent.Common.AudioInputSourceId.Should().Be("microphone");
        sent.Common.AudioInputVolumePercentage.Should().Be(100u);

        int received = 0;
        session.SampleRecorded += (_, _) => received++;
        var previous = native.RecordedCallback!;
        session.Pause();
        session.Cancel();
        session.IsRecording.Should().BeFalse();
        session.IsPaused.Should().BeFalse();
        native.RecordedCallback.Should().BeNull();
        native.AudioCallback.Should().BeNull();
        session.Start();
        var sample = new RecordedAudioSampleData();
        previous(ref sample);
        native.RecordedCallback!(ref sample);
        received.Should().Be(1);
        session.Dispose();
        native.CancelCalls.Should().Be(2);
        native.StopCalls.Should().Be(0);
    }

    [TestMethod]
    [DataRow("capture.mp3", AudioRecordingFormat.Wav)]
    [DataRow("capture.wav", AudioRecordingFormat.Mp3)]
    [DataRow("capture", AudioRecordingFormat.Mp3)]
    [DataRow("capture.mp3", (AudioRecordingFormat)99)]
    [DataRow(" ", AudioRecordingFormat.Mp3)]
    [DataRow("capture.wav\0hidden.mp3", AudioRecordingFormat.Mp3)]
    public void InvalidFormatOrPath_NeverRegistersOrStarts(string path, AudioRecordingFormat format)
    {
        var native = new TrackingAudioNativeApi();
        using var session = new AudioCaptureSession(new(path) { Format = format }, native);
        Action start = session.Start;
        start.Should().Throw<ArgumentException>();
        native.Registrations.Should().Be(0);
        native.StartOptions.Should().BeNull();
        native.LegacyStarts.Should().Be(0);
        session.IsRecording.Should().BeFalse();
    }

    [TestMethod]
    public void Mp3_StartAndStopFailuresDoNotLeaveActiveCallbacksOrRetryAsWav()
    {
        var native = new TrackingAudioNativeApi { FailStart = true };
        using var session = new AudioCaptureSession(new("capture.mp3") { Format = AudioRecordingFormat.Mp3 }, native);
        Action start = session.Start;
        start.Should().Throw<CaptureRecorderException>();
        native.RecordedCallback.Should().BeNull();
        native.AudioCallback.Should().BeNull();
        native.FailStart = false;
        session.Start();
        native.FailStop = true;
        Action stop = () => session.Stop();
        stop.Should().Throw<CaptureRecorderException>().Which.ErrorCode.Should().Be(unchecked((int)0x80070005));
        native.RecordedCallback.Should().BeNull();
        native.AudioCallback.Should().BeNull();
        session.IsRecording.Should().BeFalse();
        native.LegacyStarts.Should().Be(0);
    }

    [TestMethod]
    public void FailedConcurrentStart_DoesNotDetachTheExistingRecordingsCallbacks()
    {
        var native = new TrackingAudioNativeApi();
        using var first = new AudioCaptureSession(new("first.wav"), native);
        using var second = new AudioCaptureSession(new("second.mp3") { Format = AudioRecordingFormat.Mp3 }, native);
        first.Start();
        var recorded = native.RecordedCallback;
        var captured = native.AudioCallback;
        native.FailStart = true;
        Action start = second.Start;
        start.Should().Throw<InvalidOperationException>();
        Action pause = second.Pause;
        pause.Should().Throw<InvalidOperationException>();
        native.RecordedCallback.Should().BeSameAs(recorded);
        native.AudioCallback.Should().BeSameAs(captured);
        first.Stop();
        native.FailStart = false;
        second.Start();
        second.Cancel();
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

        public int Registrations { get; private set; }
        public int LegacyStarts { get; private set; }
        public int CancelCalls { get; private set; }
        public NativeAudioCaptureOptionsV2? StartOptions { get; private set; }

        public CaptureRecorderResult StartAudioRecording(in NativeAudioCaptureOptions options)
        {
            LegacyStarts++;
            return FailStart ? Failure() : Success();
        }

        public CaptureRecorderResult StartAudioRecordingV2(in NativeAudioCaptureOptionsV2 options)
        {
            StartOptions = options;
            return FailStart ? Failure() : Success();
        }

        public CaptureRecorderResult CancelAudioRecording() { CancelCalls++; return Success(); }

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

            if (callback is not null) Registrations++;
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
