#pragma once
#include "AudioRecordingConfig.h"
#include "CallbackTypes.h"
#include "WindowsAudioCaptureSession.h"
#include "WindowsAudioCaptureSessionFactory.h"
#include <memory>
#include <mutex>

class AudioRecorderImpl
{
public:
    explicit AudioRecorderImpl(std::unique_ptr<WindowsAudioCaptureSessionFactory> factory);
    AudioRecorderImpl();
    ~AudioRecorderImpl();

    bool StartRecording(const AudioRecordingConfig& config, HRESULT* outHr = nullptr);
    bool PauseRecording();
    bool ResumeRecording();
    bool StopRecording(HRESULT* outHr = nullptr);
    bool CancelRecording();
    bool SetAudioCaptureEnabled(bool enabled);
    bool SetAudioInputSource(const wchar_t* sourceId);
    bool SetAudioInputVolume(uint32_t volumePercentage);
    HRESULT SetAudioSampleCallback(AudioSampleCallback callback) noexcept;
    HRESULT SetRecordedAudioSampleCallback(RecordedAudioSampleCallback callback) noexcept;

private:
    std::unique_ptr<WindowsAudioCaptureSession> TakeSession();

    std::mutex m_mutex;
    std::unique_ptr<WindowsAudioCaptureSession> m_captureSession;
    std::unique_ptr<WindowsAudioCaptureSessionFactory> m_factory;
    AudioSampleCallback m_audioSampleCallback = nullptr;
    RecordedAudioSampleCallback m_recordedAudioSampleCallback = nullptr;
};
