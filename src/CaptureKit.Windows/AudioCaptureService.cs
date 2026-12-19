using CaptureKit.Abstractions;
using System.Collections.Concurrent;
using System.Diagnostics;

namespace CaptureKit.Windows;

public sealed class AudioCaptureService : IAudioCaptureService
{
    public IAudioCaptureSession CreateSession(AudioCaptureOptions options)
        => new AudioCaptureSession(options);
}

internal sealed class AudioCaptureSession : IRecordedAudioCaptureSession
{
    private static readonly ConcurrentBag<Delegate> FailedCallbackUnregistrationRoots = [];
    // The native recorder has one pair of process-wide callbacks. Keep the owner
    // rooted from before registration through the last unregister call.
    private static AudioCaptureSession? s_callbackOwner;

    [ThreadStatic]
    private static int s_nativeCallbackDepth;

    private readonly IAudioCaptureNativeApi _nativeApi;
    private AudioSampleCallback? _audioSampleCallback;
    private RecordedAudioSampleCallback? _recordedAudioSampleCallback;
    private long _nextGeneration;
    private long _activeGeneration;
    private bool _disposed;

    public AudioCaptureSession(AudioCaptureOptions options)
        : this(options, new AudioCaptureNativeApi())
    {
    }

    internal AudioCaptureSession(
        AudioCaptureOptions options,
        IAudioCaptureNativeApi nativeApi)
    {
        ArgumentNullException.ThrowIfNull(options);
        ArgumentNullException.ThrowIfNull(nativeApi);
        Options = options;
        _nativeApi = nativeApi;
    }

    public event EventHandler<AudioSampleCapturedEventArgs>? SampleCaptured;
    public event EventHandler<AudioSampleRecordedEventArgs>? SampleRecorded;

    public bool IsRecording { get; private set; }
    public bool IsPaused { get; private set; }
    public AudioCaptureOptions Options { get; }

    public void Start()
    {
        ThrowIfDisposed();
        if (IsRecording)
        {
            throw new InvalidOperationException("Audio capture is already recording.");
        }

        ValidateOutput(Options);
        if (Interlocked.CompareExchange(ref s_callbackOwner, this, null) is not null)
        {
            throw new InvalidOperationException("Another audio capture session is already active.");
        }

        try
        {
            long generation = Interlocked.Increment(ref _nextGeneration);
            Volatile.Write(ref _activeGeneration, generation);
            _audioSampleCallback = (ref AudioSampleData data) => OnAudioSampleCaptured(ref data, generation);
            _recordedAudioSampleCallback = (ref RecordedAudioSampleData data) => OnAudioSampleRecorded(ref data, generation);

            _nativeApi.RegisterAudioRecordingSampleCallback(_audioSampleCallback).EnsureSuccess();
            _nativeApi.RegisterRecordedAudioSampleCallback(_recordedAudioSampleCallback).EnsureSuccess();
            if (Options.Format == AudioRecordingFormat.Mp3)
            {
                var nativeOptions = new NativeAudioCaptureOptionsV2(Options);
                _nativeApi.StartAudioRecordingV2(in nativeOptions).EnsureSuccess();
            }
            else
            {
                var nativeOptions = new NativeAudioCaptureOptions(Options);
                _nativeApi.StartAudioRecording(in nativeOptions).EnsureSuccess();
            }
            IsRecording = true;
        }
        catch
        {
            ClearCallback();
            throw;
        }
    }

    private static void ValidateOutput(AudioCaptureOptions options)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(options.OutputPath);
        if (options.OutputPath.Contains('\0'))
        {
            throw new ArgumentException("The output path contains a null character.", nameof(options.OutputPath));
        }

        // Existing WAV callers may use temporary paths with a custom suffix.
        // Reject a mismatched MP3 suffix before registering global native callbacks.
        bool mp3Path = string.Equals(Path.GetExtension(options.OutputPath), ".mp3", StringComparison.OrdinalIgnoreCase);
        if (options.Format is not (AudioRecordingFormat.Wav or AudioRecordingFormat.Mp3))
        {
            throw new ArgumentOutOfRangeException(nameof(options.Format), options.Format, "Unknown audio recording format.");
        }
        if ((options.Format == AudioRecordingFormat.Mp3) != mp3Path)
        {
            throw new ArgumentException("An .mp3 path requires MP3 recording and vice versa.", nameof(options.OutputPath));
        }
    }

    private void EnsureRecording()
    {
        ThrowIfDisposed();
        if (!IsRecording)
        {
            throw new InvalidOperationException("Audio capture is not recording.");
        }
    }

    public AudioCaptureResult Stop()
    {
        EnsureRecording();

        try
        {
            _nativeApi.StopAudioRecording().EnsureSuccess();
            return new AudioCaptureResult(Options.OutputPath);
        }
        finally
        {
            IsRecording = false;
            IsPaused = false;
            ClearCallback();
        }
    }

    public void Cancel()
    {
        ThrowIfDisposed();
        if (!IsRecording)
        {
            return;
        }

        try
        {
            _ = _nativeApi.CancelAudioRecording();
        }
        finally
        {
            IsRecording = false;
            IsPaused = false;
            ClearCallback();
        }
    }

    public void Pause()
    {
        EnsureRecording();
        _nativeApi.PauseAudioRecording().EnsureSuccess();
        IsPaused = true;
    }

    public void Resume()
    {
        EnsureRecording();
        _nativeApi.ResumeAudioRecording().EnsureSuccess();
        IsPaused = false;
    }

    public void SetAudioCaptureEnabled(bool enabled)
    {
        EnsureRecording();
        _nativeApi.SetAudioRecordingEnabled(enabled ? 1u : 0u).EnsureSuccess();
    }

    public void SetAudioInputSource(string? sourceId)
    {
        EnsureRecording();
        _nativeApi.SetAudioRecordingInputSource(sourceId).EnsureSuccess();
    }

    public void SetAudioInputVolume(int volumePercentage)
    {
        EnsureRecording();
        _nativeApi.SetAudioRecordingInputVolume((uint)Math.Clamp(volumePercentage, 0, 100)).EnsureSuccess();
    }

    public void Dispose()
    {
        if (_disposed)
        {
            return;
        }

        Cancel();
        _disposed = true;
    }

    private void OnAudioSampleCaptured(ref AudioSampleData sampleData, long generation)
    {
        try
        {
            if (Volatile.Read(ref _activeGeneration) != generation || SampleCaptured is null) return;
            InvokeSafely(SampleCaptured, new AudioSampleCapturedEventArgs(sampleData));
        }
        catch (Exception exception) { ReportCallbackException(exception); }
    }

    private void OnAudioSampleRecorded(ref RecordedAudioSampleData sampleData, long generation)
    {
        try
        {
            if (Volatile.Read(ref _activeGeneration) != generation || SampleRecorded is null) return;
            InvokeSafely(SampleRecorded, new AudioSampleRecordedEventArgs(sampleData));
        }
        catch (Exception exception) { ReportCallbackException(exception); }
    }

    private void InvokeSafely<TEventArgs>(EventHandler<TEventArgs>? handlers, TEventArgs args)
        where TEventArgs : EventArgs
    {
        if (handlers is null) return;
        s_nativeCallbackDepth++;
        try
        {
            foreach (EventHandler<TEventArgs> handler in handlers.GetInvocationList())
            {
                try { handler(this, args); }
                catch (Exception exception) { ReportCallbackException(exception); }
            }
        }
        catch (Exception exception) { ReportCallbackException(exception); }
        finally { s_nativeCallbackDepth--; }
    }

    private void ClearCallback()
    {
        Volatile.Write(ref _activeGeneration, 0);
        try
        {
            ClearCallback(_nativeApi.RegisterRecordedAudioSampleCallback, ref _recordedAudioSampleCallback);
            ClearCallback(_nativeApi.RegisterAudioRecordingSampleCallback, ref _audioSampleCallback);
        }
        finally
        {
            Interlocked.CompareExchange(ref s_callbackOwner, null, this);
        }
    }

    private static void ClearCallback<TDelegate>(
        Func<TDelegate?, CaptureRecorderResult> register, ref TDelegate? callback)
        where TDelegate : Delegate
    {
        try
        {
            CaptureRecorderResult result = register(null);
            if (result.IsSuccess)
            {
                callback = null;
            }
            else
            {
                RootFailedCallback(callback,
                    new CaptureRecorderException(result.Status, result.HResult));
            }
        }
        catch (Exception exception)
        {
            RootFailedCallback(callback, exception);
        }
    }

    private static void RootFailedCallback(Delegate? callback, Exception exception)
    {
        if (callback is not null)
        {
            // Native code may still hold this delegate's function pointer. Keep it
            // rooted when unregistering fails rather than risking a stale callback.
            FailedCallbackUnregistrationRoots.Add(callback);
        }

        ReportCallbackException(exception);
    }

    private static void ReportCallbackException(Exception exception)
    {
        try
        {
            Trace.TraceError($"CaptureKit audio callback error was contained: {exception}");
        }
        catch
        {
            // Diagnostics must not interfere with cleanup.
        }
    }

    private void ThrowIfDisposed()
    {
        if (s_nativeCallbackDepth != 0)
        {
            throw new InvalidOperationException("Recording control methods cannot be called from an audio callback. Dispatch the operation to another thread.");
        }
        if (_disposed)
        {
            throw new ObjectDisposedException(nameof(AudioCaptureSession));
        }
    }
}

internal interface IAudioCaptureNativeApi
{
    CaptureRecorderResult StartAudioRecording(in NativeAudioCaptureOptions options);
    CaptureRecorderResult StartAudioRecordingV2(in NativeAudioCaptureOptionsV2 options);
    CaptureRecorderResult CancelAudioRecording();
    CaptureRecorderResult PauseAudioRecording();
    CaptureRecorderResult ResumeAudioRecording();
    CaptureRecorderResult StopAudioRecording();
    CaptureRecorderResult SetAudioRecordingEnabled(uint enabled);
    CaptureRecorderResult SetAudioRecordingInputSource(string? sourceId);
    CaptureRecorderResult SetAudioRecordingInputVolume(uint volumePercentage);
    CaptureRecorderResult RegisterAudioRecordingSampleCallback(AudioSampleCallback? callback);
    CaptureRecorderResult RegisterRecordedAudioSampleCallback(RecordedAudioSampleCallback? callback);
}

internal sealed class AudioCaptureNativeApi : IAudioCaptureNativeApi
{
    public CaptureRecorderResult StartAudioRecording(in NativeAudioCaptureOptions options)
        => NativeInterop.StartAudioRecording(in options);

    public CaptureRecorderResult StartAudioRecordingV2(in NativeAudioCaptureOptionsV2 options)
        => NativeInterop.StartAudioRecordingV2(in options);

    public CaptureRecorderResult CancelAudioRecording() => NativeInterop.CancelAudioRecording();

    public CaptureRecorderResult PauseAudioRecording() => NativeInterop.PauseAudioRecording();
    public CaptureRecorderResult ResumeAudioRecording() => NativeInterop.ResumeAudioRecording();
    public CaptureRecorderResult StopAudioRecording() => NativeInterop.StopAudioRecording();

    public CaptureRecorderResult SetAudioRecordingEnabled(uint enabled)
        => NativeInterop.SetAudioRecordingEnabled(enabled);

    public CaptureRecorderResult SetAudioRecordingInputSource(string? sourceId)
        => NativeInterop.SetAudioRecordingInputSource(sourceId);

    public CaptureRecorderResult SetAudioRecordingInputVolume(uint volumePercentage)
        => NativeInterop.SetAudioRecordingInputVolume(volumePercentage);

    public CaptureRecorderResult RegisterAudioRecordingSampleCallback(AudioSampleCallback? callback)
        => NativeInterop.RegisterAudioRecordingSampleCallback(callback);

    public CaptureRecorderResult RegisterRecordedAudioSampleCallback(RecordedAudioSampleCallback? callback)
        => NativeInterop.RegisterRecordedAudioSampleCallback(callback);
}
