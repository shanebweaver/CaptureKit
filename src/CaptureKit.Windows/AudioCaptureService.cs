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

        long generation = Interlocked.Increment(ref _nextGeneration);
        Volatile.Write(ref _activeGeneration, generation);
        _audioSampleCallback = (ref AudioSampleData data) => OnAudioSampleCaptured(ref data, generation);
        _recordedAudioSampleCallback = (ref RecordedAudioSampleData data) => OnAudioSampleRecorded(ref data, generation);

        try
        {
            _nativeApi.RegisterAudioRecordingSampleCallback(_audioSampleCallback).EnsureSuccess();
            _nativeApi.RegisterRecordedAudioSampleCallback(_recordedAudioSampleCallback).EnsureSuccess();
            var nativeOptions = new NativeAudioCaptureOptions(Options);
            _nativeApi.StartAudioRecording(in nativeOptions).EnsureSuccess();
            IsRecording = true;
        }
        catch
        {
            ClearCallback();
            throw;
        }
    }

    public AudioCaptureResult Stop()
    {
        ThrowIfDisposed();
        if (!IsRecording)
        {
            throw new InvalidOperationException("Audio capture is not recording.");
        }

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
            _ = _nativeApi.StopAudioRecording();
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
        ThrowIfDisposed();
        _nativeApi.PauseAudioRecording().EnsureSuccess();
        IsPaused = true;
    }

    public void Resume()
    {
        ThrowIfDisposed();
        _nativeApi.ResumeAudioRecording().EnsureSuccess();
        IsPaused = false;
    }

    public void SetAudioCaptureEnabled(bool enabled)
    {
        ThrowIfDisposed();
        _nativeApi.SetAudioRecordingEnabled(enabled ? 1u : 0u).EnsureSuccess();
    }

    public void SetAudioInputSource(string? sourceId)
    {
        ThrowIfDisposed();
        _nativeApi.SetAudioRecordingInputSource(sourceId).EnsureSuccess();
    }

    public void SetAudioInputVolume(int volumePercentage)
    {
        ThrowIfDisposed();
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
        ClearCallback(_nativeApi.RegisterRecordedAudioSampleCallback, ref _recordedAudioSampleCallback);
        ClearCallback(_nativeApi.RegisterAudioRecordingSampleCallback, ref _audioSampleCallback);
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
