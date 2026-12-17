#pragma once
#include "AudioRecordingConfig.h"
#include "CallbackHandle.h"
#include "CallbackRegistry.h"
#include "CallbackTypes.h"
#include "CaptureSessionState.h"
#include "IAudioCaptureSource.h"
#include "IMediaClock.h"
#include "IAudioSinkWriter.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

class WindowsAudioCaptureSession
{
public:
    WindowsAudioCaptureSession(
        const AudioRecordingConfig& config,
        std::unique_ptr<IMediaClock> mediaClock,
        std::unique_ptr<IAudioCaptureSource> audioCaptureSource,
        std::unique_ptr<IAudioSinkWriter> sinkWriter);
    ~WindowsAudioCaptureSession();

    WindowsAudioCaptureSession(const WindowsAudioCaptureSession&) = delete;
    WindowsAudioCaptureSession& operator=(const WindowsAudioCaptureSession&) = delete;

    bool Initialize(HRESULT* outHr = nullptr);
    bool Start(HRESULT* outHr = nullptr);
    bool Stop(HRESULT* outHr = nullptr);
    void Cancel();
    void Pause();
    void Resume();
    void ToggleAudioCapture(bool enabled);
    bool SetAudioInputSource(const wchar_t* sourceId);
    void SetAudioInputVolume(uint32_t volumePercentage);
    HRESULT SetAudioSampleCallback(AudioSampleCallback callback) noexcept;
    HRESULT SetRecordedAudioSampleCallback(RecordedAudioSampleCallback callback) noexcept;

private:
    bool Complete(bool discard, HRESULT* outHr);
    void SetupAudioCallback();

    AudioRecordingConfig m_config;
    std::unique_ptr<IMediaClock> m_mediaClock;
    std::unique_ptr<IAudioCaptureSource> m_audioCaptureSource;
    std::unique_ptr<IAudioSinkWriter> m_sinkWriter;
    CaptureSessionStateMachine m_stateMachine;
    CaptureInterop::CallbackRegistry<AudioSampleData> m_audioCallbackRegistry;
    CaptureInterop::CallbackHandle m_audioCallbackHandle;
    CaptureInterop::CallbackRegistry<RecordedAudioSampleData> m_recordedCallbackRegistry;
    CaptureInterop::CallbackHandle m_recordedCallbackHandle;
    // Serializes writer acceptance, frame numbering, pause, and callback removal.
    std::mutex m_audioWriteMutex;
    std::vector<uint8_t> m_outputFormat;
    RecordedAudioSampleData m_recordedFormat{};
    LONGLONG m_recordedFrames = 0;
    HRESULT m_audioWriteError = S_OK;
    std::atomic<bool> m_isShuttingDown{ false };
    bool m_audioAvailable = false;
    bool m_cleanupCompleted = false;
};
