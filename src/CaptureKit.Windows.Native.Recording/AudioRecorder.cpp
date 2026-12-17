#include "AudioRecorder.h"
#include "AudioRecorderImpl.h"
#include "RecorderExceptionGuard.h"
#include <Windows.h>
#include <mutex>
#include <cstddef>
#include <filesystem>

static_assert(sizeof(AudioRecordingOptions) == 32);
static_assert(offsetof(AudioRecordingOptions, captureAudio) == 8);
static_assert(offsetof(AudioRecordingOptions, audioInputSourceId) == 16);
static_assert(offsetof(AudioRecordingOptions, audioInputVolumePercentage) == 24);
static_assert(sizeof(AudioRecordingOptionsV2) == 40);
static_assert(offsetof(AudioRecordingOptionsV2, format) == 4);
static_assert(offsetof(AudioRecordingOptionsV2, common) == 8);

namespace
{
    std::mutex g_audioRecorderMutex;

    AudioRecorderImpl& GetAudioRecorder()
    {
        static AudioRecorderImpl recorder;
        return recorder;
    }
}

static CaptureRecorderResult AudioRecorderResult(CaptureRecorderStatus status, HRESULT hr)
{
    return CaptureRecorderResult{ status, hr };
}

static CaptureRecorderResult AudioSuccess()
{
    return AudioRecorderResult(CaptureRecorderStatus::Success, S_OK);
}

static CaptureRecorderResult AudioNoActiveSession()
{
    return AudioRecorderResult(CaptureRecorderStatus::NoActiveSession, E_ILLEGAL_METHOD_CALL);
}

static CaptureRecorderResult StartAudio(const AudioRecordingOptions* options, AudioRecordingFormat format)
{
    if (!options || !options->outputPath || !*options->outputPath ||
        options->audioInputVolumePercentage > 100)
    {
        return AudioRecorderResult(CaptureRecorderStatus::InvalidArgument, E_INVALIDARG);
    }

    AudioRecordingConfig config(
        options->outputPath,
        options->captureAudio != 0,
        options->audioInputSourceId ? options->audioInputSourceId : L"",
        options->audioInputVolumePercentage);
    config.format = format;

    std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
    HRESULT hr = S_OK;
    if (!GetAudioRecorder().StartRecording(config, &hr))
    {
        return AudioRecorderResult(
            hr == E_INVALIDARG ? CaptureRecorderStatus::InvalidArgument : CaptureRecorderStatus::StartFailed,
            hr);
    }
    return AudioSuccess();
}

extern "C"
{
    __declspec(dllexport) CaptureRecorderResult StartAudioRecording(const AudioRecordingOptions* options)
    {
        // The original ABI always writes WAV, including legacy temporary file names.
        return GuardRecorderCall(L"StartAudioRecording", CaptureRecorderStatus::StartFailed, [&] {
            return StartAudio(options, AudioRecordingFormat::Wav);
        });
    }

    __declspec(dllexport) CaptureRecorderResult StartAudioRecordingV2(const AudioRecordingOptionsV2* options)
    {
        return GuardRecorderCall(L"StartAudioRecordingV2", CaptureRecorderStatus::StartFailed, [&] {
            if (!options || options->size != sizeof(AudioRecordingOptionsV2) ||
                !options->common.outputPath || options->common.captureAudio > 1)
            {
                return AudioRecorderResult(CaptureRecorderStatus::InvalidArgument, E_INVALIDARG);
            }

            const auto format = static_cast<AudioRecordingFormat>(options->format);
            const auto extension = std::filesystem::path(options->common.outputPath).extension();
            if (!((format == AudioRecordingFormat::Wav && _wcsicmp(extension.c_str(), L".wav") == 0) ||
                  (format == AudioRecordingFormat::Mp3 && _wcsicmp(extension.c_str(), L".mp3") == 0)))
            {
                return AudioRecorderResult(CaptureRecorderStatus::InvalidArgument, E_INVALIDARG);
            }
            return StartAudio(&options->common, format);
        });
    }

    __declspec(dllexport) CaptureRecorderResult PauseAudioRecording()
    {
        return GuardRecorderCall(L"PauseAudioRecording", CaptureRecorderStatus::InvalidState, [] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            return GetAudioRecorder().PauseRecording() ? AudioSuccess() : AudioNoActiveSession();
        });
    }

    __declspec(dllexport) CaptureRecorderResult ResumeAudioRecording()
    {
        return GuardRecorderCall(L"ResumeAudioRecording", CaptureRecorderStatus::InvalidState, [] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            return GetAudioRecorder().ResumeRecording() ? AudioSuccess() : AudioNoActiveSession();
        });
    }

    __declspec(dllexport) CaptureRecorderResult StopAudioRecording()
    {
        return GuardRecorderCall(L"StopAudioRecording", CaptureRecorderStatus::InvalidState, [] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            HRESULT hr = S_OK;
            if (GetAudioRecorder().StopRecording(&hr)) return AudioSuccess();
            return hr == E_ILLEGAL_METHOD_CALL
                ? AudioNoActiveSession()
                : AudioRecorderResult(CaptureRecorderStatus::InvalidState, hr);
        });
    }

    __declspec(dllexport) CaptureRecorderResult CancelAudioRecording()
    {
        return GuardRecorderCall(L"CancelAudioRecording", CaptureRecorderStatus::InvalidState, [] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            return GetAudioRecorder().CancelRecording() ? AudioSuccess() : AudioNoActiveSession();
        });
    }

    __declspec(dllexport) CaptureRecorderResult SetAudioRecordingEnabled(uint32_t enabled)
    {
        return GuardRecorderCall(L"SetAudioRecordingEnabled", CaptureRecorderStatus::InvalidState, [enabled] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            return GetAudioRecorder().SetAudioCaptureEnabled(enabled != 0) ? AudioSuccess() : AudioNoActiveSession();
        });
    }

    __declspec(dllexport) CaptureRecorderResult SetAudioRecordingInputSource(const wchar_t* sourceId)
    {
        return GuardRecorderCall(L"SetAudioRecordingInputSource", CaptureRecorderStatus::InvalidState, [sourceId] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            return GetAudioRecorder().SetAudioInputSource(sourceId ? sourceId : L"") ? AudioSuccess() : AudioNoActiveSession();
        });
    }

    __declspec(dllexport) CaptureRecorderResult SetAudioRecordingInputVolume(uint32_t volumePercentage)
    {
        return GuardRecorderCall(L"SetAudioRecordingInputVolume", CaptureRecorderStatus::InvalidState, [volumePercentage] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            return GetAudioRecorder().SetAudioInputVolume(volumePercentage) ? AudioSuccess() : AudioNoActiveSession();
        });
    }

    __declspec(dllexport) CaptureRecorderResult RegisterAudioRecordingSampleCallback(AudioSampleCallback callback)
    {
        return GuardRecorderCall(L"RegisterAudioRecordingSampleCallback", CaptureRecorderStatus::InvalidState, [callback] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            const HRESULT hr = GetAudioRecorder().SetAudioSampleCallback(callback);
            return SUCCEEDED(hr)
                ? AudioSuccess()
                : AudioRecorderResult(CaptureRecorderStatus::InvalidState, hr);
        });
    }

    __declspec(dllexport) CaptureRecorderResult RegisterRecordedAudioSampleCallback(RecordedAudioSampleCallback callback)
    {
        return GuardRecorderCall(L"RegisterRecordedAudioSampleCallback", CaptureRecorderStatus::InvalidState, [callback] {
            std::lock_guard<std::mutex> lock(g_audioRecorderMutex);
            const HRESULT hr = GetAudioRecorder().SetRecordedAudioSampleCallback(callback);
            return SUCCEEDED(hr)
                ? AudioSuccess()
                : AudioRecorderResult(CaptureRecorderStatus::InvalidState, hr);
        });
    }
}
